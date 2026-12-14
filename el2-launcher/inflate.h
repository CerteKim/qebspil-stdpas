/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal freestanding RFC 1951 (DEFLATE) + RFC 1952 (gzip) decompressor.
 * Used by el2-launcher.efi to decompress /boot/vmlinuz-* (gzipped arm64 Image)
 * in memory before passing it to UEFI LoadImage().
 */
#ifndef EL2_INFLATE_H
#define EL2_INFLATE_H

#include <stdint.h>
#include <stddef.h>

#define INF_MAXBITS 15
#define INF_MAXLCODES 286
#define INF_MAXDCODES 30
#define INF_MAXCODES (INF_MAXLCODES + INF_MAXDCODES)
#define INF_FIXLCODES 288

struct inf_huff {
	int16_t count[INF_MAXBITS + 1];
	int16_t symbol[INF_MAXCODES];
};

struct inf_state {
	uint8_t *out;
	size_t outlen;
	size_t outcnt;
	const uint8_t *in;
	size_t inlen;
	size_t incnt;
	int bitbuf;
	int bitcnt;
};

static int inf_bits(struct inf_state *s, int need)
{
	long val = s->bitbuf;

	while (s->bitcnt < need) {
		if (s->incnt == s->inlen)
			return -1;
		val |= (long)(s->in[s->incnt++]) << s->bitcnt;
		s->bitcnt += 8;
	}
	s->bitbuf = (int)(val >> need);
	s->bitcnt -= need;
	return (int)(val & ((1L << need) - 1));
}

static int inf_decode(struct inf_state *s, const struct inf_huff *h)
{
	int len, code = 0, first = 0, count, index = 0;

	for (len = 1; len <= INF_MAXBITS; len++) {
		int bit = inf_bits(s, 1);
		if (bit < 0)
			return -1;
		code |= bit;
		count = h->count[len];
		if (code - count < first)
			return h->symbol[index + (code - first)];
		index += count;
		first += count;
		first <<= 1;
		code <<= 1;
	}
	return -10;
}

static int inf_construct(struct inf_huff *h, const int16_t *length, int n)
{
	int symbol, len, left;
	int16_t offs[INF_MAXBITS + 1];

	for (len = 0; len <= INF_MAXBITS; len++)
		h->count[len] = 0;
	for (symbol = 0; symbol < n; symbol++)
		h->count[length[symbol]]++;
	if (h->count[0] == n)
		return 0;

	left = 1;
	for (len = 1; len <= INF_MAXBITS; len++) {
		left <<= 1;
		left -= h->count[len];
		if (left < 0)
			return left;
	}

	offs[1] = 0;
	for (len = 1; len < INF_MAXBITS; len++)
		offs[len + 1] = offs[len] + h->count[len];

	for (symbol = 0; symbol < n; symbol++) {
		if (length[symbol] != 0)
			h->symbol[offs[length[symbol]]++] = (int16_t)symbol;
	}
	return left;
}

static int inf_stored(struct inf_state *s)
{
	unsigned int len;

	s->bitbuf = 0;
	s->bitcnt = 0;
	if (s->incnt + 4 > s->inlen)
		return -2;
	len = s->in[s->incnt++];
	len |= (unsigned int)s->in[s->incnt++] << 8;
	if (s->in[s->incnt++] != (~len & 0xff) ||
	    s->in[s->incnt++] != ((~len >> 8) & 0xff))
		return -2;
	if (s->incnt + len > s->inlen || s->outcnt + len > s->outlen)
		return -3;
	while (len--)
		s->out[s->outcnt++] = s->in[s->incnt++];
	return 0;
}

static int inf_codes(struct inf_state *s, const struct inf_huff *lencode,
		     const struct inf_huff *distcode)
{
	static const int16_t lens[29] = {
		3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
		35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
	};
	static const int16_t lext[29] = {
		0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
		3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
	};
	static const int16_t dists[30] = {
		1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
		257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
		8193, 12289, 16385, 24577
	};
	static const int16_t dext[30] = {
		0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
		7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
	};

	for (;;) {
		int symbol = inf_decode(s, lencode);
		if (symbol < 0)
			return symbol;
		if (symbol < 256) {
			if (s->outcnt == s->outlen)
				return -3;
			s->out[s->outcnt++] = (uint8_t)symbol;
		} else if (symbol == 256) {
			return 0;
		} else {
			int len, dist, extra;
			symbol -= 257;
			if (symbol >= 29)
				return -10;
			extra = inf_bits(s, lext[symbol]);
			if (extra < 0)
				return -1;
			len = lens[symbol] + extra;
			symbol = inf_decode(s, distcode);
			if (symbol < 0)
				return symbol;
			extra = inf_bits(s, dext[symbol]);
			if (extra < 0)
				return -1;
			dist = dists[symbol] + extra;
			if ((size_t)dist > s->outcnt || s->outcnt + (size_t)len > s->outlen)
				return -3;
			while (len--) {
				s->out[s->outcnt] = s->out[s->outcnt - (size_t)dist];
				s->outcnt++;
			}
		}
	}
}

static int inf_fixed(struct inf_state *s)
{
	struct inf_huff lencode, distcode;
	int16_t lengths[INF_FIXLCODES];
	int symbol;

	for (symbol = 0; symbol < 144; symbol++)
		lengths[symbol] = 8;
	for (; symbol < 256; symbol++)
		lengths[symbol] = 9;
	for (; symbol < 280; symbol++)
		lengths[symbol] = 7;
	for (; symbol < INF_FIXLCODES; symbol++)
		lengths[symbol] = 8;
	inf_construct(&lencode, lengths, INF_FIXLCODES);

	for (symbol = 0; symbol < INF_MAXDCODES; symbol++)
		lengths[symbol] = 5;
	inf_construct(&distcode, lengths, INF_MAXDCODES);

	return inf_codes(s, &lencode, &distcode);
}

static int inf_dynamic(struct inf_state *s)
{
	static const int16_t order[19] = {
		16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
	};
	int nlen, ndist, ncode, index, err;
	int16_t lengths[INF_MAXCODES];
	struct inf_huff lencode, distcode;

	nlen = inf_bits(s, 5) + 257;
	ndist = inf_bits(s, 5) + 1;
	ncode = inf_bits(s, 4) + 4;
	if (nlen > INF_MAXLCODES || ndist > INF_MAXDCODES)
		return -3;

	for (index = 0; index < ncode; index++) {
		int b = inf_bits(s, 3);
		if (b < 0)
			return -1;
		lengths[order[index]] = (int16_t)b;
	}
	for (; index < 19; index++)
		lengths[order[index]] = 0;

	err = inf_construct(&lencode, lengths, 19);
	if (err != 0)
		return -4;

	index = 0;
	while (index < nlen + ndist) {
		int symbol = inf_decode(s, &lencode);
		if (symbol < 0)
			return symbol;
		if (symbol < 16) {
			lengths[index++] = (int16_t)symbol;
		} else {
			int len = 0, rep;
			if (symbol == 16) {
				if (index == 0)
					return -5;
				len = lengths[index - 1];
				rep = 3 + inf_bits(s, 2);
			} else if (symbol == 17) {
				rep = 3 + inf_bits(s, 3);
			} else {
				rep = 11 + inf_bits(s, 7);
			}
			if (index + rep > nlen + ndist)
				return -6;
			while (rep--)
				lengths[index++] = (int16_t)len;
		}
	}
	if (lengths[256] == 0)
		return -9;

	err = inf_construct(&lencode, lengths, nlen);
	if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1]))
		return -7;
	err = inf_construct(&distcode, lengths + nlen, ndist);
	if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1]))
		return -8;

	return inf_codes(s, &lencode, &distcode);
}

/* Parse gzip header and return expected uncompressed size (ISIZE), or 0 on error. */
static uint32_t gzip_parse_header(const uint8_t *in, size_t inlen, size_t *data_off)
{
	size_t p = 10;
	uint8_t flg;
	uint32_t isize;

	if (inlen < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8)
		return 0;
	flg = in[3];
	if (flg & 0x04) { /* FEXTRA */
		if (p + 2 > inlen)
			return 0;
		p += 2 + ((size_t)in[p] | ((size_t)in[p + 1] << 8));
	}
	if (flg & 0x08) { /* FNAME */
		while (p < inlen && in[p])
			p++;
		p++;
	}
	if (flg & 0x10) { /* FCOMMENT */
		while (p < inlen && in[p])
			p++;
		p++;
	}
	if (flg & 0x02) /* FHCRC */
		p += 2;
	if (p + 8 > inlen)
		return 0;

	*data_off = p;
	isize = (uint32_t)in[inlen - 4] |
		((uint32_t)in[inlen - 3] << 8) |
		((uint32_t)in[inlen - 2] << 16) |
		((uint32_t)in[inlen - 1] << 24);
	return isize;
}

static int gzip_inflate(const uint8_t *in, size_t inlen,
			uint8_t *out, size_t outcap, size_t *outlen)
{
	struct inf_state s;
	size_t off = 0;
	int last, type, err;

	if (!gzip_parse_header(in, inlen, &off))
		return -1;

	s.out = out;
	s.outlen = outcap;
	s.outcnt = 0;
	s.in = in + off;
	s.inlen = inlen - off - 8;
	s.incnt = 0;
	s.bitbuf = 0;
	s.bitcnt = 0;

	do {
		last = inf_bits(&s, 1);
		type = inf_bits(&s, 2);
		if (last < 0 || type < 0)
			return -1;
		if (type == 0)
			err = inf_stored(&s);
		else if (type == 1)
			err = inf_fixed(&s);
		else if (type == 2)
			err = inf_dynamic(&s);
		else
			err = -1;
		if (err != 0)
			return err;
	} while (!last);

	*outlen = s.outcnt;
	return 0;
}

#endif /* EL2_INFLATE_H */

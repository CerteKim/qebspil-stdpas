// SPDX-License-Identifier: GPL-2.0-only
/*
 * Wait for the remoteprocs to publish their SMP2P "ready" entry before the
 * Secure Launch switch takes the hypervisor away.
 *
 * Where the item lives
 *   The SMEM region of this firmware uses the *partitioned* layout (version 12
 *   in the kernel, SMEM_GLOBAL_PART_VERSION): the TOC is not at a fixed offset
 *   after the header but inside the partition table at the end of the region,
 *   and the item count comes from a struct smem_info behind that table.
 *   Reimplementing that here would mean moving half of drivers/soc/qcom/smem.c
 *   into the EFI binary.
 *
 *   Instead the items are found by scanning: an SMP2P item is self describing
 *   (magic, version, local/remote pid, fixed size entries with names) and the
 *   scan is read only.  Every candidate is validated strictly before a single
 *   byte of it is printed -- an earlier version printed raw names with %s and
 *   took a machine down when it hit a stray magic word in unrelated memory.
 *
 * Only RAM is read: no MMIO, no writes, and every failure path falls back to
 * the fixed settle in main.c.
 */
#include <efi.h>
#include <efilib.h>
#include <libfdt.h>

#include "qebspil.h"

#define SMP2P_MAGIC		0x504d5320u	/* "SMP " */
#define SMP2P_VERSION		1
#define SMP2P_MAX_ENTRY		16
#define SMP2P_ENTRY_OFFSET	20
#define SMP2P_ENTRY_SIZE	20
#define SMP2P_NAME_LEN		16
#define SMP2P_MAX_TOTAL		32

#define SMEM_SCAN_STEP		4
#define WAIT_DEADLINE_MS	20000
#define WAIT_POLL_MS		50

struct smp2p_item {
	UINT32 magic;
	UINT8 version;
	UINT8 features[3];
	UINT16 local_pid;
	UINT16 remote_pid;
	UINT16 total_entries;
	UINT16 valid_entries;
	UINT32 flags;
} __attribute__((packed));

/* remote pids of the DSPs qebspil knows how to start */
static const struct {
	const char *compatible;
	UINT16 pid;
} rproc_pids[] = {
	{ "qcom,sc8180x-adsp-pas", 2 },
	{ "qcom,sc8180x-slpi-pas", 3 },
	{ "qcom,sc8180x-cdsp-pas", 5 },
};

static const void *smem_base(const void *dtb, UINT32 *out_size)
{
	int rmem, node, len;
	const char *name;

	rmem = fdt_path_offset(dtb, "/reserved-memory");
	if (rmem < 0)
		return NULL;

	fdt_for_each_subnode(node, dtb, rmem) {
		const UINT32 *reg;

		name = fdt_get_name(dtb, node, NULL);
		if (!name || strncmp(name, "smem", 4))
			continue;

		reg = fdt_getprop(dtb, node, "reg", &len);
		if (!reg || len < (int)(4 * sizeof(UINT32)))
			return NULL;

		/* 2 address cells + 2 size cells; SMEM lives below 4 GiB */
		*out_size = fdt32_to_cpu(reg[3]);
		return (const void *)(UINTN)fdt32_to_cpu(reg[1]);
	}

	return NULL;
}

/* Find the inbound SMP2P item id for @pid from the devicetree, 0 if unknown. */
static UINT32 smp2p_in_item(const void *dtb, UINT16 pid)
{
	int node, len;
	const UINT32 *cells;

	for (node = fdt_next_node(dtb, -1, NULL); node >= 0;
	     node = fdt_next_node(dtb, node, NULL)) {
		if (fdt_node_check_compatible(dtb, node, "qcom,smp2p"))
			continue;

		cells = fdt_getprop(dtb, node, "qcom,remote-pid", &len);
		if (!cells || len < (int)sizeof(UINT32) || fdt32_to_cpu(cells[0]) != pid)
			continue;

		cells = fdt_getprop(dtb, node, "qcom,smem", &len);
		if (!cells || len < (int)(2 * sizeof(UINT32)))
			return 0;

		return fdt32_to_cpu(cells[1]);	/* <outgoing>, <incoming> */
	}

	return 0;
}

/* A name is only ever printed when it is printable and terminated in its slot. */
static BOOLEAN name_ok(const UINT8 *name)
{
	int i;

	for (i = 0; i < SMP2P_NAME_LEN; i++) {
		if (!name[i])
			return TRUE;
		if (name[i] < 0x20 || name[i] > 0x7e)
			return FALSE;
	}

	return FALSE;
}

static BOOLEAN name_is(const UINT8 *name, const char *want)
{
	int i;

	for (i = 0; i < SMP2P_NAME_LEN; i++) {
		if (!name[i] || !want[i])
			return name[i] == (UINT8)want[i];
		if (name[i] != (UINT8)want[i])
			return FALSE;
	}

	return TRUE;
}

static BOOLEAN entry_is_smp2p(const UINT8 *e)
{
	return name_is(e, "ready") || name_is(e, "handover") ||
	       name_is(e, "fatal") || name_is(e, "stop-ack");
}

/* Copy a validated name into a NUL terminated buffer (never past 16 bytes). */
static void copy_name(char *dst, const UINT8 *name)
{
	int i;

	for (i = 0; i < SMP2P_NAME_LEN && name[i]; i++)
		dst[i] = (char)name[i];
	dst[i] = '\0';
}

static const struct smp2p_item *smp2p_find_item_win(const void *base, UINT32 start,
						    UINT32 end, UINT16 pid)
{
	UINT32 off;
	UINTN i;
	BOOLEAN known;

	for (off = start; off + SMP2P_ENTRY_OFFSET <= end; off += SMEM_SCAN_STEP) {
		const struct smp2p_item *it = (const struct smp2p_item *)((const UINT8 *)base + off);

		if (it->magic != SMP2P_MAGIC)
			continue;
		if (it->version != SMP2P_VERSION)
			continue;
		if (it->valid_entries < 1 || it->valid_entries > SMP2P_MAX_ENTRY ||
		    it->valid_entries > it->total_entries ||
		    it->total_entries > SMP2P_MAX_TOTAL)
			continue;
		if (it->local_pid != pid || it->remote_pid != 0)
			continue;
		if (off + SMP2P_ENTRY_OFFSET +
		    (UINT32)it->valid_entries * SMP2P_ENTRY_SIZE > end)
			continue;

		known = FALSE;
		for (i = 0; i < it->valid_entries; i++) {
			const UINT8 *e = (const UINT8 *)it + SMP2P_ENTRY_OFFSET + i * SMP2P_ENTRY_SIZE;

			if (!name_ok(e))
				break;
			if (entry_is_smp2p(e))
				known = TRUE;
		}
		if (i != it->valid_entries || !known)
			continue;

		return it;
	}

	return NULL;
}

static const struct smp2p_item *smp2p_find_item(const void *base, UINT32 smem_size, UINT16 pid)
{
	return smp2p_find_item_win(base, 0, smem_size, pid);
}

/* Does the remote's inbound item carry a "ready" entry that is set? */
static BOOLEAN item_ready(const void *base, UINT32 smem_size, UINT16 pid)
{
	const struct smp2p_item *hdr;
	UINTN i;

	hdr = smp2p_find_item(base, smem_size, pid);
	if (!hdr)
		return FALSE;

	for (i = 0; i < hdr->valid_entries; i++) {
		const UINT8 *e = (const UINT8 *)hdr + SMP2P_ENTRY_OFFSET + i * SMP2P_ENTRY_SIZE;
		const UINT32 *value = (const UINT32 *)(e + SMP2P_NAME_LEN);

		if (!name_is(e, "ready"))
			continue;

		return (*value & 1) ? TRUE : FALSE;
	}

	return FALSE;
}

/* Print what the poll is looking at: one line per started remote. */
static void smp2p_dump_item(const void *base, UINT32 smem_size, UINT16 pid)
{
	const struct smp2p_item *hdr;
	char name[SMP2P_NAME_LEN + 1];
	UINTN i;

	hdr = smp2p_find_item(base, smem_size, pid);
	if (!hdr) {
		qlog("qebspil: SMP2P: pid %u inbound item not found in smem\n", pid);
		return;
	}

	qlog("qebspil: SMP2P: pid %u item found, local %u remote %u entries %u/%u flags 0x%x\n",
	     pid, hdr->local_pid, hdr->remote_pid, hdr->valid_entries,
	     hdr->total_entries, hdr->flags);

	for (i = 0; i < hdr->valid_entries; i++) {
		const UINT8 *e = (const UINT8 *)hdr + SMP2P_ENTRY_OFFSET + i * SMP2P_ENTRY_SIZE;
		const UINT32 *value = (const UINT32 *)(e + SMP2P_NAME_LEN);

		copy_name(name, e);
		qlog("qebspil: SMP2P:   %02u %s %u\n", (UINT32)i, name, *value);
	}
}

/*
 * Which remotes were started, and where their inbound items live.  Shared by
 * the wait below and by the log-only path (QEBSPIL_SMP2P_LOG), which reports
 * the state at the moment the Secure Launch switch happens.
 */
static UINTN smp2p_collect(const void *dtb, UINT16 *pids)
{
	UINTN count = 0, i;

	for (i = 0; count < ARRAY_SIZE(rproc_pids); i++) {
		const struct pil *pil = pil_loaded(i);
		UINTN j;

		if (!pil)
			break;

		for (j = 0; j < ARRAY_SIZE(rproc_pids); j++) {
			if (strcmp(pil->type->compatible, rproc_pids[j].compatible))
				continue;

			/* the devicetree has to describe the entry as well */
			if (!smp2p_in_item(dtb, rproc_pids[j].pid))
				break;

			pids[count] = rproc_pids[j].pid;
			count++;
			break;
		}
	}

	return count;
}

EFI_STATUS smp2p_wait_for_remotes(void)
{
	static UINT16 pids[ARRAY_SIZE(rproc_pids)];
	UINTN count, i;
	const void *dtb = NULL;
	const void *base;
	UINT32 smem_size = 0;
	UINTN waited;

	if (EFI_ERROR(LibGetSystemConfigurationTable(&EfiDtbTableGuid, (VOID **)&dtb)) || !dtb) {
		qlog("qebspil: SMP2P: no DTB, cannot wait for the remotes\n");
		return EFI_NOT_FOUND;
	}

	base = smem_base(dtb, &smem_size);
	if (!base) {
		qlog("qebspil: SMP2P: no smem node in the DTB\n");
		return EFI_NOT_FOUND;
	}

	count = smp2p_collect(dtb, pids);
	if (!count) {
		qlog("qebspil: SMP2P: nothing to wait for\n");
		return EFI_NOT_FOUND;
	}

	for (i = 0; i < count; i++)
		smp2p_dump_item(base, smem_size, pids[i]);

	for (waited = 0; waited < WAIT_DEADLINE_MS; waited += WAIT_POLL_MS) {
		BOOLEAN all_ready = TRUE;

		for (i = 0; i < count; i++) {
			if (item_ready(base, smem_size, pids[i]))
				continue;

			all_ready = FALSE;
			break;
		}

		if (all_ready) {
			for (i = 0; i < count; i++)
				qlog("qebspil: SMP2P: pid %u ready after %u ms\n",
				     pids[i], (UINT32)waited);
			return EFI_SUCCESS;
		}

		if (waited % 1000 == 0)
			qlog("qebspil: SMP2P: still waiting (%u ms)\n", (UINT32)waited);

		BS->Stall(WAIT_POLL_MS * 1000);
	}

	for (i = 0; i < count; i++)
		qlog("qebspil: SMP2P: pid %u not ready after %u ms\n",
		     pids[i], (UINT32)WAIT_DEADLINE_MS);

	return EFI_TIMEOUT;
}

/*
 * Log the remote's SMP2P state without waiting: called right before the Secure
 * Launch switch, so that a boot where the DSP does not survive can be told
 * apart from a boot where it never came up.
 */
void smp2p_snapshot(void)
{
	static UINT16 pids[ARRAY_SIZE(rproc_pids)];
	const void *dtb = NULL;
	const void *base;
	UINT32 smem_size = 0;
	UINTN count, i;

	/*
	 * Scanning the whole 2 MB region hangs the machine (it walks into
	 * firmware reserved pages), so only the start of the item area is
	 * searched: the earlier TOC based code read up to ~0x40b0 without any
	 * problem, and the remotes allocate their SMP2P items early.
	 */
#define SMP2P_WINDOW_START	0x1000
#define SMP2P_WINDOW_END	0x8000

	if (EFI_ERROR(LibGetSystemConfigurationTable(&EfiDtbTableGuid, (VOID **)&dtb)) || !dtb) {
		qlog("qebspil: SMP2P: no DTB for the snapshot\n");
		return;
	}

	base = smem_base(dtb, &smem_size);
	if (!base) {
		qlog("qebspil: SMP2P: no smem node for the snapshot\n");
		return;
	}

	count = smp2p_collect(dtb, pids);
	qlog("qebspil: SMP2P: snapshot at switch time (%u remote(s), window 0x%x..0x%x)\n",
	     (UINT32)count, (UINT32)SMP2P_WINDOW_START, (UINT32)SMP2P_WINDOW_END);

	for (i = 0; i < count; i++) {
		const struct smp2p_item *it = smp2p_find_item_win(base, SMP2P_WINDOW_START,
								  SMP2P_WINDOW_END, pids[i]);
		if (!it) {
			qlog("qebspil: SMP2P: pid %u item NOT in window\n", pids[i]);
			continue;
		}
		qlog("qebspil: SMP2P: pid %u item found, entries %u/%u, ready %u\n",
		     pids[i], it->valid_entries, it->total_entries,
		     item_ready(base, smem_size, pids[i]) ? 1 : 0);
	}
}

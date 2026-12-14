// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi Book S 12.4 (SC8180X) one-click GRUB -> EL2 launcher.
 *
 * Launched via GRUB `chainloader /el2-launcher.efi <kernel cmdline>`:
 *   1. Installs \dtb\linux-mibook-mainline\qcom\sc8180x-xiaomi-book-12.4-el2.dtb
 *      into EFI_DTB_TABLE_GUID.
 *   2. Loads & starts \qebspilaa64-stdpas.efi (EL1 rmtfs_mem assign + RPMh/DSP).
 *   3. Loads & starts \slbounce.efi (EL2 Secure Launch ExitBootServices hook).
 *   4. Reads (and inflates if gzipped) \vmlinuz-linux-mibook-mainline and
 *      boots it via UEFI LoadImage/StartImage with GRUB's forwarded cmdline.
 */
#include <efi.h>
#include <efilib.h>

#include "inflate.h"

#define DTB_PATH     L"\\dtb\\linux-mibook-mainline\\qcom\\sc8180x-xiaomi-book-12.4-el2.dtb"
#define QEBSPIL_PATH L"\\qebspilaa64-stdpas.efi"
#define SLBOUNCE_PATH L"\\slbounce.efi"
#define KERNEL_PATH  L"\\vmlinuz-linux-mibook-mainline"

static EFI_GUID gEfiDtbTableGuid = {
	0xb1b621d5, 0xf19c, 0x41a5,
	{ 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};

static EFI_STATUS fail(const CHAR16 *stage, EFI_STATUS status)
{
	Print(L"el2-launcher ERROR [%s]: %r (0x%lx)\n", stage, status, status);
	Print(L"Returning to GRUB in 8 seconds...\n");
	BS->Stall(8000000);
	return status;
}

static EFI_STATUS read_file_pages(EFI_FILE_HANDLE root, const CHAR16 *path,
				  EFI_MEMORY_TYPE memtype,
				  EFI_PHYSICAL_ADDRESS *out_addr,
				  UINTN *out_size, UINTN *out_pages)
{
	EFI_FILE_HANDLE file = NULL;
	EFI_FILE_INFO *info = NULL;
	EFI_PHYSICAL_ADDRESS addr = 0;
	UINTN size, pages;
	EFI_STATUS st;

	st = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(st))
		return st;

	info = LibFileInfo(file);
	if (!info) {
		file->Close(file);
		return EFI_OUT_OF_RESOURCES;
	}
	size = (UINTN)info->FileSize;
	FreePool(info);

	if (size == 0) {
		file->Close(file);
		return EFI_INVALID_PARAMETER;
	}

	pages = EFI_SIZE_TO_PAGES(size);
	st = BS->AllocatePages(AllocateAnyPages, memtype, pages, &addr);
	if (EFI_ERROR(st)) {
		file->Close(file);
		return st;
	}

	UINTN to_read = size;
	st = file->Read(file, &to_read, (VOID *)(UINTN)addr);
	file->Close(file);
	if (EFI_ERROR(st) || to_read != size) {
		BS->FreePages(addr, pages);
		return EFI_ERROR(st) ? st : EFI_END_OF_FILE;
	}

	*out_addr = addr;
	*out_size = size;
	*out_pages = pages;
	return EFI_SUCCESS;
}

static EFI_STATUS load_and_start_driver(EFI_HANDLE parent, EFI_HANDLE dev,
					const CHAR16 *path)
{
	EFI_DEVICE_PATH *dp = FileDevicePath(dev, (CHAR16 *)path);
	EFI_HANDLE img = NULL;
	EFI_STATUS st;

	if (!dp)
		return EFI_OUT_OF_RESOURCES;

	st = BS->LoadImage(FALSE, parent, dp, NULL, 0, &img);
	FreePool(dp);
	if (EFI_ERROR(st))
		return st;

	st = BS->StartImage(img, NULL, NULL);
	return st;
}

/* Strip leading argv[0] (e.g. "/el2-launcher.efi") if GRUB included it. */
static CHAR16 *extract_kernel_cmdline(EFI_LOADED_IMAGE_PROTOCOL *loaded,
				      UINT32 *out_bytes)
{
	CHAR16 *raw = (CHAR16 *)loaded->LoadOptions;
	UINTN chars = loaded->LoadOptionsSize / sizeof(CHAR16);
	UINTN i = 0;

	if (!raw || chars == 0) {
		*out_bytes = 0;
		return NULL;
	}
	while (chars > 0 && raw[chars - 1] == L'\0')
		chars--;
	while (i < chars && (raw[i] == L' ' || raw[i] == L'\t'))
		i++;

	/* Check if first token looks like our own image path */
	if (i < chars && (raw[i] == L'/' || raw[i] == L'\\')) {
		UINTN tok_end = i;
		while (tok_end < chars && raw[tok_end] != L' ' && raw[tok_end] != L'\t')
			tok_end++;
		if (tok_end >= i + 4) {
			CHAR16 c1 = raw[tok_end - 4];
			CHAR16 c2 = raw[tok_end - 3];
			CHAR16 c3 = raw[tok_end - 2];
			CHAR16 c4 = raw[tok_end - 1];
			if (c1 == L'.' &&
			    (c2 == L'e' || c2 == L'E') &&
			    (c3 == L'f' || c3 == L'F') &&
			    (c4 == L'i' || c4 == L'I')) {
				i = tok_end;
				while (i < chars && (raw[i] == L' ' || raw[i] == L'\t'))
					i++;
			}
		}
	}

	UINTN rem = chars - i;
	CHAR16 *copy = AllocateZeroPool((rem + 1) * sizeof(CHAR16));
	if (!copy) {
		*out_bytes = 0;
		return NULL;
	}
	if (rem > 0)
		CopyMem(copy, raw + i, rem * sizeof(CHAR16));
	*out_bytes = (UINT32)((rem + 1) * sizeof(CHAR16));
	return copy;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
	EFI_LOADED_IMAGE_PROTOCOL *kloaded = NULL;
	EFI_FILE_HANDLE root = NULL;
	EFI_PHYSICAL_ADDRESS dtb_addr = 0, raw_addr = 0, img_addr = 0;
	UINTN dtb_size = 0, dtb_pages = 0;
	UINTN raw_size = 0, raw_pages = 0;
	UINTN img_size = 0, img_pages = 0;
	EFI_DEVICE_PATH *kdp = NULL;
	EFI_HANDLE kernel = NULL;
	CHAR16 *cmdline = NULL;
	UINT32 cmdline_bytes = 0;
	EFI_STATUS ret;

	InitializeLib(image, st);
	Print(L"Xiaomi Book S 12.4 EL2 Launcher\n");

	ret = BS->HandleProtocol(image, &LoadedImageProtocol, (VOID **)&loaded);
	if (EFI_ERROR(ret) || !loaded)
		return fail(L"LoadedImageProtocol", ret);

	root = LibOpenRoot(loaded->DeviceHandle);
	if (!root)
		return fail(L"LibOpenRoot", EFI_NOT_FOUND);

	/* 1. Install EL2 DTB so both qebspil and slbounce see it */
	ret = read_file_pages(root, DTB_PATH, EfiLoaderData,
			      &dtb_addr, &dtb_size, &dtb_pages);
	if (EFI_ERROR(ret))
		return fail(L"read EL2 DTB", ret);

	const UINT8 *dtb_bytes = (const UINT8 *)(UINTN)dtb_addr;
	if (dtb_size < 40 || dtb_bytes[0] != 0xd0 || dtb_bytes[1] != 0x0d ||
	    dtb_bytes[2] != 0xfe || dtb_bytes[3] != 0xed)
		return fail(L"DTB magic", EFI_INVALID_PARAMETER);

	ret = BS->InstallConfigurationTable(&gEfiDtbTableGuid, (VOID *)(UINTN)dtb_addr);
	if (EFI_ERROR(ret))
		return fail(L"InstallConfigurationTable(DTB)", ret);
	Print(L"  DTB installed (%lu bytes)\n", dtb_size);

	/* 2. Load qebspil first (EL1 rmtfs_mem assign + RPMh/DSP late-EBS) */
	ret = load_and_start_driver(image, loaded->DeviceHandle, QEBSPIL_PATH);
	Print(L"  qebspil: %r\n", ret);

	/* 3. Load slbounce second (EL2 Secure Launch ExitBootServices hook) */
	ret = load_and_start_driver(image, loaded->DeviceHandle, SLBOUNCE_PATH);
	if (EFI_ERROR(ret))
		return fail(L"slbounce", ret);
	Print(L"  slbounce: %r\n", ret);

	/* 4. Load kernel (inflate if gzipped) */
	ret = read_file_pages(root, KERNEL_PATH, EfiLoaderData,
			      &raw_addr, &raw_size, &raw_pages);
	root->Close(root);
	if (EFI_ERROR(ret))
		return fail(L"read kernel", ret);

	const UINT8 *raw_bytes = (const UINT8 *)(UINTN)raw_addr;
	if (raw_size >= 18 && raw_bytes[0] == 0x1f && raw_bytes[1] == 0x8b) {
		size_t data_off = 0;
		uint32_t isize = gzip_parse_header(raw_bytes, raw_size, &data_off);
		if (!isize || isize > 256U * 1024U * 1024U)
			return fail(L"gzip header", EFI_INVALID_PARAMETER);

		img_pages = EFI_SIZE_TO_PAGES(isize);
		ret = BS->AllocatePages(AllocateAnyPages, EfiLoaderData,
					img_pages, &img_addr);
		if (EFI_ERROR(ret))
			return fail(L"alloc uncompressed kernel", ret);

		Print(L"  Inflating kernel (%lu -> %u bytes)...\n", raw_size, isize);
		size_t outlen = 0;
		int zret = gzip_inflate(raw_bytes, raw_size,
					(uint8_t *)(UINTN)img_addr, isize, &outlen);
		BS->FreePages(raw_addr, raw_pages);
		if (zret != 0 || outlen != isize)
			return fail(L"gzip_inflate", EFI_LOAD_ERROR);
		img_size = outlen;
	} else {
		img_addr = raw_addr;
		img_size = raw_size;
		img_pages = raw_pages;
	}

	const UINT8 *img_bytes = (const UINT8 *)(UINTN)img_addr;
	if (img_size < 64 || img_bytes[0] != 'M' || img_bytes[1] != 'Z')
		return fail(L"kernel PE/MZ magic", EFI_UNSUPPORTED);

	kdp = FileDevicePath(loaded->DeviceHandle, (CHAR16 *)KERNEL_PATH);
	if (!kdp)
		return fail(L"kernel FileDevicePath", EFI_OUT_OF_RESOURCES);

	ret = BS->LoadImage(FALSE, image, kdp, (VOID *)(UINTN)img_addr,
			    img_size, &kernel);
	FreePool(kdp);
	if (EFI_ERROR(ret))
		return fail(L"LoadImage(kernel)", ret);

	ret = BS->HandleProtocol(kernel, &LoadedImageProtocol, (VOID **)&kloaded);
	if (EFI_ERROR(ret) || !kloaded)
		return fail(L"kernel LoadedImageProtocol", ret);

	cmdline = extract_kernel_cmdline(loaded, &cmdline_bytes);
	if (cmdline && cmdline_bytes > 0) {
		kloaded->LoadOptions = cmdline;
		kloaded->LoadOptionsSize = cmdline_bytes;
		Print(L"  Cmdline: %s\n", cmdline);
	}

	Print(L"  Starting Linux in EL2...\n");
	ret = BS->StartImage(kernel, NULL, NULL);
	return fail(L"StartImage(kernel) returned", ret);
}

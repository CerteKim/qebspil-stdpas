# SPDX-License-Identifier: GPL-2.0-only
ARCH		:= aarch64
CROSS_COMPILE	:=
SRCDIR		:= $(CURDIR)

GNUEFI_DIR	:= $(CURDIR)/../external/gnu-efi
GNUEFI_OUT	:= $(GNUEFI_DIR)/$(ARCH)
OUTDIR		:= $(CURDIR)/out

export TOPDIR	?= $(GNUEFI_DIR)
include $(GNUEFI_DIR)/Make.defaults

CRTOBJS		= $(OBJDIR)/gnuefi/crt0-efi-$(ARCH).o
LDSCRIPT	= $(GNUEFI_DIR)/gnuefi/elf_$(ARCH)_efi.lds

EFI_CFLAGS	+= -fPIE -fshort-wchar -ffunction-sections -fdata-sections -O2
EFI_LDFLAGS	+= -L$(GNUEFI_OUT)/lib -L$(GNUEFI_OUT)/gnuefi $(CRTOBJS)
EFI_LDFLAGS	+= -pie -Bsymbolic -gc-sections --no-dynamic-linker
EFI_LIBS	+= -T $(LDSCRIPT) -lefi -lgnuefi
FORMAT		:= -O efi-app-$(ARCH)

include $(GNUEFI_DIR)/Make.rules

all: $(OUTDIR)/el2-launcher.efi

$(OUTDIR)/el2-launcher.o: el2-launcher.c inflate.h
	@mkdir -p $(OUTDIR)
	$(CC) $(INCDIR) $(CFLAGS) -c $< -o $@

$(OUTDIR)/el2-launcher.so: $(OUTDIR)/el2-launcher.o
	$(LD) $(LDFLAGS) $^ -o $@ $(EFI_LIBS)

clean:
	rm -rf $(OUTDIR)

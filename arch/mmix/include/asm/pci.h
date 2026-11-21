/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_MMIX_PCI_H
#define _ASM_MMIX_PCI_H

#include <asm-generic/pci.h>

/* Userspace PTEs cannot encode the physical addresses of PCI MMIO BARs. */
#undef ARCH_GENERIC_PCI_MMAP_RESOURCE

#endif

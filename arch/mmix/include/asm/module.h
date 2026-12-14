/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_MMIX_MODULE_H
#define _ASM_MMIX_MODULE_H

#include <asm-generic/module.h>

struct mod_arch_specific {
	/* Borrowed from load_info, used only until module_finalize(). */
	Elf_Shdr *sections;
	unsigned int num_sections;
};

#endif

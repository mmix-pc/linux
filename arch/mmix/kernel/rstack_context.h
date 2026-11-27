/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_MMIX_KERNEL_RSTACK_CONTEXT_H
#define _ASM_MMIX_KERNEL_RSTACK_CONTEXT_H

#include <uapi/asm/rstack_context.h>

struct mmix_user_entry;
long mmix_rstack_context(struct mmix_user_entry *entry, unsigned long op,
			 unsigned long arg, unsigned long output, unsigned long gateway);
#ifdef CONFIG_MMIX_USER_TEST
struct seq_file;
int mmix_context_stats_show(struct seq_file *seq, void *unused);
#endif
#endif

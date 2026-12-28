// SPDX-License-Identifier: GPL-2.0-only
#include "cpu_local.h"
#include <linux/extable.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/sched.h>
#include <asm/boot.h>
#include <asm/current.h>
#include <asm/irq_regs.h>
#include <asm/tlbflush.h>
#include "entry.h"
#include "ipi.h"
#include "../mm/mmu.h"
#include "../mm/fault.h"

#ifdef CONFIG_MMIX_BOOT_TEST
void mmix_boot_fault_sample(struct mmix_fault_sample *sample)
{
	unsigned long flags;

	local_irq_save(flags);
	*sample = mmix_this_cpu()->last_fault;
	local_irq_restore(flags);
}
#endif

int fixup_exception(struct pt_regs *regs)
{
	const struct exception_table_entry *fixup;

	fixup = search_exception_tables(regs->pc);
	if (!fixup || (long)fixup->fixup >= 0 || (fixup->fixup & 3))
		return 0;
#ifdef CONFIG_MMIX_BOOT_TEST
	mmix_this_cpu()->last_fault.address = regs->r_yy;
	mmix_this_cpu()->last_fault.cause = regs->r_xx;
	mmix_this_cpu()->last_fault.pc = regs->pc;
	mmix_this_cpu()->last_fault.count++;
#endif
	regs->pc = fixup->fixup;
	regs->r_ww = fixup->fixup;
	regs->r_xx = 1UL << 63;
	return 1;
}

/*
 * SAVE supplies the locals at rO and UNSAVE restores them independently.
 * Only the globals and trap metadata travel through the resident slot.
 */
static void copy_entry_state(struct pt_regs *dst, const struct pt_regs *src)
{
	const size_t offset = offsetof(struct pt_regs, regs[MMIX_BOOT_RG]);

	memcpy((char *)dst + offset, (const char *)src + offset,
	       sizeof(*dst) - offset);
}

void mmix_exception_prepare(struct mmix_entry_state *entry, struct pt_regs *regs)
{
	unsigned long *locals;
	unsigned long i;

	copy_entry_state(regs, &entry->regs);
	/* Ordinary exceptions and IRQs are not syscall stops. */
	regs->syscall_nr = -1;
	locals = (void *)regs->r_o;
	/* External IRQs save the next PC; synchronous causes name the prior insn. */
	regs->pc = regs->r_ww;
	if (regs->r_xx >> 32 == 0x03000000UL ||
	    !(regs->r_q & regs->mask & MMIX_IRQ_EXTERNAL) ||
	    (regs->r_xx & MMIX_KERNEL_FAULT_MASK))
		regs->pc -= 4;
	for (i = 0; i < regs->r_l; i++)
		regs->regs[i] = locals[i];
	for (; i < MMIX_BOOT_RG; i++)
		regs->regs[i] = 0;
}

void mmix_exception_finish(struct mmix_entry_state *entry, struct pt_regs *regs)
{
	unsigned long rv;

	local_irq_disable();
	/* A detached frame may have slept or migrated since initial capture. */
	entry = &mmix_this_cpu()->entry;
	WRITE_ONCE(entry->busy, 1);
	asm volatile("GET %0,rV" : "=r" (rv));
	if (mmix_this_cpu()->mmu.root != (pgd_t *)regs->root || rv != regs->r_v) {
		WRITE_ONCE(mmix_this_cpu()->mmu.root, (pgd_t *)regs->root);
		asm volatile("PUT rV,%0" : : "r" (regs->r_v) : "memory");
		local_flush_tlb_all();
	}
	/* Return assembly consumes only the resident slot after UNSAVE. */
	copy_entry_state(&entry->regs, regs);
}

void mmix_exception_dispatch(struct mmix_entry_state *entry, struct pt_regs *regs)
{
	struct pt_regs *old_regs;
	unsigned long pending;
	bool irq = false;

	mmix_exception_prepare(entry, regs);
	old_regs = set_irq_regs(regs);
	pending = regs->r_q & regs->mask;
	/* The detached frame survives nested IRQs and sleeping page faults. */
	WRITE_ONCE(entry->busy, 0);
	if (regs->r_xx >> 32 == 0x03000000UL) {
		/* Missing-leaf data fault admitted by the stackless refill path. */
		if (mmix_handle_page_fault(regs, NULL) && !fixup_exception(regs))
			mmix_exception_fatal();
	} else if (pending & MMIX_KERNEL_FAULT_MASK) {
		if (mmix_handle_page_fault(regs, NULL) && !fixup_exception(regs))
			mmix_exception_fatal();
		mmix_ack_requests(pending & MMIX_KERNEL_FAULT_MASK);
	} else if (pending & MMIX_IRQ_EXTERNAL) {
		irq = true;
		irq_enter();
		if (pending & MMIX_IRQ_IPI)
			mmix_ipi_interrupt();
		if (pending & MMIX_IRQ_CONTROLLER) {
			handle_arch_irq(regs);
			mmix_ack_requests(MMIX_IRQ_CONTROLLER);
		}
		/* The complete frame is now task-owned, including across softirqs. */
		WRITE_ONCE(entry->busy, 0);
		irq_exit();
		/* A detached frame may migrate; irq_regs remains owned by its source CPU. */
		set_irq_regs(old_regs);
		if (IS_ENABLED(CONFIG_PREEMPTION) && !preempt_count() && need_resched())
			preempt_schedule_irq();
	} else {
		mmix_exception_fatal();
	}
	local_irq_disable();
	if (!irq)
		set_irq_regs(old_regs);
	mmix_exception_finish(entry, regs);
}

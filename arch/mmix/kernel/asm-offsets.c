// SPDX-License-Identifier: GPL-2.0-only
#define COMPILE_OFFSETS
#include <linux/kbuild.h>
#include <linux/stddef.h>
#include <linux/sched.h>
#include <linux/suspend.h>
#include <asm/ptrace.h>
#include <asm/processor.h>
#include <asm/thread_info.h>
#include <asm/boot.h>
#include "boot.h"
#include "entry.h"
#include "user_entry.h"
#include "process.h"
#include "cpu_local.h"
#include "smp_boot.h"

int main(void)
{
#ifdef CONFIG_HIBERNATION
	OFFSET(PBE_SOURCE, pbe, address);
	OFFSET(PBE_DEST, pbe, orig_address);
	OFFSET(PBE_NEXT, pbe, next);
#endif
	DEFINE(SECONDARY_SIZE, sizeof(struct mmix_secondary_boot));
#define SECONDARY_OFFSET(name, member) \
	DEFINE(SECONDARY_##name, offsetof(struct mmix_secondary_boot, member))
	SECONDARY_OFFSET(FDT, fdt);
	SECONDARY_OFFSET(LOADER_RS, loader_rs);
	SECONDARY_OFFSET(CLAIM, claim);
	SECONDARY_OFFSET(RELEASE, release);
	SECONDARY_OFFSET(STATUS, status);
	SECONDARY_OFFSET(SEED, seed);
	SECONDARY_OFFSET(VECTOR, vector);
	SECONDARY_OFFSET(RC, r_c);
	SECONDARY_OFFSET(CPU, cpu);
	DEFINE(CPU_SIZE, sizeof(struct mmix_cpu_state));
	DEFINE(CPU_ENTRY, offsetof(struct mmix_cpu_state, entry));
	DEFINE(CPU_MMU, offsetof(struct mmix_cpu_state, mmu));
	DEFINE(CPU_USER, offsetof(struct mmix_cpu_state, active_user));
	DEFINE(CPU_IRQ, offsetof(struct mmix_cpu_state, irq_mask));
	DEFINE(CPU_SHADOW, offsetof(struct mmix_cpu_state, shadow_active));
	DEFINE(CPU_PREV, offsetof(struct mmix_cpu_state, switch_prev));
	DEFINE(CPU_ID, offsetof(struct mmix_cpu_state, id));
	DEFINE(CPU_CONT, offsetof(struct mmix_cpu_state, continuation));
#define BOOT_IPI_OFFSET(name, member) \
	DEFINE(BOOT_IPI_##name, offsetof(struct mmix_cpu_state, boot_ipi.member))
	BOOT_IPI_OFFSET(R253, r253);
	BOOT_IPI_OFFSET(SP, sp);
	BOOT_IPI_OFFSET(WW, r_ww);
	BOOT_IPI_OFFSET(XX, r_xx);
	BOOT_IPI_OFFSET(YY, r_yy);
	BOOT_IPI_OFFSET(ZZ, r_zz);
	BOOT_IPI_OFFSET(BB, r_bb);
	BOOT_IPI_OFFSET(SAVE, save);
	BOOT_IPI_OFFSET(IRQ, irq_mask);
	DEFINE(TASK_THREAD, offsetof(struct task_struct, thread));
	DEFINE(PT_PC, offsetof(struct pt_regs, pc));
	DEFINE(PT_MASK, offsetof(struct pt_regs, mask));
	DEFINE(PT_SAVE, offsetof(struct pt_regs, save));
	DEFINE(PT_SIZE, sizeof(struct pt_regs));
	DEFINE(TI_FLAGS, offsetof(struct thread_info, flags));
	DEFINE(TI_PREEMPT_COUNT, offsetof(struct thread_info, preempt_count));
	DEFINE(THREAD_STARTED, offsetof(struct thread_struct, started));
	DEFINE(SWITCH_SEED_SIZE, sizeof(struct mmix_switch_seed));
	DEFINE(SWITCH_SEED_TOP, offsetof(struct mmix_switch_seed, ga));
	DEFINE(THREAD_SAVE, offsetof(struct thread_struct, save));
	DEFINE(THREAD_RSTACK_BASE, offsetof(struct thread_struct, rstack_base));
	DEFINE(THREAD_RSTACK_LIMIT, offsetof(struct thread_struct, rstack_limit));
	DEFINE(MMIX_THREAD_SIZE, THREAD_SIZE);
	DEFINE(MMIX_REGISTER_STACK_SIZE, MMIX_RSTACK_SIZE);
	DEFINE(BOOT_FDT, offsetof(struct mmix_boot_handoff, fdt));
	DEFINE(BOOT_CPU, offsetof(struct mmix_boot_handoff, cpu));
	DEFINE(BOOT_LOADER_RS, offsetof(struct mmix_boot_handoff, loader_rs));
	DEFINE(BOOT_HANDOFF_SIZE, sizeof(struct mmix_boot_handoff));
	DEFINE(BOOT_FAULT_SP, offsetof(struct mmix_boot_fault, sp));
	DEFINE(BOOT_FAULT_PC, offsetof(struct mmix_boot_fault, pc));
	DEFINE(BOOT_FAULT_XX, offsetof(struct mmix_boot_fault, r_xx));
	DEFINE(BOOT_FAULT_YY, offsetof(struct mmix_boot_fault, r_yy));
	DEFINE(BOOT_FAULT_ZZ, offsetof(struct mmix_boot_fault, r_zz));
	DEFINE(BOOT_FAULT_RO, offsetof(struct mmix_boot_fault, r_o));
	DEFINE(BOOT_FAULT_RS, offsetof(struct mmix_boot_fault, r_s));
	DEFINE(BOOT_FAULT_BB, offsetof(struct mmix_boot_fault, r_bb));
	DEFINE(BOOT_FAULT_SIZE, sizeof(struct mmix_boot_fault));
	/* Zero-local count, globals and specials preceding the packed rG/rA. */
	DEFINE(BOOT_SEED_TOP, (1 + 256 - MMIX_BOOT_RG + 12) * sizeof(unsigned long));
	DEFINE(MMU_GLOBALS, offsetof(struct mmix_mmu_state, globals));
	DEFINE(MMU_BUSY, offsetof(struct mmix_mmu_state, busy));
	DEFINE(MMU_RP, offsetof(struct mmix_mmu_state, r_p));
	DEFINE(MMU_ROOT, offsetof(struct mmix_mmu_state, root));
	DEFINE(MMU_USER_ROOT, offsetof(struct mmix_mmu_state, user_root));
	DEFINE(MMU_RAM_END, offsetof(struct mmix_mmu_state, ram_end));
	DEFINE(TASK_STACK, offsetof(struct task_struct, stack));
	DEFINE(ENTRY_BUSY, offsetof(struct mmix_entry_state, busy));
	DEFINE(ENTRY_PHASE, offsetof(struct mmix_entry_state, phase));
	DEFINE(ENTRY_REGS, offsetof(struct mmix_entry_state, regs));
	DEFINE(ENTRY_FAULT_PC, offsetof(struct mmix_entry_state, fault_pc));
	DEFINE(ENTRY_FAULT_VA, offsetof(struct mmix_entry_state, fault_va));
	DEFINE(ENTRY_SIZE, sizeof(struct mmix_entry_state));
	DEFINE(PT_REGS, offsetof(struct pt_regs, regs));
	DEFINE(PT_R_G, offsetof(struct pt_regs, r_g));
	DEFINE(PT_R_L, offsetof(struct pt_regs, r_l));
	DEFINE(PT_R_O, offsetof(struct pt_regs, r_o));
	DEFINE(PT_R_S, offsetof(struct pt_regs, r_s));
	DEFINE(PT_R_A, offsetof(struct pt_regs, r_a));
	DEFINE(PT_R_B, offsetof(struct pt_regs, r_b));
	DEFINE(PT_R_D, offsetof(struct pt_regs, r_d));
	DEFINE(PT_R_E, offsetof(struct pt_regs, r_e));
	DEFINE(PT_R_H, offsetof(struct pt_regs, r_h));
	DEFINE(PT_R_J, offsetof(struct pt_regs, r_j));
	DEFINE(PT_R_M, offsetof(struct pt_regs, r_m));
	DEFINE(PT_R_P, offsetof(struct pt_regs, r_p));
	DEFINE(PT_R_R, offsetof(struct pt_regs, r_r));
	DEFINE(PT_R_W, offsetof(struct pt_regs, r_w));
	DEFINE(PT_R_X, offsetof(struct pt_regs, r_x));
	DEFINE(PT_R_Y, offsetof(struct pt_regs, r_y));
	DEFINE(PT_R_Z, offsetof(struct pt_regs, r_z));
	DEFINE(PT_R_BB, offsetof(struct pt_regs, r_bb));
	DEFINE(PT_R_WW, offsetof(struct pt_regs, r_ww));
	DEFINE(PT_R_XX, offsetof(struct pt_regs, r_xx));
	DEFINE(PT_R_YY, offsetof(struct pt_regs, r_yy));
	DEFINE(PT_R_ZZ, offsetof(struct pt_regs, r_zz));
	DEFINE(PT_R_Q, offsetof(struct pt_regs, r_q));
	DEFINE(PT_R_V, offsetof(struct pt_regs, r_v));
	DEFINE(PT_ROOT, offsetof(struct pt_regs, root));
	DEFINE(USER_KERNEL_SAVE, offsetof(struct mmix_user_entry, kernel_save));
	DEFINE(USER_KERNEL_C, offsetof(struct mmix_user_entry, kernel_c));
	DEFINE(USER_SHADOW_BASE, offsetof(struct mmix_user_entry, shadow_base));
	DEFINE(USER_SHADOW_END, offsetof(struct mmix_user_entry, shadow_end));
	DEFINE(USER_SHADOW_PHYSICAL, offsetof(struct mmix_user_entry, shadow_physical));
	DEFINE(USER_USER_TOP, offsetof(struct mmix_user_entry, user_top));
	DEFINE(USER_STEP_STATE, offsetof(struct mmix_user_entry, step_state));
	DEFINE(USER_ERROR, offsetof(struct mmix_user_entry, error));
	DEFINE(USER_CAPTURE, offsetof(struct mmix_user_entry, capture));
	DEFINE(USER_REGS, offsetof(struct mmix_user_entry, regs));
	DEFINE(CAP_R_G, offsetof(struct mmix_user_capture, r_g));
	DEFINE(CAP_R_L, offsetof(struct mmix_user_capture, r_l));
	DEFINE(CAP_R_O, offsetof(struct mmix_user_capture, r_o));
	DEFINE(CAP_R_S, offsetof(struct mmix_user_capture, r_s));
	DEFINE(CAP_START, offsetof(struct mmix_user_capture, start));
	return 0;
}

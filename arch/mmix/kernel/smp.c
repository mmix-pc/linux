// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cpu.h>
#include <linux/completion.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/irq.h>
#include <linux/iopoll.h>
#include <linux/suspend.h>
#include <linux/sched/clock.h>
#include "process.h"
#include <asm/tlbflush.h>
#include <linux/init_task.h>
#include <linux/smp.h>
#include <asm/boot.h>
#include <asm/irqflags.h>
#include "cpu_local.h"
#include "smp_boot.h"
#include "ipi.h"
#include "time.h"

static unsigned long secondary_launch[CONFIG_NR_CPUS];
/* Only these release words remain live while the image overwrites RAM. */
static unsigned long restart_slot[CONFIG_NR_CPUS] __nosavedata;
static unsigned long parked[CONFIG_NR_CPUS] __nosavedata;
static unsigned long park_frame[CONFIG_NR_CPUS];
static DECLARE_COMPLETION(secondary_running);

/* Bootstrap storage stays owned even if a CPU fails to acknowledge startup. */
static unsigned char secondary_stacks[CONFIG_NR_CPUS][MMIX_BOOT_STACK_SIZE]
	__aligned(PAGE_SIZE);
static unsigned long secondary_rstack[CONFIG_NR_CPUS]
	[MMIX_BOOT_RSTACK_SIZE / sizeof(unsigned long)] __aligned(PAGE_SIZE);

void __init mmix_smp_discover(void)
{
	unsigned int cpu;

	for (cpu = 0; cpu < mmix_get_boot_info()->nr_cpus; cpu++) {
		mmix_cpu_states[cpu].id = cpu;
		set_cpu_possible(cpu, true);
		set_cpu_present(cpu, true);
	}
}

void __noreturn mmix_secondary_park(void)
{
	struct mmix_secondary_boot *boot = &mmix_secondary_boot[mmix_cpu_id()];

	/* No current task, allocator, scheduler or IRQ service is admitted here. */
	asm volatile("GET %0,rO\n\tGET %1,rS\n\tOR %2,r254,0\n\t"
		     "GET %3,rT\n\tGET %4,rTT\n\tGET %5,rV\n\tGET %6,rC"
		     : "=r" (boot->r_o), "=r" (boot->r_s), "=r" (boot->sp),
		       "=r" (boot->r_t), "=r" (boot->r_tt), "=r" (boot->r_v),
		       "=r" (boot->r_c) : : "memory");
	mmix_ipi_cpu_start();
	/* Publish both the bootstrap observations and IPI readiness. */
	smp_store_release(&boot->status, MMIX_SECONDARY_PARKED);
	/* Acquire each stop request before leaving permanent bootstrap storage. */
	while (!smp_load_acquire(&mmix_secondary_abort)) {
		/* Acquire the idle task's complete kernel context before leaving parking. */
		unsigned long seed = smp_load_acquire(&secondary_launch[boot->cpu]);

		if (IS_ENABLED(CONFIG_HIBERNATION) && seed == MMIX_PARK_BOOT_CPU) {
			if (cmpxchg(&secondary_launch[boot->cpu], seed, 0) == seed) {
				mmix_ipi_cpu_retire();
				mmix_wait_park(&restart_slot[boot->cpu], &park_frame[boot->cpu],
					       &parked[boot->cpu], &boot->status);
				mmix_ipi_cpu_start();
			}
			continue;
		}
		if (seed)
			mmix_enter_secondary(seed);
		cpu_relax();
	}
	mmix_ipi_cpu_retire();
	/* Only permanent bootstrap storage is accessed after this release. */
	smp_store_release(&boot->status, MMIX_SECONDARY_STOPPED);
	for (;;)
		cpu_relax();
}

static void __init release_secondary(unsigned int cpu, const struct mmix_boot_info *info)
{
	struct mmix_secondary_boot *boot = &mmix_secondary_boot[cpu];
	struct mmix_cpu_state *state = &mmix_cpu_states[cpu];
	unsigned long *seed = secondary_rstack[cpu];
	unsigned int top = 1 + 256 - MMIX_BOOT_RG + 12;

	state->mmu.root = init_mm.pgd;
	state->mmu.ram_end = info->ram_size;
	boot->root = (unsigned long)init_mm.pgd;
	boot->ram_end = info->ram_size;
	boot->vector = (unsigned long)mmix_cpu_vectors + cpu * MMIX_CPU_VECTOR_SIZE;
	boot->r_c = __pa(state->continuation) | 6;
	seed[1 + 254 - MMIX_BOOT_RG] = (unsigned long)secondary_stacks[cpu] +
		MMIX_BOOT_STACK_SIZE;
	seed[top] = (unsigned long)MMIX_BOOT_RG << 56;
	boot->seed = (unsigned long)&seed[top];
	/* Publish stacks, roots and locator before the secondary's acquire. */
	smp_store_release(&boot->release, 1);
}

static bool __init valid_snapshot(unsigned int cpu)
{
	struct mmix_secondary_boot *boot = &mmix_secondary_boot[cpu];
	struct mmix_cpu_state *state = &mmix_cpu_states[cpu];
	unsigned long *seed = secondary_rstack[cpu];

	return boot->r_t == boot->vector && boot->r_v == MMIX_RV_SOFTWARE &&
	       boot->r_tt == (unsigned long)mmix_secondary_fault &&
	       boot->r_c == (__pa(state->continuation) | 6) &&
	       boot->r_o >= (unsigned long)seed &&
	       boot->r_o < (unsigned long)seed + MMIX_BOOT_RSTACK_SIZE &&
	       boot->r_s >= (unsigned long)seed &&
	       boot->r_s < (unsigned long)seed + MMIX_BOOT_RSTACK_SIZE &&
	       boot->sp >= (unsigned long)secondary_stacks[cpu] &&
	       boot->sp <= (unsigned long)secondary_stacks[cpu] + MMIX_BOOT_STACK_SIZE;
}

static void request_stop(void)
{
	unsigned int cpu;

	/* Every barrier and parked CPU polls this permanent release record. */
	smp_store_release(&mmix_secondary_abort, 1);
	for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++)
		if (cpu != mmix_cpu_id())
			mmix_ipi_send_stop(cpu);
	mmix_ipi_cpu_retire();
}

static bool secondary_stopped(unsigned int cpu)
{
	/* Acquire the terminal state after the peer retires its work. */
	unsigned long status = smp_load_acquire(&mmix_secondary_boot[cpu].status);

	return status == MMIX_SECONDARY_STOPPED || status == MMIX_SECONDARY_FAILED;
}

struct secondary_watchdog {
	u64 progress;
	u64 last;
	unsigned int stalled;
	bool expired;
};

/*
 * time_init() has registered the MMIX counter before generic timekeeping
 * switches away from jiffies. Only a new handoff or acknowledgment buys
 * another interval. Give every slot a final scan after the deadline.
 */
static bool __init secondary_timeout(struct secondary_watchdog *watch, bool advanced)
{
	const u64 timeout = CONFIG_MMIX_SECONDARY_TIMEOUT * NSEC_PER_SEC;
	u64 now = sched_clock();

	if (!advanced && watch->expired)
		return true;
	if (advanced) {
		watch->progress = now;
		watch->stalled = 0;
		watch->expired = false;
	} else {
		/* A frozen counter must not strand the boot CPU. */
		watch->stalled = now == watch->last ? watch->stalled + 1 : 0;
		watch->expired = now - watch->progress >= timeout || watch->stalled >= 1000000;
		cpu_relax();
	}
	watch->last = now;
	return false;
}

static void __init stop_boot_secondaries(void)
{
	struct secondary_watchdog watch = {};
	unsigned long pending = 0;
	unsigned int cpu;

	request_stop();
	for (cpu = 1; cpu < CONFIG_NR_CPUS; cpu++)
		if (READ_ONCE(mmix_secondary_boot[cpu].claim))
			pending |= BIT(cpu);

	watch.progress = sched_clock();
	while (pending) {
		unsigned long before = pending;

		for_each_set_bit(cpu, &pending, CONFIG_NR_CPUS)
			if (secondary_stopped(cpu))
				pending &= ~BIT(cpu);
		if (secondary_timeout(&watch, before != pending))
			break;
	}
	for_each_set_bit(cpu, &pending, CONFIG_NR_CPUS)
		pr_emerg("MMIX: CPU %u early stop timed out\n", cpu);
}

void __init smp_prepare_cpus(unsigned int max_cpus)
{
	const struct mmix_boot_info *info = mmix_get_boot_info();
	struct secondary_watchdog watch = {};
	unsigned long pending = GENMASK(info->nr_cpus - 1, 0) & ~BIT(0);
	unsigned int cpu;

	watch.progress = sched_clock();
	while (pending) {
		bool advanced = false;

		/* Release each validated peer without waiting for earlier IDs. */
		for (cpu = 1; cpu < info->nr_cpus; cpu++) {
			struct mmix_secondary_boot *boot = &mmix_secondary_boot[cpu];
			unsigned long status;

			/* Acquire the loader handoff or the complete parked snapshot. */
			status = smp_load_acquire(&boot->status);

			if (READ_ONCE(mmix_secondary_abort))
				goto fail;
			if (!boot->release) {
				if (status == MMIX_SECONDARY_WAITING)
					continue;
				if (status != MMIX_SECONDARY_ENTERED || boot->fdt != info->fdt ||
				    boot->loader_rs != info->loader_stack[cpu])
					goto fail;
				release_secondary(cpu, info);
			} else if (pending & BIT(cpu)) {
				if (status == MMIX_SECONDARY_ENTERED)
					continue;
				if (status != MMIX_SECONDARY_PARKED || !valid_snapshot(cpu))
					goto fail;
				pending &= ~BIT(cpu);
			} else {
				if (status != MMIX_SECONDARY_PARKED)
					goto fail;
				continue;
			}
			advanced = true;
		}
		if (secondary_timeout(&watch, advanced)) {
			cpu = __ffs(pending);
			goto fail;
		}
	}
	for (cpu = 1; cpu < info->nr_cpus; cpu++)
		pr_info("MMIX: CPU %u prepared and parked (offline)\n", cpu);
	return;
fail:
	for (unsigned int i = 1; i < info->nr_cpus; i++)
		pr_err("MMIX: CPU %u status=%lu release=%lu abort=%lu\n", i,
		       READ_ONCE(mmix_secondary_boot[i].status),
		       READ_ONCE(mmix_secondary_boot[i].release), READ_ONCE(mmix_secondary_abort));
	stop_boot_secondaries();
	panic("MMIX: secondary CPU %u startup failed", cpu);
}

void __noreturn mmix_secondary_main(void)
{
	unsigned int cpu = mmix_cpu_id();

	arch_local_irq_restore(MMIX_KERNEL_FAULT_MASK);
	current->thread.started = 1;
	mmgrab(&init_mm);
	current->active_mm = &init_mm;
	cpumask_set_cpu(cpu, mm_cpumask(&init_mm));
	notify_cpu_starting(cpu);
	mmix_timer_cpu_start();
	local_flush_tlb_all();
	mmix_ipi_cpu_online();
	mmix_ipi_flush_poll();
	set_cpu_online(cpu, true);
	complete(&secondary_running);
	local_irq_enable();
	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}

int __cpu_up(unsigned int cpu, struct task_struct *idle)
{
	int err;

	if (cpu >= CONFIG_NR_CPUS || !cpu_present(cpu) || cpu_online(cpu))
		return -EINVAL;
	reinit_completion(&secondary_running);
	if (IS_ENABLED(CONFIG_HOTPLUG_CPU) && smp_load_acquire(&parked[cpu])) {
		/* The idle thread survives hotplug; its initial SAVE frame does not. */
		err = mmix_prepare_thread(idle, (void *)idle->thread.function,
					  (void *)idle->thread.argument);
		if (err)
			return err;
		smp_store_release(&restart_slot[cpu], idle->thread.save);
	} else {
		if (!mmix_ipi_ready(cpu))
			return -EINVAL;
		smp_store_release(&secondary_launch[cpu], idle->thread.save);
		mmix_ipi_kick(BIT(cpu));
	}
	if (!wait_for_completion_timeout(&secondary_running, msecs_to_jiffies(5000))) {
		mmix_smp_stop();
		panic("MMIX: CPU %u online startup timed out", cpu);
	}
	return 0;
}

#ifdef CONFIG_HOTPLUG_CPU
bool arch_cpu_is_hotpluggable(int cpu)
{
	return cpu != 0;
}

int __cpu_disable(void)
{
	unsigned int cpu = mmix_cpu_id();

	if (!cpu)
		return -EBUSY;
	set_cpu_online(cpu, false);
	irq_migrate_all_off_this_cpu();
	mmix_ipi_flush_poll();
	return 0;
}

void __noreturn arch_cpu_idle_dead(void)
{
	unsigned int cpu = mmix_cpu_id();

	mmix_ipi_cpu_retire();
	mmix_wait_park(&restart_slot[cpu], &park_frame[cpu], &parked[cpu],
		       &mmix_secondary_boot[cpu].status);
	unreachable();
}

static int wait_parked(unsigned int cpu)
{
	unsigned long state;

	return read_poll_timeout_atomic(smp_load_acquire, state, state,
					1, 5000000, false, &parked[cpu]);
}

void __cpu_die(unsigned int cpu)
{
	if (wait_parked(cpu))
		panic("MMIX: CPU%u failed to park", cpu);
	clear_tasks_mm_cpumask(cpu);
	cpumask_clear_cpu(cpu, mm_cpumask(&init_mm));
}
#endif

#ifdef CONFIG_HIBERNATION
/* Saved with the image: these CPUs must return to the boot IPI service. */
static unsigned long boot_parked;
static bool park_recovery_failed;

void mmix_thaw_boot_cpus(void)
{
	unsigned int cpu;

	for_each_set_bit(cpu, &boot_parked, CONFIG_NR_CPUS) {
		unsigned long cmd;

		/* A failed rendezvous may still have an unclaimed park request. */
		if (cmpxchg(&secondary_launch[cpu], MMIX_PARK_BOOT_CPU, 0) ==
		    MMIX_PARK_BOOT_CPU)
			continue;
		smp_store_release(&restart_slot[cpu], MMIX_RETURN_TO_BOOT);
		if (read_poll_timeout_atomic(smp_load_acquire, cmd,
					     !cmd && mmix_ipi_ready(cpu),
					     1, 5000000, false, &restart_slot[cpu])) {
			park_recovery_failed = true;
			pr_err("MMIX: CPU%u did not return to its boot stack\n", cpu);
		}
	}
	boot_parked = 0;
}

int mmix_freeze_boot_cpus(void)
{
	unsigned int cpu;

	if (park_recovery_failed || mmix_cpu_id() || num_online_cpus() != 1)
		return -EBUSY;
	for (cpu = 1; cpu < swsusp_hardware_signature; cpu++) {
		if (smp_load_acquire(&parked[cpu]))
			continue;
		/* maxcpus may have left this CPU serving IPIs on its boot stack. */
		if (!mmix_ipi_ready(cpu))
			goto fail;
		__set_bit(cpu, &boot_parked);
		smp_store_release(&secondary_launch[cpu], MMIX_PARK_BOOT_CPU);
		if (wait_parked(cpu))
			goto fail;
	}
	return 0;
fail:
	mmix_thaw_boot_cpus();
	return -EBUSY;
}

#endif

void __init smp_cpus_done(unsigned int max_cpus)
{
	pr_info("MMIX: kernel scheduling ready; %u CPU online\n",
		num_online_cpus());
}

void mmix_smp_stop(void)
{
	unsigned int cpu, attempt;

	/* Panic and suspend paths cannot depend on a running clock. */
	request_stop();
	for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
		if (cpu == mmix_cpu_id() ||
		    (!READ_ONCE(mmix_secondary_boot[cpu].claim) && !cpu_online(cpu)))
			continue;
		for (attempt = 0; attempt < 1000000; attempt++) {
			if (secondary_stopped(cpu))
				break;
			cpu_relax();
		}
		if (attempt == 1000000)
			pr_emerg("MMIX: CPU %u stop acknowledgement missing\n", cpu);
	}
}

void smp_send_stop(void)
{
	mmix_smp_stop();
}

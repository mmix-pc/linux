// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/cpu.h>
#include <linux/workqueue.h>
#include <linux/mm.h>
#include <linux/reboot.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/current.h>
#include <asm/rstack.h>
#include <asm/irqflags.h>
#include <asm/smp.h>
#include <asm/spawn.h>
#include "process.h"
#include "user_entry.h"
#include "signal.h"
#include "vfork.h"

struct mmix_rstack {
	struct work_struct work;
	struct vm_struct *area;
	struct page *pages[MMIX_RSTACK_SIZE / PAGE_SIZE];
};

#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
static atomic_long_t rstack_allocations = ATOMIC_LONG_INIT(0);
static atomic_long_t rstack_releases = ATOMIC_LONG_INIT(0);

unsigned long mmix_rstack_allocated(void)
{
	return atomic_long_read(&rstack_allocations);
}

unsigned long mmix_rstack_released(void)
{
	return atomic_long_read(&rstack_releases);
}

static unsigned long count_stack_owners(unsigned long *workers)
{
	struct task_struct *group, *task;
	unsigned long owners = 0;
	unsigned int cpu;

	*workers = 0;
	rcu_read_lock();
	for_each_process_thread(group, task) {
		unsigned int flags = READ_ONCE(task->flags);

		if ((flags & PF_EXITING) || !READ_ONCE(task->thread.rstack))
			continue;
		owners++;
		if (flags & PF_WQ_WORKER)
			(*workers)++;
	}
	/* Idle threads are outside the process list. The boot stack is static. */
	for_each_possible_cpu(cpu) {
		task = idle_task(cpu);
		if (task && READ_ONCE(task->thread.rstack))
			owners++;
	}
	rcu_read_unlock();
	return owners;
}

/* A reaped task can retain its stack through final put and deferred work. */
bool mmix_rstack_snapshot(unsigned long *allocated, unsigned long *released,
			  unsigned long *workers)
{
	unsigned long owners, again;

	*allocated = mmix_rstack_allocated();
	*released = mmix_rstack_released();
	owners = count_stack_owners(workers);
	return *allocated >= *released && *allocated - *released == owners &&
		count_stack_owners(&again) == owners && *workers == again &&
		*allocated == mmix_rstack_allocated() && *released == mmix_rstack_released();
}
#endif

#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
static atomic_t rstack_fail_step = ATOMIC_INIT(-1);

void mmix_rstack_fail_after(int steps)
{
	atomic_set(&rstack_fail_step, steps);
}

static bool rstack_fail(void)
{
	return atomic_read(&rstack_fail_step) >= 0 &&
		atomic_dec_return(&rstack_fail_step) < 0;
}
#else
static inline bool rstack_fail(void)
{
	return false;
}
#endif

static void free_rstack(struct mmix_rstack *stack)
{
	unsigned int i;

	if (!stack)
		return;
	if (stack->area) {
		unsigned long base = (unsigned long)stack->area->addr + PAGE_SIZE;

		vm_area_unmap_pages(stack->area, base, base + MMIX_RSTACK_SIZE);
		free_vm_area(stack->area);
	}
	for (i = 0; i < ARRAY_SIZE(stack->pages); i++)
		if (stack->pages[i])
			__free_page(stack->pages[i]);
#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
	atomic_long_inc(&rstack_releases);
#endif
	kfree(stack);
}

static void release_rstack_work(struct work_struct *work)
{
	free_rstack(container_of(work, struct mmix_rstack, work));
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	*dst = *src;
	/* Allocation belongs to copy_thread, after generic duplication succeeds. */
	memset(&dst->thread, 0, sizeof(dst->thread));
	return 0;
}

void arch_release_task_struct(struct task_struct *task)
{
	/* Final task release, including failed forks; never the running task. */
	mmix_spawn_drop(task);
	mmix_signal_free(task);
	kfree(task->thread.user_entry);
	mmix_user_rstack_free(&task->thread.user_state);
	if (task->thread.rstack)
		schedule_work(&task->thread.rstack->work);
}

void exit_thread(struct task_struct *task)
{
	struct mmix_user_entry *entry = task->thread.user_entry;

	/* Fatal signal selection can bypass both notification and entry return. */
	if (entry) {
		mmix_step_cancel(entry);
		if (entry->step_notification_owner) {
			put_task_struct(entry->step_notification_owner);
			entry->step_notification_owner = NULL;
		}
	}
	/* Published tasks detach at mm_release; failed forks still hold their mm. */
	mmix_rstack_detach(task, task->mm);
	mmix_vfork_detach(task, task->mm);
	mmix_spawn_drop(task);
}

void release_thread(struct task_struct *task)
{
	/* The saved context remains owned until arch_release_task_struct. */
}

int mmix_prepare_thread(struct task_struct *task, int (*function)(void *), void *argument)
{
	unsigned long base = task->thread.rstack_base;
	unsigned long limit = task->thread.rstack_limit;
	unsigned long sp = (unsigned long)task->stack;
	struct mmix_switch_seed *seed = (void *)base;

	if (!function || (long)function >= 0 || ((unsigned long)function & 3) ||
	    sp < VMALLOC_START || sp > VMALLOC_END - THREAD_SIZE ||
	    (sp & (PAGE_SIZE - 1)) || base < VMALLOC_START ||
	    (base & (PAGE_SIZE - 1)) || limit <= base || limit > VMALLOC_END ||
	    limit - base != MMIX_RSTACK_SIZE ||
	    (sp < limit && sp + THREAD_SIZE > base))
		return -EINVAL;
	memset(seed, 0, sizeof(*seed));
	seed->globals[230 - MMIX_BOOT_RG] = (unsigned long)task;
	memset(task_pt_regs(task), 0, sizeof(struct pt_regs));
	task_pt_regs(task)->pc = (unsigned long)function;
	task_pt_regs(task)->syscall_nr = -1;
	seed->globals[254 - MMIX_BOOT_RG] = (unsigned long)task_pt_regs(task);
	seed->ga = (unsigned long)MMIX_BOOT_RG << 56;
	task->thread.save = (unsigned long)&seed->ga;
	task->thread.function = (unsigned long)function;
	task->thread.argument = (unsigned long)argument;
	task->thread.started = 0;
	return 0;
}

static int user_child(void *unused)
{
	int error = mmix_user_enter(current->thread.user_state, NULL, NULL);

	/* Failed child admission must not terminate already-running peers. */
	return error ? SIGSEGV : 0;
}

int copy_thread(struct task_struct *task, const struct kernel_clone_args *args)
{
	struct mmix_rstack *stack;
	bool fresh_stack = !args->fn && args->stack;
	unsigned long base;
	unsigned int i;
	int err = -ENOMEM;

	/* Native shared-mm children need either a fresh root or a vfork checkpoint. */
	if (!args->fn) {
		if (current->thread.spawn_event)
			return -EOPNOTSUPP;
		if (!current->thread.user_state)
			return -EOPNOTSUPP;
		if (fresh_stack) {
			if (!IS_ENABLED(CONFIG_MMIX_THREAD_ENTRY))
				return -EOPNOTSUPP;
			if ((args->stack & 7) || args->stack > TASK_SIZE)
				return -EINVAL;
		} else {
			if (args->flags & CLONE_THREAD)
				return -EINVAL;
			if ((args->flags & CLONE_VM) && !(args->flags & CLONE_VFORK))
				return -EOPNOTSUPP;
		}
	}
	if (rstack_fail())
		return -ENOMEM;
	stack = kzalloc_obj(*stack);
	if (!stack)
		return -ENOMEM;
#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
	atomic_long_inc(&rstack_allocations);
#endif
	INIT_WORK(&stack->work, release_rstack_work);
	for (i = 0; i < ARRAY_SIZE(stack->pages); i++) {
		if (rstack_fail())
			goto fail;
		stack->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!stack->pages[i])
			goto fail;
	}
	/* Leave the first page absent; get_vm_area adds the upper guard. */
	if (rstack_fail())
		goto fail;
	stack->area = get_vm_area(MMIX_RSTACK_SIZE + PAGE_SIZE, VM_SPARSE);
	if (!stack->area)
		goto fail;
	base = (unsigned long)stack->area->addr + PAGE_SIZE;
	for (i = 0; i < ARRAY_SIZE(stack->pages); i++) {
		unsigned long address = base + i * PAGE_SIZE;

		err = -ENOMEM;
		if (rstack_fail())
			goto fail;
		err = vm_area_map_pages(stack->area, address, address + PAGE_SIZE,
					&stack->pages[i]);
		if (err)
			goto fail;
	}
	err = -ENOMEM;
	if (rstack_fail())
		goto fail;
	task->thread.rstack_base = base;
	task->thread.rstack_limit = base + MMIX_RSTACK_SIZE;
	err = mmix_prepare_thread(task, args->fn ?: user_child, args->fn_arg);
	if (err)
		goto fail;
	if (!args->fn) {
		struct mmix_user_state *state;

		/* Generic clone and clone3 have validated flags before this point. */
		if (!fresh_stack && (args->flags & CLONE_VM) &&
		    !current->thread.vfork_prepare) {
			err = mmix_vfork_prepare();
			if (err)
				goto fail;
		}
		task->thread.user_state = mmix_user_rstack_dup(current->thread.user_state);
		if (!task->thread.user_state) {
			err = -ENOMEM;
			goto fail;
		}
		state = mmix_user_rstack_state(task->thread.user_state);
		state->regs.regs[231] = 0;
		if (fresh_stack) {
			unsigned long root;

			task->thread.rstack_owner = task->mm == current->mm ?
				mmix_rstack_owner_create(task->mm, &task->thread.rstack_chain,
							 &root) :
				mmix_rstack_owner_fork_root(task->mm,
					&task->thread.rstack_chain, &root);
			if (IS_ERR(task->thread.rstack_owner)) {
				err = PTR_ERR(task->thread.rstack_owner);
				task->thread.rstack_owner = NULL;
				goto fail;
			}
			memset(state->regs.regs, 0, 230 * sizeof(unsigned long));
			state->regs.r_l = 0;
			state->regs.r_o = root;
			state->regs.r_j = 0;
			state->regs.regs[253] = 0;
			state->regs.regs[254] = args->stack;
			state->regs.regs[231] = 0;

			memset(&state->pending, 0, sizeof(state->pending));
			state->pending.start = root;
		} else {
			task->thread.rstack_chain = current->thread.rstack_chain;
		}
		if (args->flags & CLONE_SETTLS)
			state->regs.regs[230] = args->tls;
		if (!fresh_stack && task->thread.rstack_chain) {
			task->thread.rstack_owner =
				mmix_rstack_owner_alloc(task->mm, task->thread.rstack_chain);
			if (IS_ERR(task->thread.rstack_owner)) {
				err = PTR_ERR(task->thread.rstack_owner);
				task->thread.rstack_owner = NULL;
				goto fail;
			}
		}
		if (!fresh_stack) {
			task->thread.context_bounds = current->thread.context_bounds;
			err = mmix_signal_dup(task);
			if (err)
				goto fail;
		}
		if (!fresh_stack && (args->flags & CLONE_VM)) {
			err = mmix_vfork_attach(task);
			if (err)
				goto fail;
		}
	}
	if (!args->fn)
		mmix_spawn_attach(task);
	task->thread.rstack = stack;
	return 0;
fail:
	mmix_signal_free(task);
	mmix_user_rstack_free(&task->thread.user_state);
	mmix_rstack_detach(task, task->mm);
	free_rstack(stack);
	memset(&task->thread, 0, sizeof(task->thread));
	return err;
}

void __noreturn mmix_ret_from_fork(struct task_struct *prev)
{
	int (*function)(void *) = (void *)current->thread.function;
	void *argument = (void *)current->thread.argument;
	int result;

	schedule_tail(prev);
	local_irq_enable();
	result = function(argument);
	if (!result && current->thread.exec_pending) {
		mmix_user_enter(current->thread.user_state, NULL, NULL);
		do_group_exit(SIGSEGV);
	}
	do_exit(result);
}

void arch_cpu_idle(void)
{
	/* Masked interrupts wake SYNC 4; the generic idle loop enables IRQs. */
	asm volatile("SYNC 4" ::: "memory");
}

void machine_halt(void)
{
	mmix_smp_stop();
	asm volatile("PUT rK,0" ::: "memory");
	for (;;)
		cpu_relax();
}

void machine_power_off(void)
{
	mmix_smp_stop();
	local_irq_disable();
	do_kernel_power_off();
	for (;;)
		cpu_relax();
}

void machine_restart(char *command)
{
	mmix_smp_stop();
	local_irq_disable();
	do_kernel_restart(command);
	for (;;)
		cpu_relax();
}

void flush_thread(void)
{
	/* old-image intent cannot survive the exec commit point. */
	if (current->thread.user_entry)
		mmix_step_cancel(current->thread.user_entry);

	mmix_signal_free(current);
	current->thread.rstack_chain = 0;
	/* Crossing the exec commit point discards the previous user snapshot. */
	current->thread.exec_pending = false;
	current->thread.exec_committed = true;
	mmix_user_rstack_free(&current->thread.user_state);
	task_pt_regs(current)->syscall_nr = -1;
}

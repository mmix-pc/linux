// SPDX-License-Identifier: GPL-2.0-only
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <asm/rstack.h>
#include <asm/spawn.h>
#include "signal.h"
#include "process.h"
#include "rstack_context.h"
#include "user_rstack.h"
#include "user_entry.h"
#include "vfork.h"

static int rstack_stats_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "user_states_live %ld\n", mmix_user_rstack_live());
	seq_printf(seq, "kernel_stacks_allocated %lu\n", mmix_rstack_allocated());
	seq_printf(seq, "kernel_stacks_released %lu\n", mmix_rstack_released());
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rstack_stats);
DEFINE_SHOW_ATTRIBUTE(mmix_context_stats);

static unsigned long workqueue_stacks_live(void)
{
	struct task_struct *group, *task;
	unsigned long count = 0;

	rcu_read_lock();
	for_each_process_thread(group, task) {
		if ((READ_ONCE(task->flags) & PF_WQ_WORKER) &&
		    READ_ONCE(task->thread.rstack))
			count++;
	}
	rcu_read_unlock();
	return count;
}

static int workqueue_rstack_stats_show(struct seq_file *seq, void *unused)
{
	unsigned long allocated, released, workers, allocated_after, released_after;
	bool stable;

	/* Retry in the observer if task creation or final release overlaps sampling. */
	allocated = mmix_rstack_allocated();
	released = mmix_rstack_released();
	workers = workqueue_stacks_live();
	stable = workers == workqueue_stacks_live();
	allocated_after = mmix_rstack_allocated();
	released_after = mmix_rstack_released();
	stable = stable && allocated == allocated_after && released == released_after;
	seq_printf(seq, "kernel_stacks_allocated %lu\n", allocated_after);
	seq_printf(seq, "kernel_stacks_released %lu\n", released_after);
	seq_printf(seq, "workqueue_stacks_live %lu\n", workers);
	seq_printf(seq, "stable %u\n", stable);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(workqueue_rstack_stats);

static int signal_stats_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "domains_live %ld\n", mmix_rstack_domains_live());
	seq_printf(seq, "activations_live %ld\n", mmix_signal_live());
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(signal_stats);

static int vfork_stats_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "sessions_live %ld\n", mmix_vfork_live());
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vfork_stats);

static int spawn_stats_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "events_live %ld\n", mmix_spawn_events_live());
	seq_printf(seq, "producers_live %ld\n", mmix_spawn_producers_live());
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(spawn_stats);

static int spawn_failure;
static int domain_failure;
static int user_state_failure;
static int entry_failure;

static ssize_t fail_after_write(struct file *file, const char __user *buffer,
				size_t count, loff_t *position)
{
	int step, error;

	if (*position)
		return -EINVAL;
	error = kstrtoint_from_user(buffer, count, 10, &step);
	if (error)
		return error;
	if (step < -1 || step > 32)
		return -EINVAL;
	if (file->private_data == &spawn_failure)
		mmix_spawn_fail_after(step);
	else if (file->private_data == &domain_failure)
		mmix_rstack_domain_fail_after(step);
	else if (file->private_data == &user_state_failure)
		mmix_user_rstack_fail_after(step);
	else if (file->private_data == &entry_failure)
		mmix_user_entry_fail_after(step);
	else
		mmix_rstack_fail_after(step);
	*position += count;
	return count;
}

static const struct file_operations fail_after_fops = {
	.open = simple_open,
	.write = fail_after_write,
	.llseek = noop_llseek,
};

static int __init user_test_init(void)
{
	struct dentry *dir, *file;

	dir = debugfs_create_dir("mmix", NULL);
	if (IS_ERR(dir))
		return PTR_ERR(dir);
	file = debugfs_create_file("rstack_stats", 0400, dir, NULL, &rstack_stats_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("context_stats", 0400, dir, NULL, &mmix_context_stats_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("signal_stats", 0400, dir, NULL, &signal_stats_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("workqueue_rstack_stats", 0400, dir, NULL,
				   &workqueue_rstack_stats_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("vfork_stats", 0400, dir, NULL, &vfork_stats_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("spawn_stats", 0400, dir, NULL,
				   &spawn_stats_fops);
	if (IS_ERR(file))
		return PTR_ERR(file);
	file = debugfs_create_file("spawn_fail_after", 0200, dir,
				   &spawn_failure, &fail_after_fops);
	if (IS_ERR(file))
		return PTR_ERR(file);
	file = debugfs_create_file("rstack_fail_after", 0200, dir, NULL,
				   &fail_after_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("domain_fail_after", 0200, dir,
				   &domain_failure, &fail_after_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("user_state_fail_after", 0200, dir,
				   &user_state_failure, &fail_after_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	file = debugfs_create_file("entry_fail_after", 0200, dir,
				   &entry_failure, &fail_after_fops);
	if (IS_ERR(file)) {
		debugfs_remove(dir);
		return PTR_ERR(file);
	}
	return 0;
}
late_initcall(user_test_init);

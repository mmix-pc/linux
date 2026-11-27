// SPDX-License-Identifier: GPL-2.0-only
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/sizes.h>
#include <linux/random.h>
#include <linux/pagemap.h>
#include <linux/siphash.h>
#include <linux/seq_file.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/rstack.h>
#include "rstack_context.h"
#include "user_entry.h"

/* The active record lends its owner to thread_struct until switched out. */
struct mmix_saved_context {
	struct mmix_saved_context *next;
	struct mmix_rstack_owner *owner;
	u64 handle, chain;
	unsigned long execution_base;
	struct mmix_context_bounds bounds;
	bool has_live;
	siphash_key_t image_key;
	sigset_t mask;
	struct user_regs_struct regs;
};

static atomic64_t sequence = ATOMIC64_INIT(0);

static struct mmix_saved_context *alloc_context(void)
{
	struct mmix_saved_context *c = kzalloc_obj(*c, GFP_KERNEL_ACCOUNT);

	if (c) {
		get_random_bytes(&c->image_key, sizeof(c->image_key));
		c->handle = (u64)atomic64_fetch_add_unless(&sequence, 1, -1) + 1;
		if (!c->handle) {
			kfree(c);
			return NULL;
		}
	}
	return c;
}

void mmix_contexts_free(struct task_struct *task)
{
	struct mmix_saved_context *c;

	task->thread.context_bounds = (struct mmix_context_bounds){};
	while ((c = task->thread.contexts)) {
		task->thread.contexts = c->next;
		mmix_rstack_owner_free(c->owner);
		kfree(c);
	}
}

static bool mapped(unsigned long first, unsigned long end, vm_flags_t flags)
{
	struct vm_area_struct *vma;
	bool valid;

	if (!first || first >= end || end > TASK_SIZE)
		return false;
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, first);
	valid = vma && end <= vma->vm_end && (vma->vm_flags & flags) == flags &&
		!vma_is_arch_owned(vma);
	mmap_read_unlock(current->mm);
	return valid;
}

static long create_context(unsigned long address, u64 __user *output)
{
	struct mmix_context_create req;
	struct mmix_saved_context *c;
	unsigned long base = 0;
	int err;

	if (copy_from_user(&req, (void __user *)address, sizeof(req)))
		return -EFAULT;
	if (req.version != MMIX_RSTACK_CONTEXT_VERSION || req.size != sizeof(req) || (req.pc & 3) || req.length > TASK_SIZE ||
	    req.stack > TASK_SIZE - req.length || req.sp <= req.stack ||
	    req.sp > req.stack + req.length || (req.sp & 7))
		return -EINVAL;
	if (!mapped(req.stack, req.stack + req.length, VM_WRITE) ||
	    !mapped(req.pc, req.pc + 4, VM_EXEC))
		return -EFAULT;
	c = alloc_context();
	if (!c)
		return -ENOMEM;
	c->owner = mmix_rstack_owner_create(current->mm, &c->chain, &base);
	if (IS_ERR(c->owner)) {
		err = PTR_ERR(c->owner);
		goto free;
	}
	c->bounds.low = req.stack;
	c->bounds.high = req.stack + req.length;
	c->execution_base = base;
	c->regs.pc = req.pc;
	c->regs.r_g = 230;
	c->regs.r_o = base;
	c->regs.regs[231] = req.argument;
	c->regs.regs[254] = req.sp;
	c->mask.sig[0] = req.mask;
	if (put_user(c->handle, output)) {
		mmix_rstack_owner_free(c->owner);
		err = -EFAULT;
		goto free;
	}
	c->next = current->thread.contexts;
	current->thread.contexts = c;
	return 0;
free:
	kfree(c);
	return err;
}

static void finish_transfer(struct mmix_user_entry *entry, const struct mmix_user_state *next)
{
	clear_restore_sigmask();
	current->restart_block.fn = do_no_restart_syscall;
	entry->syscall_result = false;
	entry->regs.pc = entry->regs.r_ww = next->regs.pc;
	entry->regs.r_xx = 1UL << 63;
	entry->regs.r_yy = entry->regs.r_zz = 0;
	entry->regs.syscall_nr = -1;
	memset(entry->regs.syscall_args, 0, sizeof(entry->regs.syscall_args));
}

static struct mmix_saved_context *active_record(void)
{
	struct mmix_saved_context *c;

	for (c = current->thread.contexts; c; c = c->next)
		if (!c->owner)
			return c;
	return NULL;
}

static void install_context(struct mmix_user_entry *entry, struct mmix_user_state *next,
			    struct mmix_saved_context *anchor, u64 mask, u64 gateway, u64 argument);

static long swap_context(struct mmix_user_entry *entry, struct mmix_saved_context *dst,
			 u64 __user *output, const struct mmix_context_gate *gate)
{
	struct mmix_user_state *live = mmix_user_rstack_state(entry->stack);
	struct mmix_user_rstack_state *staged;
	struct mmix_user_state *next;
	struct mmix_rstack_domain *domain;
	struct mmix_saved_context *src;
	unsigned long base, top;
	bool fresh;
	int err;

	src = active_record();
	fresh = !src;
	if (fresh) {
		src = alloc_context();
		if (!src)
			return -ENOMEM;
	}
	staged = mmix_user_rstack_alloc();
	if (!staged) {
		err = -ENOMEM;
		goto out;
	}
	next = mmix_user_rstack_state(staged);
	next->regs = dst->regs;
	next->regs.regs[230] = live->regs.regs[230];
	next->pending.start = next->regs.r_o;
	err = mmix_user_rstack_prepare(staged, &base, &top);
	if (err)
		goto out;
	if (!mapped(next->regs.regs[254] - 1, next->regs.regs[254], VM_WRITE) ||
	    !mapped(next->regs.pc & ~3UL, (next->regs.pc & ~3UL) + 4, VM_EXEC)) {
		err = -EFAULT;
		goto out;
	}
	domain = mmix_rstack_domain_begin(current->mm, current->thread.rstack_chain,
					  live->pending.start, live->pending.count * sizeof(u64));
	if (IS_ERR(domain)) {
		err = PTR_ERR(domain);
		goto out;
	}
	err = mmix_user_rstack_materialize(entry->stack, mmix_user_write, NULL);
	mmix_rstack_domain_end(current->mm, domain);
	if (err)
		goto out;
	if (put_user(src->handle, output)) {
		err = -EFAULT;
		goto out;
	}
	/* No more user accesses before the new chain and mask are installed. */
	if (fresh) {
		src->next = current->thread.contexts;
		current->thread.contexts = src;
	}
	src->chain = current->thread.rstack_chain;
	src->owner = current->thread.rstack_owner;
	src->regs = live->regs;
	src->regs.regs[231] = 0;
	src->mask = current->blocked;
	src->bounds = current->thread.context_bounds;
	current->thread.context_bounds = dst->bounds;
	current->thread.rstack_chain = dst->chain;
	current->thread.rstack_owner = dst->owner;
	dst->owner = NULL;
	install_context(entry, next, dst, dst->mask.sig[0], gate->pc, gate->argument);
out:
	mmix_user_rstack_free(&staged);
	if (err && fresh)
		kfree(src);
	return err;
}

/*
 * The image is opaque to userspace except for its size and signal mask.
 * Authenticate kernel-issued logical identities and saved register geometry
 * with the active anchor's key. No inactive lookup table is required.
 */
struct context_image {
	struct mmix_context_image_header header;
	u64 tag, chain, live_only, has_live;
	struct mmix_context_bounds bounds;
	u64 pc, sp, fp, offset, locals, arithmetic, link, argument;
	u64 window[31];
	u8 prefix[];
};

static_assert(sizeof(struct context_image) <= MMIX_CONTEXT_CAPTURE_SPACE);

struct context_pages {
	struct page **pages;
	unsigned long count, offset;
};

static atomic_long_t context_page_count = ATOMIC_LONG_INIT(0);
static atomic_long_t context_buffer_count = ATOMIC_LONG_INIT(0);

#ifdef CONFIG_MMIX_USER_TEST
int mmix_context_stats_show(struct seq_file *seq, void *unused)
{
	struct mmix_saved_context *c;
	unsigned int records = 0;

	/* Records belong to the reader's thread; resource totals are system-wide. */
	for (c = current->thread.contexts; c; c = c->next)
		records++;
	seq_printf(seq, "thread_records %u\n", records);
	seq_printf(seq, "pinned_pages %ld\n", atomic_long_read(&context_page_count));
	seq_printf(seq, "staging_buffers %ld\n", atomic_long_read(&context_buffer_count));
	seq_printf(seq, "owners_live %ld\n", mmix_rstack_owners_live());
	seq_printf(seq, "user_states_live %ld\n", mmix_user_rstack_live());
	return 0;
}
#endif

static int pin_context_pages(struct context_pages *span, unsigned long addr, size_t size, bool write)
{
	unsigned long needed;
	long n;

	if (!size)
		return 0;
	if (!access_ok((void __user *)addr, size))
		return -EFAULT;
	span->offset = offset_in_page(addr);
	needed = DIV_ROUND_UP(span->offset + size, PAGE_SIZE);
	span->pages = kvmalloc_array(needed, sizeof(*span->pages), GFP_KERNEL_ACCOUNT);
	if (!span->pages)
		return -ENOMEM;
	n = pin_user_pages_fast(addr & PAGE_MASK, needed, write ? FOLL_WRITE : 0, span->pages);
	if (n > 0) {
		span->count = n;
		if (IS_ENABLED(CONFIG_MMIX_USER_TEST))
			atomic_long_add(n, &context_page_count);
	}
	return n == needed ? 0 : (n < 0 ? n : -EFAULT);
}

static void drop_context_pages(struct context_pages *span, bool dirty)
{
	if (span->count) {
		unpin_user_pages_dirty_lock(span->pages, span->count, dirty);
		if (IS_ENABLED(CONFIG_MMIX_USER_TEST))
			atomic_long_sub(span->count, &context_page_count);
	}
	kvfree(span->pages);
}

static void copy_context_pages(struct context_pages *span, void *buf, size_t size, bool write)
{
	size_t offset = span->offset;

	for (unsigned long i = 0; size; ++i) {
		size_t n = min_t(size_t, PAGE_SIZE - offset, size);

		if (write)
			memcpy_to_page(span->pages[i], offset, buf, n);
		else
			memcpy_from_page(buf, span->pages[i], offset, n);
		buf += n;
		size -= n;
		offset = 0;
	}
}

static bool image_mapping(unsigned long addr, size_t size, vm_flags_t access)
{
	struct vm_area_struct *vma;
	bool valid;

	if (!size || !access_ok((void __user *)addr, size))
		return false;
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, addr);
	valid = vma && !(vma->vm_flags & (VM_IO | VM_PFNMAP | VM_MIXEDMAP)) &&
		!vma_is_arch_owned(vma) && (vma->vm_flags & access) &&
		size <= vma->vm_end - addr;
	mmap_read_unlock(current->mm);
	return valid;
}

static bool intersects(unsigned long start, unsigned long end, unsigned long low, unsigned long high)
{
	return start < high && low < end;
}

/* Compare byte ranges in the same page cache, including unaligned extents. */
static bool file_range(struct vm_area_struct *vma, unsigned long lo, unsigned long hi,
		       unsigned long *start, unsigned long *end)
{
	lo = max(lo, vma->vm_start);
	hi = min(hi, vma->vm_end);
	if (check_shl_overflow(linear_page_index(vma, lo), PAGE_SHIFT, start))
		return false;
	*start |= offset_in_page(lo);
	return !check_add_overflow(*start, hi - lo, end);
}

static bool storage_alias(unsigned long a, unsigned long a_end, unsigned long b, unsigned long b_end)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *x, *y;
	bool alias = false;

	VMA_ITERATOR(first, mm, a);

	if (a == a_end || b == b_end)
		return false;
	if (intersects(a, a_end, b, b_end))
		return true;
	mmap_read_lock(mm);
	for_each_vma_range(first, x, a_end) {
		VMA_ITERATOR(second, mm, b);

		if (!x->vm_file)
			continue;
		for_each_vma_range(second, y, b_end) {
			unsigned long x1, x2, y1, y2;

			if (!y->vm_file || !((x->vm_flags | y->vm_flags) & VM_SHARED) ||
			    x->vm_file->f_mapping != y->vm_file->f_mapping)
				continue;
			if (!file_range(x, a, a_end, &x1, &x2) ||
			    !file_range(y, b, b_end, &y1, &y2) || intersects(x1, x2, y1, y2)) {
				alias = true;
				goto out;
			}
		}
	}
out:
	mmap_read_unlock(mm);
	return alias;
}

static u64 image_tag(const struct context_image *image, const siphash_key_t *key)
{
	return siphash(&image->chain, offsetof(struct context_image, prefix) -
		       offsetof(struct context_image, chain), key);
}

static int read_image(unsigned long address, size_t size, void *data)
{
	struct context_pages input = {};
	int err;

	if (!image_mapping(address, size, VM_READ))
		return -EFAULT;
	err = pin_context_pages(&input, address, size, false);
	if (!err)
		copy_context_pages(&input, data, size, false);
	drop_context_pages(&input, false);
	return err;
}

static bool valid_capture(const struct context_image *image, struct mmix_saved_context *anchor,
			  u64 chain, unsigned long max_offset)
{
	return image->live_only == 1 && image->header.bytes == sizeof(*image) &&
	       image->tag == image_tag(image, &anchor->image_key) &&
	       image->chain == chain && image->offset <= max_offset;
}

static int stage_image(struct mmix_context_transfer *q, struct context_image *in,
		       struct mmix_saved_context *anchor)
{
	const struct mmix_context_create *f = &q->fresh;
	struct context_image capture;
	int err;

	if (!q->length) {
		if (q->input || q->capture || f->version != MMIX_RSTACK_CONTEXT_VERSION || f->size != sizeof(*f) || !f->stack ||
		    f->stack >= TASK_SIZE || f->length > TASK_SIZE - f->stack ||
		    f->sp <= f->stack || f->sp > f->stack + f->length ||
		    (f->pc & 3) || (f->sp & 7))
			return -EINVAL;
		if (!mapped(f->stack, f->stack + f->length, VM_WRITE))
			return -EFAULT;
		in->bounds.low = f->stack;
		in->bounds.high = f->stack + f->length;
		in->pc = f->pc;
		in->sp = f->sp;
		in->argument = f->argument;
		in->header.mask = f->mask;
		return 0;
	}
	err = read_image(q->input, q->length, in);
	if (err)
		return err;
	if (in->header.bytes != q->length || in->live_only ||
	    in->tag != image_tag(in, &anchor->image_key) ||
	    in->offset != q->length - sizeof(*in))
		return -EINVAL;
	if (q->capture) {
		err = read_image(q->capture, sizeof(capture), &capture);
		if (err)
			return err;
		if (!valid_capture(&capture, anchor, in->chain, in->offset) ||
		    capture.bounds.low != in->bounds.low || capture.bounds.high != in->bounds.high)
			return -EINVAL;
		/* The stack image supplies older words. The live record supplies its window. */
		memcpy(in, &capture, sizeof(capture));
	}
	return 0;
}

static long finish_gateway(struct mmix_user_entry *entry)
{
	struct mmix_saved_context *anchor = active_record();
	struct mmix_user_state *live = mmix_user_rstack_state(entry->stack);

	if (!entry->context_gateway || !anchor)
		return -EINVAL;
	live->regs = anchor->regs;
	memset(&live->pending, 0, sizeof(live->pending));
	live->pending.start = live->regs.r_o;
	entry->context_gateway = false;
	set_current_blocked(&anchor->mask);
	finish_transfer(entry, live);
	return 0;
}

static void unpack_image(struct mmix_user_state *next, const struct context_image *in,
			 unsigned long base, unsigned long tp)
{
	memcpy(next->regs.regs, in->window, sizeof(in->window));
	next->regs.pc = in->pc;
	next->regs.r_o = base + in->offset;
	next->regs.r_g = 230;
	next->regs.r_l = in->locals;
	next->regs.r_a = in->arithmetic;
	next->regs.r_j = in->link;
	next->regs.regs[231] = in->argument;
	next->regs.regs[253] = in->fp;
	next->regs.regs[254] = in->sp;
	next->regs.regs[230] = tp;
	next->pending.start = next->regs.r_o;
}

static void pack_image(struct context_image *out, const struct mmix_user_state *live,
		       struct mmix_saved_context *anchor, unsigned long base, size_t total)
{
	out->header.bytes = total;
	out->header.mask = current->blocked.sig[0];
	out->chain = current->thread.rstack_chain;
	out->has_live = anchor->has_live;
	out->bounds = current->thread.context_bounds;
	out->pc = live->regs.pc;
	out->sp = live->regs.regs[254];
	out->fp = live->regs.regs[253];
	out->offset = live->regs.r_o - base;
	out->locals = live->regs.r_l;
	out->arithmetic = live->regs.r_a;
	out->link = live->regs.r_j;
	memcpy(out->window, live->regs.regs, sizeof(out->window));
	out->tag = image_tag(out, &anchor->image_key);
}

static int check_gateway(unsigned long pc)
{
	if (!pc)
		return 0;
	if (READ_ONCE(current->ptrace))
		return -EBUSY;
	return !(pc & 3) && mapped(pc, pc + 4, VM_EXEC) ? 0 : -EFAULT;
}

static void install_context(struct mmix_user_entry *entry, struct mmix_user_state *next,
			    struct mmix_saved_context *anchor, u64 mask, u64 gateway, u64 argument)
{
	struct mmix_user_state *live = mmix_user_rstack_state(entry->stack);

	*live = *next;
	anchor->mask.sig[0] = mask;
	if (gateway) {
		sigset_t gate;

		anchor->regs = live->regs;
		live->regs.pc = gateway;
		live->regs.regs[231] = argument;
		entry->context_gateway = true;
		sigfillset(&gate);
		set_current_blocked(&gate);
	} else {
		set_current_blocked(&anchor->mask);
	}
	finish_transfer(entry, live);
}

/* The assembly caller owns this live frame across all returns. */
static long live_capture(struct mmix_user_entry *entry, unsigned long address, bool restore,
			 unsigned long gateway)
{
	struct mmix_saved_context *anchor = active_record();
	struct mmix_user_state *live = mmix_user_rstack_state(entry->stack), *next;
	struct mmix_user_rstack_state *staged = NULL;
	struct mmix_rstack_domain *domain;
	struct context_pages pages = {};
	struct context_image image = {};
	struct mmix_context_gate gate = {};
	unsigned long base, shadow_base, shadow_top;
	int err;

	if ((restore && !anchor) || (address & 7))
		return -EINVAL;
	if (gateway) {
		if (!restore)
			return -EINVAL;
		if (copy_from_user(&gate, (void __user *)gateway, sizeof(gate)))
			return -EFAULT;
		err = check_gateway(gate.pc);
		if (err)
			return err;
	}
	err = mmix_rstack_prefix(current->mm, current->thread.rstack_chain, 0, live->regs.r_o, &base);
	if (err)
		return err;
	if (!image_mapping(address, sizeof(image), restore ? VM_READ : VM_WRITE))
		return -EFAULT;
	err = pin_context_pages(&pages, address, sizeof(image), !restore);
	if (err)
		goto done;
	if (!restore) {
		if (live->regs.r_l > ARRAY_SIZE(image.window)) {
			err = -EOPNOTSUPP;
			goto done;
		}
		if (!anchor) {
			/* The original stack needs one key for its thread/exec lifetime. */
			anchor = alloc_context();
			if (!anchor) {
				err = -ENOMEM;
				goto done;
			}
			anchor->next = current->thread.contexts;
			current->thread.contexts = anchor;
		}
		anchor->has_live = true;
		image.live_only = 1;
		pack_image(&image, live, anchor, base, sizeof(image));
		copy_context_pages(&pages, &image, sizeof(image), true);
		goto done;
	}
	copy_context_pages(&pages, &image, sizeof(image), false);
	err = -EINVAL;
	if (!valid_capture(&image, anchor, current->thread.rstack_chain,
			   live->regs.r_o - base))
		goto done;
	err = -EFAULT;
	if (!mapped(image.pc & ~3UL, (image.pc & ~3UL) + 4, VM_EXEC) ||
	    (image.bounds.high && (image.sp <= image.bounds.low || image.sp > image.bounds.high)) ||
	    !mapped(image.sp - 1, image.sp, VM_WRITE))
		goto done;
	err = -ENOMEM;
	staged = mmix_user_rstack_alloc();
	if (!staged)
		goto done;
	next = mmix_user_rstack_state(staged);
	unpack_image(next, &image, base, live->regs.regs[230]);
	err = mmix_user_rstack_prepare(staged, &shadow_base, &shadow_top);
	if (err)
		goto done;
	domain = mmix_rstack_domain_begin(current->mm, image.chain, live->pending.start,
					  live->pending.count * sizeof(u64));
	if (IS_ERR(domain)) {
		err = PTR_ERR(domain);
		goto done;
	}
	err = mmix_user_rstack_materialize(entry->stack, mmix_user_write, NULL);
	mmix_rstack_domain_end(current->mm, domain);
	if (!err)
		install_context(entry, next, anchor, image.header.mask, gate.pc, gate.argument);
done:
	drop_context_pages(&pages, !err && !restore);
	mmix_user_rstack_free(&staged);
	return err;
}

static long direct_transfer(struct mmix_user_entry *entry, unsigned long address, bool activate)
{
	struct mmix_user_state *live = mmix_user_rstack_state(entry->stack), *next;
	struct mmix_user_rstack_state *staged = NULL;
	struct mmix_saved_context *anchor;
	struct mmix_context_transfer q;
	struct context_pages publication = {}, backing = {};
	struct context_image *in, *out;
	struct mmix_context_bounds bounds = current->thread.context_bounds;
	unsigned long base, shadow_base, shadow_top, prefix, target, total, exec_bytes;
	void *buffer;
	bool discard;
	int err;

	anchor = active_record();
	if (!anchor || !anchor->execution_base)
		return -EBUSY;
	if (copy_from_user(&q, (void __user *)address, sizeof(q)))
		return -EFAULT;
	err = check_gateway(q.gateway);
	if (err)
		return err;
	base = anchor->execution_base;
	if (mmix_user_rstack_validate(live) || live->pending.start < base ||
	    live->regs.r_o - base > SZ_1M)
		return -EINVAL;
	discard = activate && !q.output;
	if (discard && anchor->has_live)
		return -EBUSY;
	if (!discard && live->regs.r_l > ARRAY_SIZE(out->window))
		return -EOPNOTSUPP;
	prefix = live->regs.r_o - base;
	if ((activate && !q.length) || (discard && q.capacity))
		return -EINVAL;
	total = discard ? 0 : sizeof(*out) + prefix;
	if (total > q.capacity)
		return -ENOMEM;
	if ((q.output | q.input | q.capture) & 7 || (q.length && q.length < sizeof(*in)) ||
	    q.length > sizeof(*in) + SZ_1M)
		return -EINVAL;
	if (total && !image_mapping(q.output, total, VM_WRITE))
		return -EFAULT;
	if (q.length && (!access_ok((void __user *)q.input, q.length) ||
	    storage_alias(q.output, q.output + total, q.input, q.input + q.length)))
		return -EINVAL;
	if (q.capture && (!access_ok((void __user *)q.capture, sizeof(*in)) ||
	    storage_alias(q.output, q.output + total, q.capture, q.capture + sizeof(*in)) ||
	    storage_alias(q.input, q.input + q.length, q.capture, q.capture + sizeof(*in))))
		return -EINVAL;
	target = q.length ? q.length - sizeof(*in) : 0;
	/* One bounded allocation for both snapshots. No caller writes until commit. */
	buffer = kvzalloc(total + sizeof(*in) + target, GFP_KERNEL_ACCOUNT);
	if (!buffer)
		return -ENOMEM;
	if (IS_ENABLED(CONFIG_MMIX_USER_TEST))
		atomic_long_inc(&context_buffer_count);
	out = buffer;
	in = buffer + total;
	err = stage_image(&q, in, anchor);
	if (err)
		goto done;
	err = -EINVAL;
	if (storage_alias(q.output, q.output + total, bounds.low, bounds.high) ||
	    storage_alias(q.output, q.output + total, in->bounds.low, in->bounds.high) ||
	    (q.length && (storage_alias(q.input, q.input + q.length, bounds.low, bounds.high) ||
		    storage_alias(q.input, q.input + q.length, in->bounds.low, in->bounds.high))) ||
	    storage_alias(bounds.low, bounds.high, in->bounds.low, in->bounds.high))
		goto done;
	err = -EFAULT;
	if (!mapped(in->pc & ~3UL, (in->pc & ~3UL) + 4, VM_EXEC) ||
	    in->sp <= in->bounds.low || in->sp > in->bounds.high ||
	    !mapped(in->sp - 1, in->sp, VM_WRITE))
		goto done;
	staged = mmix_user_rstack_alloc();
	err = -ENOMEM;
	if (!staged)
		goto done;
	next = mmix_user_rstack_state(staged);
	unpack_image(next, in, base, live->regs.regs[230]);
	err = mmix_user_rstack_prepare(staged, &shadow_base, &shadow_top);
	if (err)
		goto done;
	err = pin_context_pages(&publication, q.output, total, true);
	if (err)
		goto done;
	target = in->offset;
	exec_bytes = discard ? target : max(prefix, target);
	err = pin_context_pages(&backing, base, exec_bytes, true);
	if (err)
		goto done;
	if (!discard) {
		pack_image(out, live, anchor, base, total);
		copy_context_pages(&backing, out->prefix, live->pending.start - base, false);
		memcpy(out->prefix + (live->pending.start - base), live->pending.data,
		       live->pending.count * sizeof(u64));
	}
	if (!q.length) {
		err = mmix_rstack_reserve_peer_id(&in->chain);
		if (err)
			goto done;
	}
	err = mmix_rstack_rebind_peer(current->thread.rstack_owner, base, in->chain);
	if (err)
		goto done;
	copy_context_pages(&backing, in->prefix, target, true);
	copy_context_pages(&publication, out, total, true);
	anchor->chain = current->thread.rstack_chain = in->chain;
	anchor->has_live = in->has_live;
	current->thread.context_bounds = in->bounds;
	install_context(entry, next, anchor, in->header.mask, q.gateway, q.argument);
done:
	drop_context_pages(&backing, !err && target);
	drop_context_pages(&publication, !err);
	mmix_user_rstack_free(&staged);
	kvfree(buffer);
	if (IS_ENABLED(CONFIG_MMIX_USER_TEST))
		atomic_long_dec(&context_buffer_count);
	return err;
}

long mmix_rstack_context(struct mmix_user_entry *entry, unsigned long op,
			 unsigned long arg, unsigned long output, unsigned long gateway)
{
	struct mmix_saved_context **link, *c;
	struct mmix_context_gate gate = {};
	int err;

	if (op == MMIX_RSTACK_CTX_QUERY)
		return MMIX_RSTACK_CONTEXT_VERSION;

	if (op == MMIX_RSTACK_CTX_GATE_DONE)
		return finish_gateway(entry);
	if (!current->thread.rstack_owner || current->thread.signals ||
	    current->thread.vfork_child || entry->step_state)
		return -EBUSY;
	if (output & 7)
		return -EINVAL;
	if (op == MMIX_RSTACK_CTX_CAPTURE || op == MMIX_RSTACK_CTX_RESUME_LIVE)
		return live_capture(entry, arg, op == MMIX_RSTACK_CTX_RESUME_LIVE, output);
	if (op == MMIX_RSTACK_CTX_TRANSFER || op == MMIX_RSTACK_CTX_ACTIVATE)
		return direct_transfer(entry, arg, op == MMIX_RSTACK_CTX_ACTIVATE);
	if (op == MMIX_RSTACK_CTX_CREATE) {
		/* One reusable guarded execution domain per thread. */
		for (c = current->thread.contexts; c; c = c->next)
			if (c->execution_base)
				return -EBUSY;
		return create_context(arg, (u64 __user *)output);
	}
	if (op == MMIX_RSTACK_CTX_SWAP_GATED) {
		if (copy_from_user(&gate, (void __user *)gateway, sizeof(gate)))
			return -EFAULT;
		if (!gate.pc)
			return -EINVAL;
		err = check_gateway(gate.pc);
		if (err)
			return err;
		op = MMIX_RSTACK_CTX_SWAP;
	}
	if (op != MMIX_RSTACK_CTX_SWAP && op != MMIX_RSTACK_CTX_DESTROY)
		return -EINVAL;
	for (link = &current->thread.contexts; (c = *link); link = &c->next) {
		if (c->handle != arg)
			continue;
		if (!c->owner)
			return -EBUSY;
		if (op == MMIX_RSTACK_CTX_SWAP)
			return swap_context(entry, c, (u64 __user *)output, &gate);
		if (!c->execution_base)
			return -EBUSY;
		*link = c->next;
		mmix_rstack_owner_free(c->owner);
		kfree(c);
		return 0;
	}
	return -ESRCH;
}

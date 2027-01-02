// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include "user_entry.h"

struct mmix_user_rstack_state {
	struct mmix_user_state state;
	void *shadow;
	void *continuation;
	/* Syscall number/result updates and draining pending words preserve validity. */
	enum {
		MMIX_SNAPSHOT_UNKNOWN,
		MMIX_SNAPSHOT_CAPTURED,
		MMIX_SNAPSHOT_MATERIALIZED,
	} snapshot;
};

#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
static atomic_long_t live = ATOMIC_LONG_INIT(0);

long mmix_user_rstack_live(void)
{
	return atomic_long_read(&live);
}
#endif

#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
static atomic_t fail_step = ATOMIC_INIT(-1);

#ifdef CONFIG_MMIX_BOOT_TEST
static atomic_long_t write_limit = ATOMIC_LONG_INIT(-1);

void mmix_user_rstack_write_limit(long bytes)
{
	atomic_long_set(&write_limit, bytes);
}
#endif

void mmix_user_rstack_fail_after(int step)
{
	atomic_set(&fail_step, step);
}

static bool fail_allocation(void)
{
	return atomic_read(&fail_step) >= 0 && atomic_dec_return(&fail_step) < 0;
}
#else
static bool fail_allocation(void)
{
	return false;
}
#endif

void mmix_user_rstack_free(struct mmix_user_rstack_state **owner)
{
	struct mmix_user_rstack_state *stack = *owner;

	*owner = NULL;
	if (!stack)
		return;
	if (stack->shadow)
		free_pages((unsigned long)stack->shadow,
			   get_order(MMIX_USER_SHADOW_PAGES * PAGE_SIZE));
	if (stack->continuation)
		free_page((unsigned long)stack->continuation);
#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
	atomic_long_dec(&live);
#endif
	kfree(stack);
}

struct mmix_user_rstack_state *mmix_user_rstack_alloc(void)
{
	struct mmix_user_rstack_state *stack;

	if (fail_allocation())
		return NULL;
	stack = kzalloc_obj(*stack);
	if (!stack)
		return NULL;
#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
	atomic_long_inc(&live);
#endif
	if (fail_allocation())
		goto fail;
	stack->shadow = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
						 get_order(MMIX_USER_SHADOW_PAGES * PAGE_SIZE));
	if (!stack->shadow || fail_allocation())
		goto fail;
	stack->continuation = (void *)get_zeroed_page(GFP_KERNEL);
	if (!stack->continuation)
		goto fail;
	return stack;
fail:
	mmix_user_rstack_free(&stack);
	return NULL;
}

struct mmix_user_rstack_state *mmix_user_rstack_dup(const struct mmix_user_rstack_state *source)
{
	struct mmix_user_rstack_state *stack;

	if (mmix_user_rstack_validate(&source->state))
		return NULL;
	stack = mmix_user_rstack_alloc();
	if (stack)
		stack->state = source->state;
	return stack;
}

struct mmix_user_state *mmix_user_rstack_state(struct mmix_user_rstack_state *stack)
{
	stack->snapshot = MMIX_SNAPSHOT_UNKNOWN;
	return &stack->state;
}

const struct mmix_user_state *mmix_user_rstack_read(const struct mmix_user_rstack_state *stack)
{
	return &stack->state;
}

bool mmix_user_rstack_captured(const struct mmix_user_rstack_state *stack)
{
	return stack->snapshot == MMIX_SNAPSHOT_CAPTURED;
}

void mmix_user_rstack_clear_pending(struct mmix_user_rstack_state *stack)
{
	struct mmix_user_rstack *pending = &stack->state.pending;
	size_t count = ARRAY_SIZE(pending->data);

	/*
	 * Native writeback preserved both zero tails and the register bank.
	 * Draining the live prefix leaves a valid empty window at rO.
	 */
	if (stack->snapshot == MMIX_SNAPSHOT_MATERIALIZED) {
		count = pending->count;
		stack->snapshot = MMIX_SNAPSHOT_CAPTURED;
	}
	memset(pending->data, 0, count * sizeof(*pending->data));
	pending->count = 0;
	pending->start = stack->state.regs.r_o;
}

void mmix_user_rstack_set_syscall(struct mmix_user_rstack_state *stack, unsigned long nr)
{
	stack->state.regs.regs[237] = nr;
}

void mmix_user_rstack_set_result(struct mmix_user_rstack_state *stack, unsigned long result)
{
	/* r231 is global and cannot overlap either unused tail. */
	stack->state.regs.regs[231] = result;
}

void *mmix_user_rstack_shadow(struct mmix_user_rstack_state *stack)
{
	return stack->shadow;
}

void *mmix_user_rstack_continuation(struct mmix_user_rstack_state *stack)
{
	return stack->continuation;
}

int mmix_user_rstack_window(const struct mmix_user_capture *c, unsigned long *base,
			    unsigned long *size)
{
	unsigned long end;

	if (c->r_g != 230 || c->r_l > c->r_g || ((c->start | c->r_s | c->r_o) & 7) ||
	    c->start > c->r_s || c->r_s > c->r_o || c->r_o >= MMIX_TASK_SIZE ||
	    c->r_o - c->start > MMIX_RSTACK_MAX_WORDS * sizeof(unsigned long) ||
	    (c->start != c->r_s && (c->start & PAGE_MASK) != ((c->r_s - 1) & PAGE_MASK)))
		return -EINVAL;
	end = c->r_o + (c->r_l + MMIX_USER_SAVE_WORDS) * sizeof(unsigned long);
	if (end > MMIX_TASK_SIZE)
		return -EINVAL;
	*base = c->start & PAGE_MASK;
	*size = PAGE_ALIGN(end) - *base;
	return 0;
}

/* SAVE order differs from the logical view: rR precedes rP in the image. */
static void decode_specials(struct user_regs_struct *r, const unsigned long *p)
{
	r->r_b = p[0];
	r->r_d = p[1];
	r->r_e = p[2];
	r->r_h = p[3];
	r->r_j = p[4];
	r->r_m = p[5];
	r->r_r = p[6];
	r->r_p = p[7];
	r->r_w = p[8];
	r->r_x = p[9];
	r->r_y = p[10];
	r->r_z = p[11];
}

static bool valid_user_sp(unsigned long sp)
{
	return sp <= MMIX_TASK_SIZE && !(sp & 7);
}

int mmix_user_rstack_capture(struct mmix_user_rstack_state *stack,
			     const struct mmix_user_capture *c, unsigned long pc,
			     const unsigned long *interrupted_globals)
{
	struct mmix_user_state *s = &stack->state;
	unsigned long base, size, ga, prefix_bytes;
	unsigned long *locals, *globals, *specials;
	unsigned long locals_end = c->r_g, pending_end = MMIX_RSTACK_MAX_WORDS;

	/* Only a shrinking live prefix can expose data in a known zero tail. */
	if (stack->snapshot != MMIX_SNAPSHOT_UNKNOWN && interrupted_globals) {
		locals_end = s->regs.r_l;
		pending_end = s->pending.count;
	}
	stack->snapshot = MMIX_SNAPSHOT_UNKNOWN;
	/* MMIX retains the logical PC's low bits; only instruction fetch aligns. */
	if (mmix_user_rstack_window(c, &base, &size) || pc >= MMIX_TASK_SIZE)
		return -EINVAL;
	locals = stack->shadow + c->r_o - base;
	globals = locals + c->r_l + 1;
	specials = globals + 26;
	ga = specials[12];
	if (locals[c->r_l] != c->r_l || (ga >> 56) != c->r_g || (ga & ~(0xffUL << 56 | 0x3ffffUL)))
		return -EINVAL;
	/* Metadata is valid. Only unused register and pending slots need clearing. */
	if (locals_end > c->r_l)
		memset(s->regs.regs + c->r_l, 0, (locals_end - c->r_l) * sizeof(*locals));
	s->regs.pc = pc;
	s->regs.r_g = c->r_g;
	s->regs.r_l = c->r_l;
	s->regs.r_o = c->r_o;
	s->regs.r_a = ga & 0x3ffff;
	memcpy(s->regs.regs, locals, c->r_l * sizeof(unsigned long));
	/* SAVE uses scratch globals during trap entry. */
	memcpy(s->regs.regs + 230, interrupted_globals ?: globals, 26 * sizeof(*globals));
	decode_specials(&s->regs, specials);
	s->pending.start = c->start;
	s->pending.count = (c->r_o - c->start) / sizeof(unsigned long);
	/* The continuation prefix fits in one page. SAVE supplies the rest. */
	prefix_bytes = c->r_s - c->start;
	if (prefix_bytes)
		memcpy(s->pending.data, stack->continuation + offset_in_page(c->start),
		       prefix_bytes);
	if (c->r_s != c->r_o)
		memcpy((void *)s->pending.data + prefix_bytes, stack->shadow + (c->r_s - base),
		       c->r_o - c->r_s);
	if (pending_end > s->pending.count)
		memset(s->pending.data + s->pending.count, 0,
		       (pending_end - s->pending.count) * sizeof(*s->pending.data));
	/* Capture established the geometry and both zero tails; entry supplies SP. */
	if (interrupted_globals && !valid_user_sp(s->regs.regs[254]))
		return -EINVAL;
	if (interrupted_globals)
		stack->snapshot = MMIX_SNAPSHOT_CAPTURED;
	return 0;
}

/* Validate aligned register tails eight octas per loop on the common zero path. */
static bool has_nonzero_word(const __u64 *words, size_t count)
{
	while (count >= 8) {
		if (words[0] | words[1] | words[2] | words[3] |
		    words[4] | words[5] | words[6] | words[7])
			return true;
		words += 8;
		count -= 8;
	}
	while (count--)
		if (*words++)
			return true;
	return false;
}

static int validate_snapshot(const struct mmix_user_state *s, bool captured_tails)
{
	const struct user_regs_struct *r = &s->regs;
	const struct mmix_user_rstack *p = &s->pending;
	struct mmix_user_capture c = { r->r_g, r->r_l, r->r_o, r->r_o, p->start };
	unsigned long base, size;

	/* Logical pending values can span pages; they are no longer a raw rC prefix. */
	c.r_s = p->start;
	if (p->count > MMIX_RSTACK_MAX_WORDS || mmix_user_rstack_window(&c, &base, &size) ||
	    r->r_o - p->start != p->count * sizeof(unsigned long) ||
	    !valid_user_sp(r->regs[254]) ||
	    (r->r_a & ~0x3ffffUL))
		return -EINVAL;
	if (captured_tails)
		return 0;
	if (has_nonzero_word(r->regs + r->r_l, 230 - r->r_l) ||
	    has_nonzero_word(p->data + p->count, MMIX_RSTACK_MAX_WORDS - p->count))
		return -EINVAL;
	return 0;
}

int mmix_user_rstack_validate(const struct mmix_user_state *s)
{
	if (s->regs.pc >= MMIX_TASK_SIZE)
		return -EINVAL;
	return validate_snapshot(s, false);
}

/* A protection-fault location is observable, but is not a valid resume PC. */
const struct mmix_user_state *mmix_user_rstack_snapshot(struct task_struct *task)
{
	const struct mmix_user_rstack_state *stack = task->thread.user_state;

	/* Core and ptrace callers hold the task stopped for the entire read. */
	if (!stack || validate_snapshot(&stack->state, false))
		return ERR_PTR(-EIO);
	return &stack->state;
}

/* Only capture establishes both zero tails. A mutable borrow revokes them. */
int mmix_user_rstack_validate_owned(const struct mmix_user_rstack_state *stack)
{
	if (stack->state.regs.pc >= MMIX_TASK_SIZE)
		return -EINVAL;
	return validate_snapshot(&stack->state, mmix_user_rstack_captured(stack));
}

int mmix_user_rstack_materialize(struct mmix_user_rstack_state *stack,
				 int (*write)(void *, unsigned long, const void *, size_t),
				 void *arg)
{
	struct mmix_user_state *s = &stack->state;
	bool captured = mmix_user_rstack_captured(stack);
	int error = mmix_user_rstack_validate_owned(stack);

	/* Consume validation before any callback, including partial writes. */
	stack->snapshot = MMIX_SNAPSHOT_UNKNOWN;
	if (error || (!write && s->pending.count))
		return -EINVAL;
#ifdef CONFIG_MMIX_BOOT_TEST
	if (s->pending.count) {
		long limit = atomic_long_xchg(&write_limit, -1);
		size_t size = s->pending.count * sizeof(unsigned long);

		if (limit >= 0 && limit < size) {
			if (limit)
				write(arg, s->pending.start, s->pending.data, limit);
			return -EFAULT;
		}
	}
#endif
	if (s->pending.count)
		error = write(arg, s->pending.start, s->pending.data,
			      s->pending.count * sizeof(unsigned long));
	/* The native copy preserves zero tails for capture, not validation. */
	if (!error && captured && write == mmix_user_write)
		stack->snapshot = MMIX_SNAPSHOT_MATERIALIZED;
	return error;
}

/*
 * Only the first native syscall return can offer the original SAVE.
 * Materialization from an intact capture proves that locals and specials
 * survived unchanged. Check its window as well, since draining pending
 * words can move the base. Never use the scratch globals saved by entry.
 */
bool mmix_user_rstack_reuse_shadow(struct mmix_user_rstack_state *stack,
				   unsigned long base, unsigned long top)
{
	const struct user_regs_struct *r = &stack->state.regs;
	unsigned long *locals;

	if (stack->snapshot != MMIX_SNAPSHOT_MATERIALIZED ||
	    base != (stack->state.pending.start & PAGE_MASK) ||
	    top != r->r_o + (r->r_l + MMIX_USER_SAVE_WORDS - 1) * sizeof(*locals))
		return false;

	locals = stack->shadow + (r->r_o - base);
	memcpy(locals + r->r_l + 1, r->regs + 230, 26 * sizeof(*locals));
	return true;
}

void mmix_user_rstack_build_validated_shadow(struct mmix_user_rstack_state *stack,
					     unsigned long *base, unsigned long *top)
{
	struct mmix_user_state *s = &stack->state;
	struct user_regs_struct *r = &s->regs;
	unsigned long *p;
	unsigned long start = s->pending.start & PAGE_MASK;

	/* UNSAVE reads exactly the image written below, ending at *top. */
	p = stack->shadow + r->r_o - start;
	memcpy(p, r->regs, r->r_l * sizeof(unsigned long));
	p += r->r_l;
	*p++ = r->r_l;
	memcpy(p, r->regs + 230, 26 * sizeof(unsigned long));
	p += 26;
	*p++ = r->r_b;
	*p++ = r->r_d;
	*p++ = r->r_e;
	*p++ = r->r_h;
	*p++ = r->r_j;
	*p++ = r->r_m;
	*p++ = r->r_r;
	*p++ = r->r_p;
	*p++ = r->r_w;
	*p++ = r->r_x;
	*p++ = r->r_y;
	*p++ = r->r_z;
	*p = r->r_g << 56 | r->r_a;
	*base = start;
	*top = r->r_o + (r->r_l + MMIX_USER_SAVE_WORDS - 1) * sizeof(unsigned long);
}

int mmix_user_rstack_prepare(struct mmix_user_rstack_state *stack,
			     unsigned long *base, unsigned long *top)
{
	if (mmix_user_rstack_validate(&stack->state))
		return -EINVAL;
	mmix_user_rstack_build_validated_shadow(stack, base, top);
	return 0;
}

int mmix_user_rstack_restore(struct mmix_user_rstack_state *stack,
			     int (*write)(void *, unsigned long, const void *, size_t),
			     void *arg, unsigned long *base, unsigned long *top)
{
	int error = mmix_user_rstack_materialize(stack, write, arg);

	return error ? error : mmix_user_rstack_prepare(stack, base, top);
}

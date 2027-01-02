// SPDX-License-Identifier: GPL-2.0-only
#include <linux/err.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/rbtree.h>
#include <linux/rtmutex.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <asm/rstack.h>

#define RSTACK_BACKING_SIZE SZ_1M
#define RSTACK_DOMAIN_SIZE (RSTACK_BACKING_SIZE + 3 * PAGE_SIZE)
#define RSTACK_MAX_DOMAINS 2048
#define RSTACK_MAX_OWNER_DOMAINS 256
#define RSTACK_MAX_DEPTH 32

struct mmix_rstack_domain {
	struct list_head list;
	struct rb_node node;
	refcount_t refs;
	u64 id, parent;
	unsigned long start;
	unsigned int depth;
	unsigned int claims;
	unsigned int children;
	bool managed;
	bool backing_valid;
};

struct mmix_rstack_owner {
	/* No mm reference: a task or unpublished-child caller holds mm_users. */
	struct mm_struct *mm;
	unsigned int count;
	u64 ids[RSTACK_MAX_OWNER_DOMAINS];
};

struct mmix_rstack_registry {
	/*
	 * Returns to user mode share this lock: FIFO waiters need priority inheritance.
	 * Always acquired before mmap_lock; never acquired by the fault path.
	 */
	struct rt_mutex lock;
	struct list_head domains;
	struct rb_root index;
	u64 next_id;
	unsigned int count;
	unsigned int sessions;
};

#ifdef CONFIG_MMIX_USER_TEST
static atomic_long_t live_domains = ATOMIC_LONG_INIT(0);
static atomic_long_t live_owners = ATOMIC_LONG_INIT(0);

long mmix_rstack_owners_live(void)
{
	return atomic_long_read(&live_owners);
}

long mmix_rstack_domains_live(void)
{
	return atomic_long_read(&live_domains);
}
#endif

static void account_owner(int delta)
{
#ifdef CONFIG_MMIX_USER_TEST
	atomic_long_add(delta, &live_owners);
#endif
}

static void account_domain(int delta)
{
#ifdef CONFIG_MMIX_USER_TEST
	atomic_long_add(delta, &live_domains);
#endif
}

#if defined(CONFIG_MMIX_BOOT_TEST) || defined(CONFIG_MMIX_USER_TEST)
static atomic_t allocation_failure = ATOMIC_INIT(-1);

void mmix_rstack_domain_fail_after(int step)
{
	atomic_set(&allocation_failure, step);
}

static bool fail_allocation(void)
{
	return atomic_read(&allocation_failure) >= 0 &&
		atomic_dec_return(&allocation_failure) < 0;
}
#else
static bool fail_allocation(void)
{
	return false;
}
#endif

#ifdef CONFIG_MMIX_BOOT_TEST
static atomic_t release_failure = ATOMIC_INIT(0);

void mmix_rstack_domain_fail_release(void)
{
	atomic_set(&release_failure, 1);
}
#endif

static struct mmix_rstack_domain *find_domain(struct mm_struct *mm, u64 id)
{
	struct rb_node *node = mm->context.rstacks->index.rb_node;
	struct mmix_rstack_domain *domain;

	/* Caller holds the registry mutex or the mm write lock (fork). */
	while (node) {
		domain = rb_entry(node, struct mmix_rstack_domain, node);
		if (id < domain->id)
			node = node->rb_left;
		else if (id > domain->id)
			node = node->rb_right;
		else
			return domain;
	}
	return NULL;
}

/* IDs are unique; publication and peer rebind hold mmap_lock for fork readers. */
static void index_domain(struct mmix_rstack_registry *registry,
			 struct mmix_rstack_domain *domain)
{
	struct rb_node **link = &registry->index.rb_node, *parent = NULL;
	struct mmix_rstack_domain *entry;

	while (*link) {
		parent = *link;
		entry = rb_entry(parent, struct mmix_rstack_domain, node);
		link = domain->id < entry->id ? &parent->rb_left : &parent->rb_right;
	}
	rb_link_node(&domain->node, parent, link);
	rb_insert_color(&domain->node, &registry->index);
}

static bool owner_has(struct mmix_rstack_owner *owner, u64 id)
{
	unsigned int i;

	for (i = 0; i < owner->count; i++)
		if (owner->ids[i] == id)
			return true;
	return false;
}

int mmix_rstack_mm_init(struct mm_struct *mm)
{
	struct mmix_rstack_registry *registry;

	/* mm_init copied the parent's context; never retain its ownership pointer. */
	mm->context.rstacks = NULL;
	registry = kzalloc_obj(*registry);
	if (!registry)
		return -ENOMEM;
	rt_mutex_init(&registry->lock);
	INIT_LIST_HEAD(&registry->domains);
	registry->index = RB_ROOT;
	registry->next_id = 1;
	mm->context.rstacks = registry;
	return 0;
}

int mmix_rstack_session_get(struct mm_struct *mm)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	int error = 0;

	rt_mutex_lock(&registry->lock);
	if (registry->sessions == 32)
		error = -EAGAIN;
	else
		registry->sessions++;
	rt_mutex_unlock(&registry->lock);
	return error;
}

void mmix_rstack_session_put(struct mm_struct *mm)
{
	rt_mutex_lock(&mm->context.rstacks->lock);
	mm->context.rstacks->sessions--;
	rt_mutex_unlock(&mm->context.rstacks->lock);
}

/* Validate topology and bounds before any faultable prefix copy. */
int mmix_rstack_prefix(struct mm_struct *mm, u64 id, u64 parent,
		       unsigned long top, unsigned long *base)
{
	struct mmix_rstack_domain *domain;
	struct mmix_rstack_owner *owner = current->thread.rstack_owner;
	int error = -EINVAL;

	rt_mutex_lock(&mm->context.rstacks->lock);
	domain = find_domain(mm, id);
	if (domain && domain->parent == parent && owner && owner->mm == mm &&
	    owner_has(owner, id)) {
		*base = domain->start + PAGE_SIZE;
		if (top >= *base && top - *base <= RSTACK_BACKING_SIZE)
			error = 0;
	}
	rt_mutex_unlock(&mm->context.rstacks->lock);
	return error;
}

void mmix_rstack_mm_destroy(struct mm_struct *mm)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_domain *domain, *next;

	if (!registry)
		return;
	WARN_ON_ONCE(registry->sessions);
	list_for_each_entry_safe(domain, next, &registry->domains, list) {
		WARN_ON_ONCE(refcount_read(&domain->refs) != 1 || domain->claims);
		list_del(&domain->list);
		account_domain(-1);
		kfree(domain);
	}
	kfree(registry);
	mm->context.rstacks = NULL;
}

static bool backing_mapped(struct mm_struct *mm, unsigned long base,
			   unsigned long start, size_t len)
{
	unsigned long end = start + len;
	struct vm_area_struct *vma;

	mmap_assert_locked(mm);
	/* An empty window at the top still belongs to the preceding byte. */
	vma = find_vma(mm, !len && start == base + RSTACK_BACKING_SIZE ? start - 1 : start);
	for (;;) {
		if (!vma || vma->vm_start > start || !vma_is_arch_owned(vma) ||
		    !(vma->vm_flags & VM_WRITE))
			return false;
		if (vma->vm_end >= end)
			return true;
		start = vma->vm_end;
		vma = find_vma(mm, start);
	}
}

static void mark_domain(struct mm_struct *mm, struct mmix_rstack_domain *domain,
			bool owned)
{
	VMA_ITERATOR(vmi, mm, domain->start);
	unsigned long base = domain->start + PAGE_SIZE;
	unsigned long end = domain->start + RSTACK_DOMAIN_SIZE;
	struct vm_area_struct *vma;

	mmap_assert_write_locked(mm);
	domain->backing_valid = false;
	for_each_vma_range(vmi, vma, end) {
		if (owned) {
			/* READ_IMPLIES_EXEC must not make register backing executable. */
			vm_flags_clear(vma, VM_EXEC | VM_MAYEXEC);
			vm_flags_set(vma, VM_ARCH_1);
			vma_set_page_prot(vma);
		} else {
			vm_flags_clear(vma, VM_ARCH_1);
		}
	}
	if (owned)
		domain->backing_valid = backing_mapped(mm, base, base, RSTACK_BACKING_SIZE);
}

static int create_domain(struct mm_struct *mm, struct mmix_rstack_owner *owner,
			 u64 parent, u64 *id, unsigned long *base)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_domain *domain, *ancestor = NULL;
	unsigned long address, backing, populate;
	vma_flags_t flags = legacy_to_vma_flags(VM_DONTEXPAND);
	int error = -ENOMEM;

	if (mm != current->mm || (owner && owner->mm != mm))
		return -EINVAL;
	if (fail_allocation())
		return -ENOMEM;
	domain = kzalloc_obj(*domain);
	if (!domain)
		return -ENOMEM;
	rt_mutex_lock(&registry->lock);
	if (registry->count == RSTACK_MAX_DOMAINS || !registry->next_id)
		goto out;
	if (owner && (owner->count == RSTACK_MAX_OWNER_DOMAINS ||
		      (parent && !owner_has(owner, parent)))) {
		error = -EPERM;
		goto out;
	}
	if (parent) {
		ancestor = find_domain(mm, parent);
		error = -ESRCH;
		if (!ancestor)
			goto out;
		error = -EOVERFLOW;
		if (ancestor->depth == RSTACK_MAX_DEPTH)
			goto out;
		domain->depth = ancestor->depth + 1;
	}
	/* Reserve the slot and identity before allocation; IDs are never reused. */
	mmap_write_lock(mm);
	domain->id = registry->next_id++;
	domain->parent = parent;
	registry->count++;
	if (fail_allocation()) {
		error = -ENOMEM;
		goto rollback_slot;
	}
	address = do_mmap(NULL, 0, RSTACK_DOMAIN_SIZE, PROT_NONE,
			  MAP_PRIVATE | MAP_ANONYMOUS, flags, 0, &populate, NULL);
	if (IS_ERR_VALUE(address)) {
		error = address;
		goto rollback_slot;
	}
	domain->start = address;
	if (fail_allocation()) {
		error = -ENOMEM;
		do_munmap(mm, address, RSTACK_DOMAIN_SIZE, NULL);
		goto rollback_slot;
	}
	backing = do_mmap(NULL, address + PAGE_SIZE, RSTACK_BACKING_SIZE,
			  PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
			  flags, 0, &populate, NULL);
	if (IS_ERR_VALUE(backing)) {
		error = backing;
		do_munmap(mm, address, RSTACK_DOMAIN_SIZE, NULL);
		goto rollback_slot;
	}
	mark_domain(mm, domain, true);
	if (!domain->backing_valid) {
		mark_domain(mm, domain, false);
		do_munmap(mm, address, RSTACK_DOMAIN_SIZE, NULL);
		error = -EFAULT;
		goto rollback_slot;
	}
	refcount_set(&domain->refs, 1);
	if (owner) {
		owner->ids[owner->count++] = domain->id;
		domain->claims = 1;
		domain->managed = true;
	}
	if (ancestor)
		ancestor->children++;
	index_domain(registry, domain);
	list_add_tail(&domain->list, &registry->domains);
	account_domain(1);
	*id = domain->id;
	*base = backing;
	mmap_write_unlock(mm);
	rt_mutex_unlock(&registry->lock);
	return 0;
rollback_slot:
	mmap_write_unlock(mm);
	registry->count--;
out:
	rt_mutex_unlock(&registry->lock);
	kfree(domain);
	return error;
}

int mmix_rstack_domain_create(struct mm_struct *mm, u64 parent, u64 *id,
			      unsigned long *base)
{
	return create_domain(mm, current->thread.rstack_owner, parent, id, base);
}

/* Prepare an independent root without borrowing or changing the caller's owner. */
struct mmix_rstack_owner *mmix_rstack_owner_create(struct mm_struct *mm, u64 *id,
						   unsigned long *base)
{
	struct mmix_rstack_owner *owner;
	int error;

	if (mm != current->mm)
		return ERR_PTR(-EINVAL);
	if (fail_allocation())
		return ERR_PTR(-ENOMEM);
	owner = kzalloc_obj(*owner);
	if (!owner)
		return ERR_PTR(-ENOMEM);
	owner->mm = mm;
	/* Publish the root and its sole claim in the same registry transaction. */
	error = create_domain(mm, owner, 0, id, base);
	if (error) {
		kfree(owner);
		return ERR_PTR(error);
	}
	account_owner(1);
	return owner;
}

int mmix_rstack_reserve_peer_id(u64 *id)
{
	struct mm_struct *mm = current->mm;
	struct mmix_rstack_registry *registry = mm->context.rstacks;

	rt_mutex_lock(&registry->lock);
	mmap_write_lock(mm);
	*id = registry->next_id;
	if (*id)
		registry->next_id++;
	mmap_write_unlock(mm);
	rt_mutex_unlock(&registry->lock);
	return *id ? 0 : -EOVERFLOW;
}

/* Switch the logical identity of an exclusively owned, suspended peer root. */
int mmix_rstack_rebind_peer(struct mmix_rstack_owner *owner, unsigned long base, u64 id)
{
	struct mm_struct *mm = current->mm;
	struct mmix_rstack_domain *domain;
	int err = -EBUSY;

	if (!owner || owner->mm != mm || !id)
		return -EINVAL;
	rt_mutex_lock(&mm->context.rstacks->lock);
	mmap_write_lock(mm);
	if (owner->count != 1 || find_domain(mm, id))
		goto out;
	domain = find_domain(mm, owner->ids[0]);
	if (!domain || domain->parent || domain->claims != 1 ||
	    refcount_read(&domain->refs) != 1 || domain->children ||
	    domain->start + PAGE_SIZE != base)
		goto out;
	if (!domain->backing_valid || !backing_mapped(mm, base, base, RSTACK_BACKING_SIZE)) {
		domain->backing_valid = false;
		err = -EFAULT;
		goto out;
	}
	rb_erase(&domain->node, &mm->context.rstacks->index);
	domain->id = owner->ids[0] = id;
	index_domain(mm->context.rstacks, domain);
	err = 0;
out:
	mmap_write_unlock(mm);
	rt_mutex_unlock(&mm->context.rstacks->lock);
	return err;
}

/* Both registry and mmap write locks are held. Keep protection on failure. */
static int unmap_domain(struct mm_struct *mm, struct mmix_rstack_domain *domain)
{
	int error;

	/* Generic munmap accounting still uses current->mm in this baseline. */
	if (mm != current->mm)
		return -EINVAL;

	mark_domain(mm, domain, false);
#ifdef CONFIG_MMIX_BOOT_TEST
	if (atomic_xchg(&release_failure, 0))
		error = -ENOMEM;
	else
#endif
		error = do_munmap(mm, domain->start, RSTACK_DOMAIN_SIZE, NULL);
	if (error) {
		mark_domain(mm, domain, true);
		return error;
	}
	if (domain->parent)
		find_domain(mm, domain->parent)->children--;
	rb_erase(&domain->node, &mm->context.rstacks->index);
	list_del(&domain->list);
	account_domain(-1);
	mm->context.rstacks->count--;
	kfree(domain);
	return 0;
}

/* Reclaim descendants first, including ancestors whose last owner has exited. */
static int collect_domains(struct mm_struct *mm)
{
	struct mmix_rstack_domain *domain, *next;
	bool collected;
	int error;

	/* Unpublished foreign-mm rollback is completed by its ordinary mmput. */
	if (mm != current->mm)
		return 0;

	/* Each pass removes leaves; at most the bounded chain depth is revisited. */
	do {
		collected = false;
		list_for_each_entry_safe(domain, next, &mm->context.rstacks->domains, list) {
			if (!domain->managed || domain->claims ||
			    refcount_read(&domain->refs) != 1 || domain->children)
				continue;
			error = unmap_domain(mm, domain);
			if (error)
				return error;
			collected = true;
		}
	} while (collected);
	return 0;
}

struct mmix_rstack_owner *mmix_rstack_owner_alloc(struct mm_struct *mm, u64 chain)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_owner *owner;
	struct mmix_rstack_domain *domain;
	unsigned int i;
	int error = -ENOMEM;

	if (!chain)
		return ERR_PTR(-EINVAL);
	if (fail_allocation())
		return ERR_PTR(-ENOMEM);
	owner = kzalloc_obj(*owner);
	if (!owner)
		return ERR_PTR(-ENOMEM);
	owner->mm = mm;
	rt_mutex_lock(&registry->lock);
	/* Prepare every acquisition before changing any existing ownership. */
	while (chain) {
		domain = find_domain(mm, chain);
		if (!domain || owner->count > RSTACK_MAX_DEPTH) {
			error = -EINVAL;
			goto fail;
		}
		if (fail_allocation())
			goto fail;
		if (domain->claims == UINT_MAX) {
			error = -EOVERFLOW;
			goto fail;
		}
		owner->ids[owner->count++] = chain;
		chain = domain->parent;
	}
	mmap_write_lock(mm);
	for (i = 0; i < owner->count; i++) {
		domain = find_domain(mm, owner->ids[i]);
		domain->claims++;
		domain->managed = true;
	}
	mmap_write_unlock(mm);
	rt_mutex_unlock(&registry->lock);
	account_owner(1);
	return owner;
fail:
	rt_mutex_unlock(&registry->lock);
	kfree(owner);
	return ERR_PTR(error);
}

/* Reuse the private copied root, retiring inherited continuation authority. */
struct mmix_rstack_owner *mmix_rstack_owner_fork_root(struct mm_struct *mm,
						     u64 *id, unsigned long *base)
{
	struct mmix_rstack_domain *root, *domain, *next;
	struct mmix_rstack_owner *owner;

	if (mm == current->mm)
		return ERR_PTR(-EINVAL);
	/* The child mm is still unpublished and its copied domains have no owners. */
	rt_mutex_lock(&mm->context.rstacks->lock);
	root = find_domain(mm, current->thread.rstack_chain);
	while (root && root->parent)
		root = find_domain(mm, root->parent);
	rt_mutex_unlock(&mm->context.rstacks->lock);
	if (!root)
		return ERR_PTR(-EINVAL);
	owner = mmix_rstack_owner_alloc(mm, root->id);
	if (IS_ERR(owner))
		return owner;
	rt_mutex_lock(&mm->context.rstacks->lock);
	mmap_write_lock(mm);
	list_for_each_entry_safe(domain, next, &mm->context.rstacks->domains, list) {
		if (domain == root)
			continue;
		mark_domain(mm, domain, false);
		rb_erase(&domain->node, &mm->context.rstacks->index);
		list_del(&domain->list);
		mm->context.rstacks->count--;
		account_domain(-1);
		kfree(domain);
	}
	root->children = 0;
	*id = root->id;
	*base = root->start + PAGE_SIZE;
	mmap_write_unlock(mm);
	rt_mutex_unlock(&mm->context.rstacks->lock);
	return owner;
}

int mmix_rstack_owner_free(struct mmix_rstack_owner *owner)
{
	struct mm_struct *mm;
	struct mmix_rstack_domain *domain;
	unsigned int i;
	int error;

	if (!owner)
		return 0;
	mm = owner->mm;
	rt_mutex_lock(&mm->context.rstacks->lock);
	mmap_write_lock(mm);
	for (i = 0; i < owner->count; i++) {
		domain = find_domain(mm, owner->ids[i]);
		if (WARN_ON_ONCE(!domain || !domain->claims))
			continue;
		domain->claims--;
	}
	error = collect_domains(mm);
	mmap_write_unlock(mm);
	rt_mutex_unlock(&mm->context.rstacks->lock);
	account_owner(-1);
	kfree(owner);
	return error;
}

void mmix_rstack_detach(struct task_struct *task, struct mm_struct *mm)
{
	struct mmix_rstack_owner *owner = task->thread.rstack_owner;

	if (!owner || owner->mm != mm)
		return;
	mmix_contexts_free(task);
	task->thread.rstack_owner = NULL;
	/* Failed unmaps retain protected, zero-claim metadata for later collection. */
	mmix_rstack_owner_free(owner);
}

int mmix_rstack_domain_release(struct mm_struct *mm, u64 id)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_owner *owner = current->thread.rstack_owner;
	struct mmix_rstack_domain *domain;
	unsigned int i;
	int error = -ESRCH;

	rt_mutex_lock(&registry->lock);
	domain = find_domain(mm, id);
	if (!domain)
		goto out;
	if (domain->managed) {
		error = -EPERM;
		if (!owner || owner->mm != mm || !owner_has(owner, id))
			goto out;
		mmap_write_lock(mm);
		for (i = 0; owner->ids[i] != id; i++)
			;
		owner->ids[i] = owner->ids[--owner->count];
		domain->claims--;
		error = collect_domains(mm);
		mmap_write_unlock(mm);
	} else {
		error = -EBUSY;
		if (refcount_read(&domain->refs) != 1 || domain->children)
			goto out;
		mmap_write_lock(mm);
		error = unmap_domain(mm, domain);
		mmap_write_unlock(mm);
	}
out:
	rt_mutex_unlock(&registry->lock);
	return error;
}

struct mmix_rstack_domain *mmix_rstack_domain_begin(struct mm_struct *mm, u64 id,
						    unsigned long start, size_t len)
{
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_domain *domain;
	unsigned long base, end;

	if (mm != current->mm)
		return ERR_PTR(-EFAULT);
	rt_mutex_lock(&registry->lock);
	if (current->thread.rstack_owner &&
	    (current->thread.rstack_owner->mm != mm ||
	     !owner_has(current->thread.rstack_owner, id)))
		goto invalid;
	domain = find_domain(mm, current->thread.rstack_chain);
	while (domain && domain->id != id)
		domain = find_domain(mm, domain->parent);
	if (!domain || !domain->backing_valid)
		goto invalid;
	base = domain->start + PAGE_SIZE;
	end = base + RSTACK_BACKING_SIZE;
	if (start < base || start > end || len > end - start)
		goto invalid;
	/*
	 * VM_ARCH_1 excludes replacement and protection changes. Splits
	 * preserve coverage. Only retirement under the registry lock can
	 * remove ownership, including across the faultable backing copy.
	 */
	if (IS_ENABLED(CONFIG_MMIX_BOOT_TEST) || IS_ENABLED(CONFIG_DEBUG_VM)) {
		bool valid;

		mmap_read_lock(mm);
		valid = backing_mapped(mm, base, start, len);
		mmap_read_unlock(mm);
		if (WARN_ON_ONCE(!valid))
			goto invalid;
	}
	refcount_inc(&domain->refs);
	return domain;
invalid:
	rt_mutex_unlock(&registry->lock);
	return ERR_PTR(-EFAULT);
}

void mmix_rstack_domain_end(struct mm_struct *mm, struct mmix_rstack_domain *domain)
{
	lockdep_assert_held(&mm->context.rstacks->lock);
	refcount_dec(&domain->refs);
	rt_mutex_unlock(&mm->context.rstacks->lock);
}

int mmix_rstack_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	VMA_ITERATOR(vmi, mm, 0);
	struct mmix_rstack_registry *registry = mm->context.rstacks;
	struct mmix_rstack_domain *source, *domain;
	struct vm_area_struct *vma;
	u64 id = current->thread.rstack_chain;

	/*
	 * The calling thread cannot materialize while executing fork. Suspended
	 * ancestors are immutable to other threads. Other domains are not copied
	 * as active chains. mmap_lock serializes registry publication/removal;
	 * taking the transaction mutex here would invert the fault lock order.
	 */
	mmap_assert_write_locked(oldmm);
	registry->next_id = oldmm->context.rstacks->next_id;
	/* Preserve unrelated inherited memory, but strip its chain authority. */
	for_each_vma(vmi, vma)
		if (vma_is_arch_owned(vma))
			vm_flags_clear(vma, VM_ARCH_1);
	while (id) {
		source = find_domain(oldmm, id);
		if (!source)
			return -EINVAL;
		domain = kzalloc_obj(*domain);
		if (!domain)
			return -ENOMEM;
		domain->id = source->id;
		domain->parent = source->parent;
		domain->start = source->start;
		domain->depth = source->depth;
		mark_domain(mm, domain, true);
		if (!domain->backing_valid) {
			kfree(domain);
			return -EFAULT;
		}
		refcount_set(&domain->refs, 1);
		/* Only the active chain is copied, from leaf towards its root. */
		domain->children = registry->count ? 1 : 0;
		index_domain(registry, domain);
		list_add_tail(&domain->list, &registry->domains);
		account_domain(1);
		registry->count++;
		id = domain->parent;
	}
	return 0;
}

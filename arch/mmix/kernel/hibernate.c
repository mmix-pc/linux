// SPDX-License-Identifier: GPL-2.0-only
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/suspend.h>
#include <asm/boot.h>
#include <asm/sections.h>

extern const char mmix_restore_pages[], mmix_restore_pages_end[];
extern void mmix_resume_context(void);

static int mmix_hibernate_prepare(struct notifier_block *nb, unsigned long event,
				  void *unused)
{
	if (event == PM_HIBERNATION_PREPARE)
		return notifier_from_errno(-EOPNOTSUPP);
	return NOTIFY_DONE;
}

static struct notifier_block mmix_hibernate_notifier = {
	.notifier_call = mmix_hibernate_prepare,
};

static int __init mmix_hibernate_init(void)
{
	/* A parked secondary can still reference memory replaced by the image. */
	swsusp_hardware_signature = mmix_get_boot_info()->nr_cpus;
	if (swsusp_hardware_signature > 1)
		return register_pm_notifier(&mmix_hibernate_notifier);
	return 0;
}
core_initcall(mmix_hibernate_init);

int pfn_is_nosave(unsigned long pfn)
{
	return !memblock_is_map_memory(PFN_PHYS(pfn)) ||
	       (pfn >= virt_to_pfn(&__nosave_begin) &&
		pfn < virt_to_pfn(&__nosave_end));
}

int swsusp_arch_resume(void)
{
	typedef void (*restore_fn)(struct pbe *, void (*)(void));
	void *code;

	/* The snapshot device can supply an image without a swap signature. */
	if (swsusp_hardware_signature != 1)
		return -EOPNOTSUPP;
	code = (void *)get_safe_page(GFP_ATOMIC);

	if (!code)
		return -ENOMEM;
	memcpy(code, mmix_restore_pages,
	       mmix_restore_pages_end - mmix_restore_pages);
	asm volatile("SYNC 5\n\tSYNC 7" ::: "memory");
	((restore_fn)code)(restore_pblist, mmix_resume_context);
	unreachable();
}

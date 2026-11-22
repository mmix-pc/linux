// SPDX-License-Identifier: GPL-2.0-only
#include <linux/buildid.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/suspend.h>
#include <asm/boot.h>
#include <asm/sections.h>
#include "smp_boot.h"

extern char __mmix_park_text[];
extern const char mmix_restore_pages[], mmix_restore_pages_end[];
extern void mmix_resume_context(void);
extern int mmix_save_image(void);

struct mmix_image_header {
	u32 cpus;
	u8 build_id[BUILD_ID_SIZE_MAX];
};

int arch_hibernation_header_save(void *addr, unsigned int size)
{
	extern const char __start_notes[], __stop_notes[];
	struct mmix_image_header *hdr = addr;

	if (size < sizeof(*hdr))
		return -EOVERFLOW;
	/* The parked CPUs use the same physical text and mailbox addresses. */
	hdr->cpus = swsusp_hardware_signature;
	return build_id_parse_buf(__start_notes, hdr->build_id, __stop_notes - __start_notes);
}

int arch_hibernation_header_restore(void *addr)
{
	struct mmix_image_header expected;
	int err;

	err = arch_hibernation_header_save(&expected, sizeof(expected));
	if (err)
		return err;
	return memcmp(addr, &expected, sizeof(expected)) ? -EINVAL : 0;
}

static int __init mmix_hibernate_init(void)
{
	swsusp_hardware_signature = mmix_get_boot_info()->nr_cpus;
	return 0;
}
core_initcall(mmix_hibernate_init);

int pfn_is_nosave(unsigned long pfn)
{
	return pfn == virt_to_pfn(__mmix_park_text) ||
	       !memblock_is_map_memory(PFN_PHYS(pfn)) ||
	       (pfn >= virt_to_pfn(&__nosave_begin) &&
		pfn < virt_to_pfn(&__nosave_end));
}

int swsusp_arch_suspend(void)
{
	int err = mmix_freeze_boot_cpus();

	if (err)
		return err;
	err = mmix_save_image();
	/* Both snapshot completion and cold restore return through this frame. */
	mmix_thaw_boot_cpus();
	return err;
}

int swsusp_arch_resume(void)
{
	typedef void (*restore_fn)(struct pbe *, void (*)(void));
	void *code;
	int err;

	code = (void *)get_safe_page(GFP_ATOMIC);
	if (!code)
		return -ENOMEM;
	memcpy(code, mmix_restore_pages,
	       mmix_restore_pages_end - mmix_restore_pages);
	asm volatile("SYNC 5\n\tSYNC 7" ::: "memory");
	err = mmix_freeze_boot_cpus();
	if (err)
		return err;
	((restore_fn)code)(restore_pblist, mmix_resume_context);
	unreachable();
}

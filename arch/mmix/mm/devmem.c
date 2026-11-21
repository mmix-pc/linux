// SPDX-License-Identifier: GPL-2.0-only
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/of_address.h>
#include <linux/signal.h>
#include "fault.h"

/* Device accesses are completed by the user fault handler, without a PTE. */
const struct vm_operations_struct mmix_devmem_ops = {};

int mmix_devmem_mmap_prepare(struct vm_area_desc *desc)
{
	phys_addr_t phys = PFN_PHYS(desc->pgoff);
	unsigned long size = vma_desc_size(desc);
	struct device_node *node;
	struct resource res;

	if (phys < MMIX_IO_BASE)
		return size <= MMIX_IO_BASE - phys ? -EOPNOTSUPP : -EINVAL;
	if (phys >= PAGE_OFFSET || size != PAGE_SIZE)
		return -EINVAL;
	for_each_compatible_node(node, NULL, "virtio,mmio") {
		if (!of_device_is_available(node) ||
		    of_address_to_resource(node, 0, &res) || res.start != phys ||
		    resource_size(&res) < sizeof(u32))
			continue;
		of_node_put(node);
		if (vma_desc_test_any(desc, VMA_WRITE_BIT, VMA_EXEC_BIT))
			return -EACCES;
		if (!vma_desc_test_all(desc, VMA_READ_BIT, VMA_MAYSHARE_BIT))
			return -EINVAL;
		/* MMIX ioremap returns a permanent privileged direct alias. */
		desc->private_data = (__force void *)ioremap(phys, sizeof(u32));
		desc->vm_ops = &mmix_devmem_ops;
		vma_desc_set_flags(desc, VMA_IO_BIT, VMA_DONTEXPAND_BIT, VMA_DONTDUMP_BIT);
		vma_desc_clear_flags(desc, VMA_MAYWRITE_BIT, VMA_MAYEXEC_BIT);
		return 0;
	}
	return -EINVAL;
}

int mmix_devmem_load(struct vm_area_struct *vma, struct pt_regs *regs)
{
	u32 insn = regs->r_xx;
	unsigned int op = insn >> 24, x = (insn >> 16) & 255;
	unsigned int y = (insn >> 8) & 255, z = insn & 255;
	unsigned long addr;
	u32 value;

	/* LDT[I] and LDTU[I] only. RESUME_SET cannot target a marginal register. */
	if (!user_mode(regs) || regs->r_xx >> 32 != 0x03000000 ||
	    (op & ~3U) != 0x88 || (x >= regs->r_l && x < regs->r_g))
		return SIGBUS;
	addr = regs->regs[y] + ((op & 1) ? z : regs->regs[z]);
	/* The CPU may have aligned rYY. Check the original operands as well. */
	if (addr != vma->vm_start || regs->r_yy != addr ||
	    !range_is_allowed(vma->vm_pgoff, PAGE_SIZE))
		return SIGBUS;

	/* Preserve the big-endian CPU load of the four transport magic bytes. */
	value = ioread32be((__force void __iomem *)vma->vm_private_data);
	regs->r_zz = (op & 2) ? (unsigned long)value : (unsigned long)(s32)value;
	regs->r_xx = (2UL << 56) | insn;
	return 0;
}

// SPDX-License-Identifier: GPL-2.0-only
#include <linux/moduleloader.h>
#include <linux/unaligned.h>

#define R_MMIX_NONE	0
#define R_MMIX_64	5
#define R_MMIX_GETA	13

/* The assembler reserves three SWYMs after GETA for full-width addresses. */
static int relocate_geta(u8 *loc, u64 value)
{
	static const u8 opcodes[] = { 0xe3, 0xe6, 0xe5, 0xe4 }; /* SETL, INCML, INCMH, INCH */
	u8 reg = loc[1];
	int i;

	if (!IS_ALIGNED((unsigned long)loc, 4) || (loc[0] & 0xfe) != 0xf4)
		return -ENOEXEC;
	for (i = 1; i < ARRAY_SIZE(opcodes); i++)
		if (get_unaligned_be32(loc + 4 * i) != 0xfd000000)
			return -ENOEXEC;

	for (i = 0; i < ARRAY_SIZE(opcodes); i++) {
		put_unaligned_be32(((u32)opcodes[i] << 24) | (reg << 16) |
				   (value & 0xffff), loc + 4 * i);
		value >>= 16;
	}
	return 0;
}

int apply_relocate_add(Elf_Shdr *sechdrs, const char *strtab,
		       unsigned int symindex, unsigned int relsec,
		       struct module *mod)
{
	const Elf_Shdr *section = &sechdrs[relsec];
	const Elf_Shdr *target = &sechdrs[section->sh_info];
	const Elf_Rela *rel = (const void *)section->sh_addr;
	const Elf_Sym *symbols = (const void *)sechdrs[symindex].sh_addr;
	unsigned long count = sechdrs[symindex].sh_size / sizeof(*symbols);
	unsigned long i;

	if (section->sh_size % sizeof(*rel))
		return -ENOEXEC;

	for (i = 0; i < section->sh_size / sizeof(*rel); i++, rel++) {
		unsigned long sym = ELF64_R_SYM(rel->r_info);
		u32 type = ELF64_R_TYPE(rel->r_info);
		unsigned long offset = rel->r_offset;
		u8 *loc;
		u64 value;

		if (type == R_MMIX_NONE)
			continue;
		if (sym >= count || offset > target->sh_size)
			return -ENOEXEC;
		loc = (u8 *)target->sh_addr + offset;
		value = symbols[sym].st_value + rel->r_addend;
		switch (type) {
		case R_MMIX_64:
			if (target->sh_size - offset < sizeof(value))
				return -ENOEXEC;
			put_unaligned_be64(value, loc);
			break;
		case R_MMIX_GETA:
			if (target->sh_size - offset < 16 || relocate_geta(loc, value))
				return -ENOEXEC;
			break;
		default:
			pr_err("%s: unsupported MMIX relocation %u\n", mod->name, type);
			return -ENOEXEC;
		}
	}
	return 0;
}

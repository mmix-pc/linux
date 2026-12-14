// SPDX-License-Identifier: GPL-2.0-only
#include <linux/moduleloader.h>
#include <linux/unaligned.h>

#define R_MMIX_NONE	0
#define R_MMIX_64	5
#define R_MMIX_GETA	13
#define R_MMIX_PUSHJ_STUBBABLE	36

#define MMIX_CALL_STUB_SIZE	20

/* Count every call, including direct calls, to give each a private slot. */
static unsigned int count_calls(Elf_Shdr *sections, unsigned int end,
			       unsigned int target)
{
	unsigned int count = 0, i;
	unsigned long j;

	for (i = 1; i < end; i++) {
		const Elf_Shdr *sec = &sections[i];
		const Elf_Rela *rel = (const void *)sec->sh_addr;

		if (sec->sh_type != SHT_RELA || sec->sh_info != target)
			continue;
		for (j = 0; j < sec->sh_size / sizeof(*rel); j++)
			if (ELF64_R_TYPE(rel[j].r_info) == R_MMIX_PUSHJ_STUBBABLE)
				count++;
	}
	return count;
}

int module_frob_arch_sections(Elf_Ehdr *hdr, Elf_Shdr *sections,
			      char *secstrings, struct module *mod)
{
	unsigned long calls = 0, j;
	unsigned int i;

	for (i = 1; i < hdr->e_shnum; i++) {
		const Elf_Shdr *sec = &sections[i];
		const Elf_Rela *rel = (const void *)sec->sh_addr;

		if (sec->sh_type != SHT_RELA)
			continue;
		if (sec->sh_info >= hdr->e_shnum || sec->sh_size % sizeof(*rel))
			return -ENOEXEC;
		for (j = 0; j < sec->sh_size / sizeof(*rel); j++) {
			if (ELF64_R_TYPE(rel[j].r_info) != R_MMIX_PUSHJ_STUBBABLE)
				continue;
			/* arch_mod_section_prepend() returns an unsigned int. */
			if (++calls > UINT_MAX / MMIX_CALL_STUB_SIZE)
				return -ENOEXEC;
		}
	}
	mod->arch.sections = sections;
	mod->arch.num_sections = hdr->e_shnum;
	return 0;
}

unsigned int arch_mod_section_prepend(struct module *mod, unsigned int section)
{
	Elf_Shdr *sections = mod->arch.sections;

	if (!(sections[section].sh_flags & SHF_EXECINSTR))
		return 0;
	/* Keep every pool in the same allocation and lifetime as its code. */
	sections[section].sh_addralign = max_t(u64, sections[section].sh_addralign, 4);
	return count_calls(sections, mod->arch.num_sections, section) * MMIX_CALL_STUB_SIZE;
}

int module_finalize(const Elf_Ehdr *hdr, const Elf_Shdr *sections, struct module *mod)
{
	mod->arch.sections = NULL;
	mod->arch.num_sections = 0;
	return 0;
}

static void write_address(u8 *loc, u8 reg, u64 value)
{
	static const u8 opcodes[] = { 0xe3, 0xe6, 0xe5, 0xe4 }; /* SETL, INCML, INCMH, INCH */
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(opcodes); i++) {
		put_unaligned_be32(((u32)opcodes[i] << 24) | (reg << 16) |
				   (value & 0xffff), loc + 4 * i);
		value >>= 16;
	}
}

static bool call_reachable(s64 delta)
{
	return delta >= -0x40000 && delta <= 0x3fffc;
}

static int relocate_call(u8 *loc, u64 value, u8 *stub)
{
	s64 delta = value - (unsigned long)loc;
	u32 insn = get_unaligned_be32(loc);

	if (!IS_ALIGNED((unsigned long)loc | value, 4) || (loc[0] & 0xfe) != 0xf2)
		return -ENOEXEC;
	if (!call_reachable(delta)) {
		delta = (unsigned long)stub - (unsigned long)loc;
		if (!call_reachable(delta))
			return -ENOEXEC;
		/* PUSHJ already set rJ and pushed the register stack; do not call again. */
		write_address(stub, 255, value);
		put_unaligned_be32(0x9fffff00, stub + 16); /* GO $255,$255,0 */
	}
	insn &= 0xfeff0000;
	if (delta < 0)
		insn |= 0x01000000;
	insn |= (u64)(delta / 4) & 0xffff;
	put_unaligned_be32(insn, loc);
	return 0;
}

/* The assembler reserves three SWYMs after GETA for full-width addresses. */
static int relocate_geta(u8 *loc, u64 value)
{
	u8 reg = loc[1];
	int i;

	if (!IS_ALIGNED((unsigned long)loc, 4) || (loc[0] & 0xfe) != 0xf4)
		return -ENOEXEC;
	for (i = 1; i < 4; i++)
		if (get_unaligned_be32(loc + 4 * i) != 0xfd000000)
			return -ENOEXEC;

	write_address(loc, reg, value);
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
	unsigned int slot = count_calls(sechdrs, relsec, section->sh_info);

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
		case R_MMIX_PUSHJ_STUBBABLE:
			if (!(target->sh_flags & SHF_EXECINSTR) ||
			    target->sh_size - offset < 4 ||
			    relocate_call(loc, value, (u8 *)target->sh_addr -
					  (unsigned long)(++slot) * MMIX_CALL_STUB_SIZE)) {
				pr_err("%s: invalid or unreachable MMIX call at %#lx\n",
				       mod->name, offset);
				return -ENOEXEC;
			}
			break;
		default:
			pr_err("%s: unsupported MMIX relocation %u\n", mod->name, type);
			return -ENOEXEC;
		}
	}
	return 0;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obj.h"
#include "mem.h"

/* ---------------------------------------------------------------- */
/* Building objects                                                 */
/* ---------------------------------------------------------------- */

static u32 hash_name(const char *s, u32 len)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < len; i++)
		h = (h ^ (u8)s[i]) * 16777619u;
	return h;
}

u32 obj_named_section(struct obj *o, const char *name, u32 flags, bool nobits)
{
	if (!*name || !strcmp(name, ".symtab") || !strcmp(name, ".strtab") ||
	    !strcmp(name, ".shstrtab") || !strcmp(name, ".note.GNU-stack") ||
	    !strcmp(name, ".riscv.attributes") || !strncmp(name, ".rela.", 6))
		return SEC_UNDEF;
	for (u32 i = 0; i < o->nsec; i++) {
		const struct obj_section *s = &o->sec[i];
		if (!strcmp(s->name, name))
			return s->flags == flags && s->nobits == nobits ? i : SEC_UNDEF;
	}
	if (o->nsec >= 0x7f00) /* section headers, plus room for relocation sections */
		return SEC_UNDEF;
	if (o->nsec == o->capsec) {
		o->capsec = o->capsec ? 2 * o->capsec : 8;
		o->sec = xrealloc(o->sec, o->capsec * sizeof(*o->sec));
	}
	size_t n = strlen(name) + 1;
	char *copy = xmalloc(n);
	memcpy(copy, name, n);
	o->sec[o->nsec] = (struct obj_section) { .name = copy, .flags = flags, .nobits = nobits, .align = 1 };
	return o->nsec++;
}

void obj_init(struct obj *o)
{
	memset(o, 0, sizeof(*o));
	o->table_cap = 256;
	o->table = xcalloc(o->table_cap, sizeof(*o->table));
	obj_named_section(o, ".text", OBJ_ALLOC | OBJ_EXEC, false);
	obj_named_section(o, ".data", OBJ_ALLOC | OBJ_WRITE, false);
	obj_named_section(o, ".rodata", OBJ_ALLOC, false);
	obj_named_section(o, ".data.rel.ro", OBJ_ALLOC | OBJ_WRITE, false);
	obj_named_section(o, ".bss", OBJ_ALLOC | OBJ_WRITE, true);
	obj_named_section(o, ".tdata", OBJ_ALLOC | OBJ_WRITE | OBJ_TLS_FLAG, false);
	obj_named_section(o, ".tbss", OBJ_ALLOC | OBJ_WRITE | OBJ_TLS_FLAG, true);
}

void obj_free(struct obj *o)
{
	for (u32 s = 0; s < o->nsec; s++) {
		free((char *)o->sec[s].name);
		free(o->sec[s].data);
		free(o->sec[s].relocs);
	}
	for (u32 i = 0; i < o->nsyms; i++)
		if (o->syms[i].type != OBJ_SECTION)
			free((char *)o->syms[i].name);
	free(o->sec);
	free(o->syms);
	free(o->table);
	memset(o, 0, sizeof(*o));
}

static u32 new_symbol(struct obj *o, struct obj_symbol s)
{
	if (o->nsyms == o->capsyms) {
		o->capsyms = o->capsyms ? o->capsyms * 2 : 64;
		o->syms = xrealloc(o->syms, o->capsyms * sizeof(*o->syms));
	}
	o->syms[o->nsyms] = s;
	return o->nsyms++;
}

u32 obj_symbol(struct obj *o, const char *name, u32 length)
{
	u32 h = hash_name(name, length);
	u32 mask = o->table_cap - 1;
	u32 i = h & mask;
	for (;; i = (i + 1) & mask) {
		u32 e = o->table[i];
		if (!e)
			break;
		const struct obj_symbol *s = &o->syms[e - 1];
		if (s->length == length && memcmp(s->name, name, length) == 0)
			return e - 1;
	}
	char *copy = xmalloc(length + 1); /* names may not outlive the front end's buffers */
	memcpy(copy, name, length);
	copy[length] = '\0';
	u32 id = new_symbol(o, (struct obj_symbol) { copy, length, SEC_UNDEF, OBJ_GLOBAL, OBJ_NOTYPE, 0, 0 });
	o->table[i] = id + 1;
	if (2 * o->nsyms > o->table_cap) {
		free(o->table);
		o->table_cap *= 2;
		o->table = xcalloc(o->table_cap, sizeof(*o->table));
		for (u32 k = 0; k < o->nsyms; k++) {
			if (o->syms[k].type == OBJ_SECTION)
				continue;
			u32 j = hash_name(o->syms[k].name, o->syms[k].length) & (o->table_cap - 1);
			while (o->table[j])
				j = (j + 1) & (o->table_cap - 1);
			o->table[j] = k + 1;
		}
	}
	return id;
}

u32 obj_section_symbol(struct obj *o, u32 s)
{
	if (!o->sec[s].symbol)
		o->sec[s].symbol = new_symbol(o, (struct obj_symbol) { "", 0, (u16)s, OBJ_LOCAL, OBJ_SECTION, 0, 0 }) + 1;
	return o->sec[s].symbol - 1;
}

void obj_define(struct obj *o, u32 sym, u32 s, u64 value, u64 size, u8 bind, u8 type)
{
	struct obj_symbol *y = &o->syms[sym];
	y->section = (u16)s;
	y->value = value;
	y->size = size;
	y->bind = bind;
	y->type = type;
}

u64 obj_append(struct obj *o, u32 s, const void *data, u64 size, u32 align)
{
	struct obj_section *sec = &o->sec[s];
	if (align > sec->align)
		sec->align = align;
	u64 at = align > 1 ? (sec->size + align - 1) / align * align : sec->size;
	if (!sec->nobits && at + size > sec->size) {
		if (at + size > sec->cap) {
			while (at + size > sec->cap)
				sec->cap = sec->cap ? sec->cap * 2 : 4096;
			sec->data = xrealloc(sec->data, sec->cap);
		}
		/* Padding: int3 in code (never executed), zeros elsewhere. */
		memset(sec->data + sec->size, sec->flags & OBJ_EXEC ? 0xcc : 0, at - sec->size);
		if (data)
			memcpy(sec->data + at, data, size);
		else
			memset(sec->data + at, 0, size);
	}
	sec->size = at + size;
	return at;
}

void obj_reloc(struct obj *o, u32 s, u64 offset, u32 sym, u32 type, i64 addend)
{
	struct obj_section *sec = &o->sec[s];
	if (sec->nrelocs == sec->caprelocs) {
		sec->caprelocs = sec->caprelocs ? sec->caprelocs * 2 : 64;
		sec->relocs = xrealloc(sec->relocs, sec->caprelocs * sizeof(*sec->relocs));
	}
	sec->relocs[sec->nrelocs++] = (struct obj_reloc) { offset, sym, type, addend, 0 };
}

/* ---------------------------------------------------------------- */
/* ELF64                                                            */
/* ---------------------------------------------------------------- */

struct buf {
	u8 *p;
	u64 n, cap;
};

static void put(struct buf *b, const void *data, u64 n)
{
	if (b->n + n > b->cap) {
		while (b->n + n > b->cap)
			b->cap = b->cap ? b->cap * 2 : 65536;
		b->p = xrealloc(b->p, b->cap);
	}
	if (data)
		memcpy(b->p + b->n, data, n);
	else
		memset(b->p + b->n, 0, n);
	b->n += n;
}

static void put_align(struct buf *b, u64 align)
{
	while (b->n % align)
		put(b, NULL, 1);
}

static void put_u8(struct buf *b, u8 v) { put(b, &v, 1); }
static void put_u16(struct buf *b, u16 v) { u8 x[2] = { (u8)v, (u8)(v >> 8) }; put(b, x, 2); }
static void put_u32(struct buf *b, u32 v) { for (int i = 0; i < 4; i++) put_u8(b, (u8)(v >> (8 * i))); }
static void put_u64(struct buf *b, u64 v) { for (int i = 0; i < 8; i++) put_u8(b, (u8)(v >> (8 * i))); }

static u32 add_string(struct buf *strtab, const char *s, u32 len)
{
	u32 at = (u32)strtab->n;
	put(strtab, s, len);
	put_u8(strtab, 0);
	return at;
}

enum {
	SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3, SHT_RELA = 4, SHT_NOBITS = 8,
	SHF_WRITE = 1, SHF_ALLOC = 2, SHF_EXECINSTR = 4, SHF_INFO_LINK = 0x40, SHF_TLS = 0x400,
};

struct shdr {
	u32 name, type;
	u64 flags, addr, offset, size;
	u32 link, info;
	u64 addralign, entsize;
};

struct fn_range {
	u64 start, end;
	u32 sym;
	u64 to;            /* its new offset */
	bool live;
};

static int range_order(const void *x, const void *y)
{
	const struct fn_range *a = x, *b = y;
	return a->start < b->start ? -1 : a->start > b->start;
}

/* The function containing .text offset `at` (or -1). */
static i64 range_of(const struct fn_range *r, u32 n, u64 at)
{
	u32 lo = 0, hi = n;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;
		if (at < r[mid].start)
			hi = mid;
		else if (at >= r[mid].end)
			lo = mid + 1;
		else
			return mid;
	}
	return -1;
}

void obj_drop_unused_functions(struct obj *o)
{
	struct obj_section *t = &o->sec[SEC_TEXT];
	u32 n = 0;
	for (u32 i = 0; i < o->nsyms; i++)
		n += o->syms[i].section == SEC_TEXT && o->syms[i].type == OBJ_FUNC;
	if (!n)
		return;
	struct fn_range *r = xmalloc(n * sizeof(*r));
	u32 *range_of_sym = xmalloc((o->nsyms + 1) * sizeof(u32));
	n = 0;
	for (u32 i = 0; i < o->nsyms; i++) {
		range_of_sym[i] = UINT32_MAX;
		const struct obj_symbol *y = &o->syms[i];
		if (y->section == SEC_TEXT && y->type == OBJ_FUNC)
			r[n++] = (struct fn_range) { y->value, y->value + y->size, i, 0, y->bind == OBJ_GLOBAL };
	}
	qsort(r, n, sizeof(*r), range_order);
	for (u32 k = 0; k < n; k++)
		range_of_sym[r[k].sym] = k;
	u32 text_sym = o->sec[SEC_TEXT].symbol ? o->sec[SEC_TEXT].symbol - 1 : UINT32_MAX;
	/* roots: what the other sections refer to */
	u32 *work = xmalloc((n + 1) * sizeof(u32)), nw = 0;
	for (u32 k = 0; k < n; k++)
		if (r[k].live)
			work[nw++] = k;
	for (u32 s = 0; s < o->nsec; s++) {
		if (s == SEC_TEXT)
			continue;
		for (u32 i = 0; i < o->sec[s].nrelocs; i++) {
			const struct obj_reloc *x = &o->sec[s].relocs[i];
			u32 k = range_of_sym[x->symbol];
			if (x->symbol == text_sym)
				continue; /* (a jump table: kept by the function using it, below) */
			if (k != UINT32_MAX && !r[k].live) {
				r[k].live = true;
				work[nw++] = k;
			}
		}
	}
	/* through the functions' own relocations (sorted by offset within .text? not needed: by range) */
	u32 *first = xcalloc(n + 1, sizeof(u32)), *count = xcalloc(n + 1, sizeof(u32));
	u32 *order = xmalloc((t->nrelocs + 1) * sizeof(u32));
	for (u32 i = 0; i < t->nrelocs; i++) {
		i64 k = range_of(r, n, t->relocs[i].offset);
		if (k >= 0)
			count[k]++;
	}
	for (u32 k = 1; k <= n; k++)
		first[k] = first[k - 1] + count[k - 1];
	memset(count, 0, (n + 1) * sizeof(u32));
	for (u32 i = 0; i < t->nrelocs; i++) {
		i64 k = range_of(r, n, t->relocs[i].offset);
		if (k >= 0)
			order[first[k] + count[k]++] = i;
	}
	while (nw) {
		u32 k = work[--nw];
		for (u32 j = 0; j < count[k]; j++) {
			const struct obj_reloc *x = &t->relocs[order[first[k] + j]];
			u32 g = range_of_sym[x->symbol];
			if (g != UINT32_MAX && !r[g].live) {
				r[g].live = true;
				work[nw++] = g;
			}
		}
	}
	u32 dead = 0;
	for (u32 k = 0; k < n; k++)
		dead += !r[k].live;
	if (dead) {
		/* Keep each function's alignment within the section, including inline asm. */
		u8 *data = xmalloc(t->size + 16);
		u64 at = 0;
		for (u32 k = 0; k < n; k++) {
			/* bytes between functions (padding) go with the function before */
			u64 end = k + 1 < n ? r[k + 1].start : t->size;
			if (!r[k].live)
				continue;
			u64 pad = (r[k].start - at) & (t->align - 1);
			memset(data + at, 0xcc, pad);
			at += pad;
			r[k].to = at;
			memcpy(data + at, t->data + r[k].start, end - r[k].start);
			at += end - r[k].start;
		}
		/* relocations: those in dead functions go, the others move */
		u32 w = 0;
		for (u32 i = 0; i < t->nrelocs; i++) {
			struct obj_reloc x = t->relocs[i];
			i64 k = range_of(r, n, x.offset);
			if (k < 0 || !r[k].live)
				continue;
			x.offset = x.offset - r[k].start + r[k].to;
			if (x.symbol == text_sym) {
				i64 tk = range_of(r, n, (u64)x.addend);
				if (tk >= 0)
					x.addend = x.addend - (i64)r[tk].start + (i64)r[tk].to;
			}
			t->relocs[w++] = x;
		}
		t->nrelocs = w;
		/* jump tables (in .rodata) point into .text: follow, or drop with a dead function */
		for (u32 s = 0; s < o->nsec; s++) {
			if (s == SEC_TEXT)
				continue;
			struct obj_section *sec = &o->sec[s];
			u32 v = 0;
			for (u32 i = 0; i < sec->nrelocs; i++) {
				struct obj_reloc x = sec->relocs[i];
				if (x.symbol == text_sym && x.owner) {
					/* (jump table entries: into their function, which moved or went) */
					u32 tk = range_of_sym[x.owner - 1];
					if (tk != UINT32_MAX && !r[tk].live)
						continue;
					if (tk != UINT32_MAX)
						x.addend = x.addend - (i64)r[tk].start + (i64)r[tk].to;
				}
				sec->relocs[v++] = x;
			}
			sec->nrelocs = v;
		}
		/* Local labels used by paired PC-relative relocations move with their code. */
		for (u32 i = 0; i < o->nsyms; i++) {
			struct obj_symbol *y = &o->syms[i];
			if (y->section != SEC_TEXT || y->type != OBJ_NOTYPE || y->bind != OBJ_LOCAL)
				continue;
			i64 k = range_of(r, n, y->value);
			if (k >= 0 && r[k].live)
				y->value = y->value - r[k].start + r[k].to;
			else if (k >= 0)
				y->type = OBJ_DEAD;
		}
		for (u32 k = 0; k < n; k++) {
			struct obj_symbol *y = &o->syms[r[k].sym];
			if (r[k].live) {
				y->value = r[k].to;
			} else {
				/* gone: an undefined local would be wrong; it is nothing now */
				y->section = SEC_UNDEF;
				y->size = 0;
				y->value = 0;
				y->bind = OBJ_LOCAL;
				y->type = OBJ_DEAD;
			}
		}
		free(t->data);
		t->data = data;
		t->size = at;
		t->cap = t->size + 16;
	}
	free(r);
	free(range_of_sym);
	free(work);
	free(first);
	free(count);
	free(order);
}

bool elf_write(const struct obj *o, u16 machine, const char *arch, const char *path)
{
	struct buf file = { 0 }, shstr = { 0 }, str = { 0 };
	struct shdr *sh = xcalloc(2 * o->nsec + 8, sizeof(*sh));
	u32 nsh = 1;
	put_u8(&shstr, 0);
	put_u8(&str, 0);

	/* The ELF header is written last, when the offsets are known. */
	put(&file, NULL, 64);

	/* Section contents (empty sections are left out). */
	u32 *index_of = xcalloc(o->nsec, sizeof(*index_of));
	for (u32 s = 0; s < o->nsec; s++) {
		const struct obj_section *sec = &o->sec[s];
		if (!sec->size && !sec->symbol && s != SEC_TEXT && s < SEC_COUNT)
			continue;
		put_align(&file, sec->align > 16 ? sec->align : 16);
		struct shdr *h = &sh[nsh];
		h->name = add_string(&shstr, sec->name, (u32)strlen(sec->name));
		h->type = sec->nobits ? SHT_NOBITS : SHT_PROGBITS;
		h->flags = sec->flags;
		h->offset = file.n;
		h->size = sec->size;
		h->addralign = sec->align;
		if (h->type != SHT_NOBITS)
			put(&file, sec->data, sec->size);
		index_of[s] = nsh++;
	}

	if (arch) {
		u32 len = (u32)strlen(arch) + 1;
		struct shdr *h = &sh[nsh++];
		h->name = add_string(&shstr, ".riscv.attributes", 17);
		h->type = 0x70000003; /* SHT_RISCV_ATTRIBUTES */
		h->offset = file.n;
		h->addralign = 1;
		put_u8(&file, 'A');
		put_u32(&file, 18 + len); /* vendor subsection length */
		put(&file, "riscv", 6);
		put_u8(&file, 1); /* Tag_File */
		put_u32(&file, 8 + len);
		put_u8(&file, 4); /* Tag_RISCV_stack_align */
		put_u8(&file, 16);
		put_u8(&file, 5); /* Tag_RISCV_arch */
		put(&file, arch, len);
		h->size = file.n - h->offset;
	}

	/* Symbols: the null one, then locals (sections first), then globals. */
	u32 nsyms = o->nsyms;
	u32 *order = xmalloc((nsyms + 1) * sizeof(*order));
	u32 *elf_index = xmalloc((nsyms + 1) * sizeof(*elf_index));
	u32 n = 0;
	for (int pass = 0; pass < 2; pass++)
		for (u32 i = 0; i < nsyms; i++)
			if ((o->syms[i].bind == OBJ_LOCAL) == (pass == 0) && o->syms[i].type != OBJ_DEAD)
				order[n++] = i;
	u32 first_global = 1;
	for (u32 k = 0; k < n; k++) {
		elf_index[order[k]] = k + 1;
		if (o->syms[order[k]].bind == OBJ_LOCAL)
			first_global = k + 2;
	}

	put_align(&file, 8);
	u64 symtab_off = file.n;
	put(&file, NULL, 24); /* the null symbol */
	static const u8 types[] = { [OBJ_NOTYPE] = 0, [OBJ_FUNC] = 2, [OBJ_OBJECT] = 1, [OBJ_TLS] = 6, [OBJ_SECTION] = 3 };
	for (u32 k = 0; k < n; k++) {
		const struct obj_symbol *s = &o->syms[order[k]];
		u32 name = s->type == OBJ_SECTION ? 0 : add_string(&str, s->name, s->length);
		u8 type = types[s->type];
		/* An undefined reference to thread-local data must say so. */
		put_u32(&file, name);
		put_u8(&file, (u8)((s->bind == OBJ_LOCAL ? 0 : 1) << 4 | type));
		put_u8(&file, 0);
		put_u16(&file, (u16)(s->section == SEC_UNDEF ? 0 : index_of[s->section]));
		put_u64(&file, s->value);
		put_u64(&file, s->size);
	}
	u32 symtab_index = nsh;
	struct shdr *h = &sh[nsh++];
	h->name = add_string(&shstr, ".symtab", 7);
	h->type = SHT_SYMTAB;
	h->offset = symtab_off;
	h->size = (u64)(n + 1) * 24;
	h->info = first_global;
	h->addralign = 8;
	h->entsize = 24;

	/* Relocations. */
	for (u32 s = 0; s < o->nsec; s++) {
		const struct obj_section *sec = &o->sec[s];
		if (!sec->nrelocs || !index_of[s])
			continue;
		put_align(&file, 8);
		struct shdr *r = &sh[nsh];
		u32 len = (u32)strlen(sec->name);
		r->name = (u32)shstr.n;
		put(&shstr, ".rela", 5);
		put(&shstr, sec->name, len + 1);
		r->type = SHT_RELA;
		r->flags = SHF_INFO_LINK;
		r->offset = file.n;
		r->size = (u64)sec->nrelocs * 24;
		r->link = symtab_index;
		r->info = index_of[s];
		r->addralign = 8;
		r->entsize = 24;
		for (u32 i = 0; i < sec->nrelocs; i++) {
			const struct obj_reloc *x = &sec->relocs[i];
			put_u64(&file, x->offset);
			put_u64(&file, (u64)elf_index[x->symbol] << 32 | x->type);
			put_u64(&file, (u64)x->addend);
		}
		nsh++;
	}

	/* No executable stack. */
	sh[nsh].name = add_string(&shstr, ".note.GNU-stack", 15);
	sh[nsh].type = SHT_PROGBITS;
	sh[nsh].offset = file.n;
	sh[nsh].addralign = 1;
	nsh++;

	u32 strtab_index = nsh;
	sh[nsh].name = add_string(&shstr, ".strtab", 7);
	sh[nsh].type = SHT_STRTAB;
	sh[nsh].offset = file.n;
	sh[nsh].size = str.n;
	sh[nsh].addralign = 1;
	put(&file, str.p, str.n);
	nsh++;
	sh[symtab_index].link = strtab_index;

	u32 shstr_index = nsh;
	sh[nsh].name = add_string(&shstr, ".shstrtab", 9);
	sh[nsh].type = SHT_STRTAB;
	sh[nsh].offset = file.n;
	sh[nsh].addralign = 1;
	u64 shstr_size_at = nsh;
	nsh++;
	put(&file, shstr.p, shstr.n);
	sh[shstr_size_at].size = shstr.n;

	put_align(&file, 8);
	u64 shoff = file.n;
	for (u32 i = 0; i < nsh; i++) {
		put_u32(&file, sh[i].name);
		put_u32(&file, sh[i].type);
		put_u64(&file, sh[i].flags);
		put_u64(&file, sh[i].addr);
		put_u64(&file, sh[i].offset);
		put_u64(&file, sh[i].size);
		put_u32(&file, sh[i].link);
		put_u32(&file, sh[i].info);
		put_u64(&file, sh[i].addralign);
		put_u64(&file, sh[i].entsize);
	}

	/* The header. */
	struct buf hdr = { 0 };
	static const u8 ident[16] = { 0x7f, 'E', 'L', 'F', 2 /* 64-bit */, 1 /* little endian */, 1 /* version */, 0 /* System V */ };
	put(&hdr, ident, 16);
	put_u16(&hdr, 1); /* ET_REL */
	put_u16(&hdr, machine);
	put_u32(&hdr, 1);
	put_u64(&hdr, 0); /* entry */
	put_u64(&hdr, 0); /* program headers */
	put_u64(&hdr, shoff);
	put_u32(&hdr, o->elf_flags);
	put_u16(&hdr, 64);
	put_u16(&hdr, 0);
	put_u16(&hdr, 0);
	put_u16(&hdr, 64);
	put_u16(&hdr, (u16)nsh);
	put_u16(&hdr, (u16)shstr_index);
	memcpy(file.p, hdr.p, 64);

	FILE *fp = fopen(path, "wb");
	bool ok = fp && fwrite(file.p, 1, file.n, fp) == file.n;
	if (fp && fclose(fp) != 0)
		ok = false;
	free(hdr.p);
	free(file.p);
	free(shstr.p);
	free(str.p);
	free(order);
	free(elf_index);
	free(index_of);
	free(sh);
	return ok;
}

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cg.h"
#include "diag.h"
#include "dwarf.h"
#include "mem.h"
#include "parser.h"
#include "types.h"

/* DWARF32 version 4, with one compile unit per ELF object. */
struct debug_local {
	struct ir_debug_var var;
	i32 frame_offset;
	bool has_slot;
};

struct debug_function {
	u32 symbol, name, length, type;
	struct cg_debug_row *rows;
	u32 nrows;
	struct cg_cfi_row *cfi;
	u32 ncfi;
	struct debug_local *vars;
	u32 nvars;
};

struct debug_global {
	u32 symbol, name, length, type;
	bool tls;
};

struct dwarf {
	struct diag *diag;
	struct debug_function *functions;
	struct debug_global *globals;
	u32 nf, capf, ng, capg;
};

struct buffer {
	u8 *bytes;
	u32 n, cap;
};

struct type_reference { u32 at, type; };
struct writer {
	struct dwarf *d;
	const struct types *types;
	struct obj *obj;
	u32 abs_reloc, offset_reloc, tls_reloc;
	u32 info_sec, line_sec, abbrev_sec, ranges_sec, frame_sec;
	struct buffer info, line, abbrev, ranges, frame;
	u32 *type_offsets;
	u32 *file_indices;
	u8 *marked;
	struct type_reference *refs;
	u32 nrefs, caprefs;
};

#define APPEND(array, n, cap, value) do { \
	if ((n) == (cap)) { \
		(cap) = (cap) ? (cap) * 2 : 16; \
		(array) = xrealloc((array), (cap) * sizeof(*(array))); \
	} \
	(array)[(n)++] = (value); \
} while (0)

struct dwarf *dwarf_new(struct diag *diag)
{
	struct dwarf *d = xcalloc(1, sizeof(*d));
	d->diag = diag;
	return d;
}

void dwarf_function(struct dwarf *d, const struct cg *g, u32 sym)
{
	const struct ir *ir = g->ir;
	u32 nr = g->ndebug_rows, nv = ir->ndebug_vars, nc = g->ncfi_rows;
	struct debug_function f = {
		.symbol = sym, .name = ir->debug_decl, .length = ir->debug_name_length, .type = ir->debug_type,
		.rows = nr ? xmalloc(nr * sizeof(*f.rows)) : NULL,
		.nrows = nr, .vars = nv ? xmalloc(nv * sizeof(*f.vars)) : NULL, .nvars = nv,
		.cfi = nc ? xmalloc(nc * sizeof(*f.cfi)) : NULL, .ncfi = nc,
	};
	u64 base = g->obj->syms[sym].value;
	for (u32 i = 0; i < nr; i++) {
		f.rows[i] = g->debug_rows[i];
		f.rows[i].pc -= base;
	}
	for (u32 i = 0; i < nc; i++) {
		f.cfi[i] = g->cfi_rows[i];
		f.cfi[i].pc -= base;
	}
	for (u32 i = 0; i < nv; i++) {
		struct ir_debug_var v = ir->debug_vars[i];
		u32 slot = g->ir_slot[v.slot];
		f.vars[i] = (struct debug_local) { v, slot ? g->slots[slot - 1].offset : 0, slot != 0 };
	}
	APPEND(d->functions, d->nf, d->capf, f);
}

void dwarf_global(struct dwarf *d, const struct global_info *info, u32 sym)
{
	if (!info->debug_name_length)
		return;
	struct debug_global global = { sym, info->debug_decl, info->debug_name_length,
		info->debug_type, info->is_thread_local };
	APPEND(d->globals, d->ng, d->capg, global);
}

void dwarf_free(struct dwarf *d)
{
	if (!d)
		return;
	for (u32 i = 0; i < d->nf; i++) {
		free(d->functions[i].rows);
		free(d->functions[i].cfi);
		free(d->functions[i].vars);
	}
	free(d->functions);
	free(d->globals);
	free(d);
}

static void put(struct buffer *b, const void *bytes, u32 n)
{
	if (b->n + n > b->cap) {
		u32 cap = b->cap ? b->cap : 128;
		while (cap < b->n + n)
			cap *= 2;
		b->bytes = xrealloc(b->bytes, cap);
		b->cap = cap;
	}
	if (n) {
		memcpy(b->bytes + b->n, bytes, n);
		b->n += n;
	}
}

static void byte(struct buffer *b, u8 v)
{
	put(b, &v, 1);
}

static void fixed(struct buffer *b, u64 v, u32 n)
{
	for (u32 i = 0; i < n; i++)
		byte(b, (u8)(v >> (8 * i)));
}

static void patch32(struct buffer *b, u32 at, u32 v)
{
	for (u32 i = 0; i < 4; i++)
		b->bytes[at + i] = (u8)(v >> (i * 8));
}

static void uleb(struct buffer *b, u64 v)
{
	do {
		u8 bits = (u8)(v & 0x7f);
		v >>= 7;
		byte(b, bits | (v ? 0x80 : 0));
	} while (v);
}

static void sleb(struct buffer *b, i64 v)
{
	for (;;) {
		u8 bits = (u8)(v & 0x7f);
		i64 next = v / 128;
		if (v < 0 && (v & 0x7f))
			next--;
		bool done = (next == 0 && !(bits & 0x40)) || (next == -1 && (bits & 0x40));
		byte(b, bits | (done ? 0 : 0x80));
		if (done)
			return;
		v = next;
	}
}

static void name(struct buffer *b, const char *s, u32 n)
{
	put(b, s, n);
	byte(b, 0);
}

static void string(struct buffer *b, const char *s)
{
	name(b, s, (u32)strlen(s));
}

static void address(struct writer *w, struct buffer *b, u32 section, u32 sym, u64 addend)
{
	obj_reloc(w->obj, section, b->n, sym, w->abs_reloc, (i64)addend);
	fixed(b, 0, 8);
}

static void section_offset(struct writer *w, u32 section)
{
	obj_reloc(w->obj, w->info_sec, w->info.n, obj_section_symbol(w->obj, section), w->offset_reloc, 0);
	fixed(&w->info, 0, 4);
}

/* Abbreviations used by the emitter below. All attributes are written in table order. */
enum {
	AB_CU = 1, AB_FN, AB_LOCAL, AB_PARAM, AB_GLOBAL, AB_BASE, AB_VOID, AB_POINTER, AB_ARRAY, AB_COUNT,
	AB_STRUCT, AB_UNION, AB_MEMBER, AB_BITFIELD, AB_CONST, AB_VOLATILE, AB_RESTRICT,
	AB_FUNCTYPE, AB_FUNCPARAM, AB_VARARGS, AB_INCOMPLETE, AB_UNION_FWD, AB_LEAF_FN,
};
enum {
	FORM_ADDR = 1, FORM_DATA2 = 5, FORM_DATA8 = 7, FORM_STRING = 8, FORM_FLAG = 12,
	FORM_UDATA = 15, FORM_REF4 = 19, FORM_SEC_OFFSET = 23, FORM_EXPRLOC = 24,
};
enum {
	AT_LOCATION = 2, AT_NAME = 3, AT_BYTE_SIZE = 11, AT_BIT_SIZE = 13, AT_STMT_LIST = 16,
	AT_LOW_PC = 17, AT_HIGH_PC = 18, AT_LANGUAGE = 19, AT_COMP_DIR = 27, AT_PRODUCER = 37,
	AT_COUNT = 55, AT_DATA_MEMBER_LOCATION = 56, AT_DECL_COLUMN = 57, AT_DECL_FILE = 58,
	AT_DECL_LINE = 59, AT_DECLARATION = 60, AT_ENCODING = 62, AT_EXTERNAL = 63,
	AT_FRAME_BASE = 64, AT_TYPE = 73, AT_RANGES = 85, AT_DATA_BIT_OFFSET = 107, AT_LINKAGE_NAME = 110,
};

struct abbrev {
	u8 tag, children;
	u8 attrs[24];
};

static const struct abbrev abbreviations[] = {
	[AB_CU] = { 0x11, 1, { AT_PRODUCER, FORM_STRING, AT_LANGUAGE, FORM_DATA2, AT_NAME, FORM_STRING,
		AT_COMP_DIR, FORM_STRING, AT_STMT_LIST, FORM_SEC_OFFSET, AT_LOW_PC, FORM_ADDR, AT_RANGES, FORM_SEC_OFFSET } },
	[AB_FN] = { 0x2e, 1, { AT_NAME, FORM_STRING, AT_LINKAGE_NAME, FORM_STRING, AT_DECL_FILE, FORM_UDATA,
		AT_DECL_LINE, FORM_UDATA, AT_DECL_COLUMN, FORM_UDATA, AT_TYPE, FORM_REF4, AT_EXTERNAL, FORM_FLAG,
		AT_LOW_PC, FORM_ADDR, AT_HIGH_PC, FORM_DATA8, AT_FRAME_BASE, FORM_EXPRLOC } },
	[AB_LEAF_FN] = { 0x2e, 0, { AT_NAME, FORM_STRING, AT_LINKAGE_NAME, FORM_STRING, AT_DECL_FILE, FORM_UDATA,
		AT_DECL_LINE, FORM_UDATA, AT_DECL_COLUMN, FORM_UDATA, AT_TYPE, FORM_REF4, AT_EXTERNAL, FORM_FLAG,
		AT_LOW_PC, FORM_ADDR, AT_HIGH_PC, FORM_DATA8, AT_FRAME_BASE, FORM_EXPRLOC } },
	[AB_LOCAL] = { 0x34, 0, { AT_NAME, FORM_STRING, AT_TYPE, FORM_REF4, AT_DECL_FILE, FORM_UDATA,
		AT_DECL_LINE, FORM_UDATA, AT_LOCATION, FORM_EXPRLOC } },
	[AB_PARAM] = { 5, 0, { AT_NAME, FORM_STRING, AT_TYPE, FORM_REF4, AT_DECL_FILE, FORM_UDATA,
		AT_DECL_LINE, FORM_UDATA, AT_LOCATION, FORM_EXPRLOC } },
	[AB_GLOBAL] = { 0x34, 0, { AT_NAME, FORM_STRING, AT_LINKAGE_NAME, FORM_STRING, AT_TYPE, FORM_REF4,
		AT_DECL_FILE, FORM_UDATA, AT_DECL_LINE, FORM_UDATA, AT_EXTERNAL, FORM_FLAG, AT_LOCATION, FORM_EXPRLOC } },
	[AB_BASE] = { 0x24, 0, { AT_NAME, FORM_STRING, AT_ENCODING, FORM_UDATA, AT_BYTE_SIZE, FORM_UDATA } },
	[AB_VOID] = { 0x3b, 0, { AT_NAME, FORM_STRING } },
	[AB_POINTER] = { 0x0f, 0, { AT_TYPE, FORM_REF4, AT_BYTE_SIZE, FORM_UDATA } },
	[AB_ARRAY] = { 1, 1, { AT_TYPE, FORM_REF4 } },
	[AB_COUNT] = { 0x21, 0, { AT_COUNT, FORM_UDATA } },
	[AB_STRUCT] = { 0x13, 1, { AT_NAME, FORM_STRING, AT_BYTE_SIZE, FORM_UDATA } },
	[AB_UNION] = { 0x17, 1, { AT_NAME, FORM_STRING, AT_BYTE_SIZE, FORM_UDATA } },
	[AB_MEMBER] = { 0x0d, 0, { AT_NAME, FORM_STRING, AT_TYPE, FORM_REF4, AT_DATA_MEMBER_LOCATION, FORM_UDATA } },
	[AB_BITFIELD] = { 0x0d, 0, { AT_NAME, FORM_STRING, AT_TYPE, FORM_REF4,
		AT_DATA_BIT_OFFSET, FORM_UDATA, AT_BIT_SIZE, FORM_UDATA } },
	[AB_CONST] = { 0x26, 0, { AT_TYPE, FORM_REF4 } },
	[AB_VOLATILE] = { 0x35, 0, { AT_TYPE, FORM_REF4 } },
	[AB_RESTRICT] = { 0x37, 0, { AT_TYPE, FORM_REF4 } },
	[AB_FUNCTYPE] = { 0x15, 1, { AT_TYPE, FORM_REF4 } },
	[AB_FUNCPARAM] = { 5, 0, { AT_TYPE, FORM_REF4 } },
	[AB_VARARGS] = { 0x18, 0, { 0 } },
	[AB_INCOMPLETE] = { 0x13, 0, { AT_NAME, FORM_STRING, AT_DECLARATION, FORM_FLAG } },
	[AB_UNION_FWD] = { 0x17, 0, { AT_NAME, FORM_STRING, AT_DECLARATION, FORM_FLAG } },
};

static void write_abbreviations(struct buffer *b)
{
	for (u32 i = 1; i < sizeof(abbreviations) / sizeof(abbreviations[0]); i++) {
		const struct abbrev *a = &abbreviations[i];
		uleb(b, i);
		uleb(b, a->tag);
		byte(b, a->children);
		for (u32 j = 0; j < sizeof(a->attrs) && a->attrs[j]; j++)
			uleb(b, a->attrs[j]);
		byte(b, 0);
		byte(b, 0);
	}
	byte(b, 0);
}

static void type_ref(struct writer *w, u32 type)
{
	const struct type *t = type_get(w->types, type);
	if (t->quals == Q_ATOMIC)
		type = t->unqual;
	struct type_reference p = { w->info.n, type };
	APPEND(w->refs, w->nrefs, w->caprefs, p);
	fixed(&w->info, 0, 4);
}

static void mark_type(struct writer *w, u32 id)
{
	if (w->marked[id])
		return;
	w->marked[id] = 1;
	const struct types *ts = w->types;
	const struct type *t = type_get(ts, id);
	if (t->quals) {
		mark_type(w, t->unqual);
	} else if (t->kind == TY_POINTER || t->kind == TY_ARRAY) {
		mark_type(w, t->base);
	} else if (t->kind == TY_FUNCTION) {
		mark_type(w, t->base);
		for (u32 i = 0; i < t->nparams; i++)
			mark_type(w, ts->params[t->params + i]);
	} else if (type_is_record(ts, id)) {
		for (u32 i = 0; i < t->nmembers; i++)
			mark_type(w, ts->members[t->members + i].type);
	}
}

static void write_type(struct writer *w, u32 id)
{
	const struct types *ts = w->types;
	const struct type *t = type_get(ts, id);
	struct buffer *b = &w->info;
	w->type_offsets[id] = b->n;
	if (t->quals) {
		if (t->quals == Q_ATOMIC)
			return; /* DWARF 4 has no atomic type qualifier. */
		uleb(b, t->quals & Q_CONST ? AB_CONST : t->quals & Q_VOLATILE ? AB_VOLATILE : AB_RESTRICT);
		type_ref(w, t->unqual);
		return;
	}
	switch (t->kind) {
	case TY_VOID:
		uleb(b, AB_VOID);
		string(b, "void");
		break;
	case TY_POINTER:
		uleb(b, AB_POINTER);
		type_ref(w, t->base);
		uleb(b, t->size);
		break;
	case TY_ARRAY:
		uleb(b, AB_ARRAY);
		type_ref(w, t->base);
		if (!(t->flags & TF_VLA)) {
			uleb(b, AB_COUNT);
			uleb(b, t->count);
		}
		byte(b, 0);
		break;
	case TY_FUNCTION:
		uleb(b, AB_FUNCTYPE);
		type_ref(w, t->base);
		for (u32 i = 0; i < t->nparams; i++) {
			uleb(b, AB_FUNCPARAM);
			type_ref(w, ts->params[t->params + i]);
		}
		if (t->flags & TF_VARIADIC)
			uleb(b, AB_VARARGS);
		byte(b, 0);
		break;
	case TY_STRUCT: case TY_UNION: case TY_SLICE:
		if (!(t->flags & TF_COMPLETE)) {
			uleb(b, t->kind == TY_UNION ? AB_UNION_FWD : AB_INCOMPLETE);
			name(b, ts->source + t->name_offset, t->name_length);
			byte(b, 1);
			break;
		}
		uleb(b, t->kind == TY_UNION ? AB_UNION : AB_STRUCT);
		name(b, ts->source + t->name_offset, t->name_length);
		uleb(b, t->size);
		for (u32 i = 0; i < t->nmembers; i++) {
			const struct member *m = &ts->members[t->members + i];
			if (m->symbol == MEMBER_UNNAMED)
				continue;
			bool bitfield = m->flags & MF_BITFIELD;
			uleb(b, bitfield ? AB_BITFIELD : AB_MEMBER);
			if (m->symbol == MEMBER_SLICE_PTR || m->symbol == MEMBER_SLICE_LEN)
				string(b, m->symbol == MEMBER_SLICE_PTR ? "ptr" : "len");
			else
				name(b, ts->source + m->name_offset, m->name_length);
			type_ref(w, m->type);
			uleb(b, bitfield ? (u64)m->offset * 8 + m->bit_offset : m->offset);
			if (bitfield)
				uleb(b, m->bit_width);
		}
		byte(b, 0);
		break;
	default: {
		char buf[128];
		u32 encoding = t->kind == TY_BOOL ? 2 : type_is_float(ts, id) ? 4 :
			t->kind == TY_CHAR || t->kind == TY_SCHAR ? 6 : t->kind == TY_UCHAR ? 8 :
			type_is_signed(ts, id) ? 5 : 7;
		uleb(b, AB_BASE);
		string(b, type_name(ts, id, buf, sizeof(buf)));
		uleb(b, encoding);
		uleb(b, t->size);
		break;
	}
	}
}

static void line_header(struct writer *w)
{
	struct buffer *b = &w->line;
	fixed(b, 0, 4); /* unit length */
	fixed(b, 4, 2);
	fixed(b, 0, 4); /* header length */
	byte(b, 1); /* minimum instruction length */
	byte(b, 1); /* maximum operations per instruction */
	byte(b, 1); /* default is_stmt */
	byte(b, (u8)-5);
	byte(b, 14);
	byte(b, 13);
	static const u8 operands[] = { 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1 };
	put(b, operands, sizeof(operands));
	byte(b, 0); /* directory table */
	const struct diag *d = w->d->diag;
	w->file_indices = xcalloc(d->nfiles ? d->nfiles : 1, sizeof(*w->file_indices));
	u32 index = 0;
	for (u32 i = 0; i < (d->nfiles ? d->nfiles : 1); i++) {
		const char *path = d->nfiles ? d->files[i].name : d->filename;
		for (u32 j = 0; j < i; j++) {
			if (!strcmp(d->files[j].name, path)) {
				w->file_indices[i] = w->file_indices[j];
				break;
			}
		}
		if (w->file_indices[i])
			continue;
		w->file_indices[i] = ++index;
		string(b, path);
		byte(b, 0); /* directory index, time, length */
		byte(b, 0);
		byte(b, 0);
	}
	byte(b, 0);
	patch32(b, 6, b->n - 10);
}

static void advance_pc(struct buffer *b, u64 delta)
{
	if (delta) {
		byte(b, 2);
		uleb(b, delta);
	}
}

static void line_sequence(struct writer *w, const struct debug_function *f, u64 size)
{
	struct buffer *b = &w->line;
	struct source_location prev = { 1, 1, 0 };
	u64 pc = 0;
	byte(b, 0);
	byte(b, 9);
	byte(b, 2); /* DW_LNE_set_address */
	address(w, b, w->line_sec, f->symbol, 0);
	bool prologue = false;
	for (u32 i = 0; i <= f->nrows; i++) {
		const struct cg_debug_row *row = i ? &f->rows[i - 1] : NULL;
		u64 here = row ? row->pc : 0;
		if (here >= size)
			continue;
		struct source_location loc = diag_location(w->d->diag, row ? row->offset : f->name);
		loc.file = w->file_indices[loc.file];
		advance_pc(b, here - pc);
		if (loc.file != prev.file) {
			byte(b, 4);
			uleb(b, loc.file);
		}
		if (loc.column != prev.column) {
			byte(b, 5);
			uleb(b, loc.column);
		}
		if (loc.line != prev.line) {
			byte(b, 3);
			sleb(b, (i64)loc.line - prev.line);
		}
		if (row && !prologue) {
			byte(b, 10); /* DW_LNS_set_prologue_end */
			prologue = true;
		}
		byte(b, 1); /* DW_LNS_copy */
		prev = loc;
		pc = here;
	}
	advance_pc(b, size - pc);
	byte(b, 0);
	byte(b, 1);
	byte(b, 1); /* DW_LNE_end_sequence */
}

static void write_function(struct writer *w, const struct debug_function *f, u16 machine)
{
	const struct obj_symbol *sym = &w->obj->syms[f->symbol];
	struct buffer *b = &w->info;
	struct source_location loc = diag_location(w->d->diag, f->name);
	const struct type *ft = type_get(w->types, f->type);
	bool variadic = ft->flags & TF_VARIADIC;
	uleb(b, f->nvars || variadic ? AB_FN : AB_LEAF_FN);
	name(b, w->d->diag->source + f->name, f->length);
	string(b, sym->name);
	uleb(b, w->file_indices[loc.file]);
	uleb(b, loc.line);
	uleb(b, loc.column);
	type_ref(w, ft->base);
	byte(b, sym->bind == OBJ_GLOBAL);
	address(w, b, w->info_sec, f->symbol, 0);
	fixed(b, sym->size, 8);
	byte(b, 1);
	byte(b, machine == 243 ? 0x58 : 0x56); /* DW_OP_reg8 (s0) or DW_OP_reg6 (rbp) */
	for (u32 i = 0; i < f->nvars; i++) {
		const struct debug_local *v = &f->vars[i];
		loc = diag_location(w->d->diag, v->var.name);
		uleb(b, v->var.parameter ? AB_PARAM : AB_LOCAL);
		name(b, w->d->diag->source + v->var.name, v->var.length);
		type_ref(w, v->var.type);
		uleb(b, w->file_indices[loc.file]);
		uleb(b, loc.line);
		if (v->has_slot) {
			struct buffer expr = { 0 };
			byte(&expr, 0x91); /* DW_OP_fbreg */
			sleb(&expr, v->frame_offset);
			uleb(b, expr.n);
			put(b, expr.bytes, expr.n);
			free(expr.bytes);
		} else {
			byte(b, 0); /* optimized out */
		}
	}
	if (variadic)
		uleb(b, AB_VARARGS);
	if (f->nvars || variadic)
		byte(b, 0);
	address(w, &w->ranges, w->ranges_sec, f->symbol, 0);
	address(w, &w->ranges, w->ranges_sec, f->symbol, sym->size);
	line_sequence(w, f, sym->size);
}

static void write_global(struct writer *w, const struct debug_global *v)
{
	const struct obj_symbol *sym = &w->obj->syms[v->symbol];
	struct buffer *b = &w->info;
	struct source_location loc = diag_location(w->d->diag, v->name);
	uleb(b, AB_GLOBAL);
	name(b, w->d->diag->source + v->name, v->length);
	string(b, sym->name);
	type_ref(w, v->type);
	uleb(b, w->file_indices[loc.file]);
	uleb(b, loc.line);
	byte(b, sym->bind == OBJ_GLOBAL);
	if (v->tls) {
		byte(b, 10);
		byte(b, 0x0e); /* DW_OP_const8u */
		obj_reloc(w->obj, w->info_sec, b->n, v->symbol, w->tls_reloc, 0);
		fixed(b, 0, 8);
		byte(b, 0x9b); /* DW_OP_form_tls_address */
	} else {
		byte(b, 9);
		byte(b, 3); /* DW_OP_addr */
		address(w, b, w->info_sec, v->symbol, 0);
	}
}

/* .debug_frame is debug-only. Each target supplies the exact PCs where
 * its prologues and epilogues change the canonical frame address. */
enum {
	DW_CFA_ADVANCE1 = 2, DW_CFA_ADVANCE2 = 3, DW_CFA_ADVANCE4 = 4,
	DW_CFA_SAME_VALUE = 8, DW_CFA_REMEMBER = 10, DW_CFA_RESTORE_STATE = 11,
	DW_CFA_DEF_CFA = 12, DW_CFA_VAL_OFFSET = 20,
	DW_CFA_ADVANCE = 0x40, DW_CFA_OFFSET = 0x80, DW_CFA_RESTORE_REG = 0xc0,
};

static void frame_cfa(struct buffer *b, u8 reg, u32 offset)
{
	byte(b, DW_CFA_DEF_CFA);
	uleb(b, reg);
	uleb(b, offset);
}

static void finish_frame_entry(struct buffer *b, u32 start)
{
	while (b->n % 8)
		byte(b, 0); /* DW_CFA_nop */
	patch32(b, start, b->n - start - 4);
}

static void write_cie(struct buffer *b, bool rv)
{
	fixed(b, 0, 4);
	fixed(b, UINT32_MAX, 4); /* CIE identifier */
	byte(b, 4);
	byte(b, 0); /* augmentation string */
	byte(b, 8); /* address size */
	byte(b, 0); /* segment selector size */
	uleb(b, 1);
	sleb(b, -8);
	uleb(b, rv ? 1 : 16); /* return address register */
	u8 sp = rv ? 2 : 7;
	frame_cfa(b, sp, rv ? 0 : 8);
	byte(b, DW_CFA_VAL_OFFSET);
	uleb(b, sp);
	uleb(b, 0);
	if (!rv) {
		byte(b, DW_CFA_OFFSET | 16);
		uleb(b, 1);
	}
	static const u8 x86_saved[] = { 3, 6, 12, 13, 14, 15 };
	static const u8 rv_saved[] = { 1, 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
	const u8 *saved = rv ? rv_saved : x86_saved;
	for (u32 i = 0; i < (rv ? sizeof(rv_saved) : sizeof(x86_saved)); i++) {
		byte(b, DW_CFA_SAME_VALUE);
		uleb(b, saved[i]);
	}
	finish_frame_entry(b, 0);
}

static void write_fde(struct writer *w, const struct debug_function *f)
{
	if (!f->ncfi)
		return;
	struct buffer *b = &w->frame;
	u32 at = b->n;
	fixed(b, 0, 4);
	obj_reloc(w->obj, w->frame_sec, b->n, obj_section_symbol(w->obj, w->frame_sec), w->offset_reloc, 0);
	fixed(b, 0, 4); /* CIE section offset */
	address(w, b, w->frame_sec, f->symbol, 0);
	u64 size = w->obj->syms[f->symbol].size;
	fixed(b, size, 8);
	u64 pc = 0;
	for (u32 i = 0; i < f->ncfi; i++) {
		const struct cg_cfi_row *row = &f->cfi[i];
		if (row->pc >= size)
			break;
		u64 delta = row->pc - pc;
		if (delta && delta < 64)
			byte(b, DW_CFA_ADVANCE | (u8)delta);
		else if (delta) {
			u32 width = delta <= UINT8_MAX ? 1 : delta <= UINT16_MAX ? 2 : 4;
			byte(b, width == 1 ? DW_CFA_ADVANCE1 : width == 2 ? DW_CFA_ADVANCE2 : DW_CFA_ADVANCE4);
			fixed(b, delta, width);
		}
		pc = row->pc;
		switch (row->rule) {
		case CFI_CFA: frame_cfa(b, row->reg, (u32)row->offset); break;
		case CFI_SAVE: byte(b, DW_CFA_OFFSET | row->reg); uleb(b, (u32)(row->offset / -8)); break;
		case CFI_RESTORE: byte(b, DW_CFA_RESTORE_REG | row->reg); break;
		case CFI_REMEMBER: byte(b, DW_CFA_REMEMBER); break;
		case CFI_RESUME: byte(b, DW_CFA_RESTORE_STATE); break;
		}
	}
	finish_frame_entry(b, at);
}

bool dwarf_finish(struct dwarf *d, const struct types *types, struct obj *obj, u16 machine, u32 abs_reloc)
{
	struct writer w = { .d = d, .types = types, .obj = obj, .abs_reloc = abs_reloc,
		.offset_reloc = machine == 243 ? 1 : 10,
		/* On RV64, the linker resolves an absolute TLS symbol to its block offset. */
		.tls_reloc = machine == 243 ? abs_reloc : 17 };
	w.info_sec = obj_named_section(obj, ".debug_info", 0, false);
	w.line_sec = obj_named_section(obj, ".debug_line", 0, false);
	w.abbrev_sec = obj_named_section(obj, ".debug_abbrev", 0, false);
	w.ranges_sec = obj_named_section(obj, ".debug_ranges", 0, false);
	w.frame_sec = obj_named_section(obj, ".debug_frame", 0, false);
	if (w.info_sec == SEC_UNDEF || w.line_sec == SEC_UNDEF || w.abbrev_sec == SEC_UNDEF ||
	    w.ranges_sec == SEC_UNDEF || w.frame_sec == SEC_UNDEF)
		return false;

	w.marked = xcalloc(types->count, 1);
	w.type_offsets = xcalloc(types->count, sizeof(u32));
	for (u32 i = 0; i < d->nf; i++) {
		const struct debug_function *f = &d->functions[i];
		if (obj->syms[f->symbol].type != OBJ_FUNC || !obj->syms[f->symbol].size)
			continue;
		mark_type(&w, type_get(types, f->type)->base);
		for (u32 j = 0; j < f->nvars; j++)
			mark_type(&w, f->vars[j].var.type);
	}
	for (u32 i = 0; i < d->ng; i++)
		mark_type(&w, d->globals[i].type);

	struct buffer *b = &w.info;
	fixed(b, 0, 4);
	fixed(b, 4, 2);
	section_offset(&w, w.abbrev_sec);
	byte(b, 8); /* address size */
	uleb(b, AB_CU);
	string(b, "xcc");
	fixed(b, 0x0c, 2); /* DW_LANG_C99 */
	string(b, d->diag->filename);
	char *cwd = getcwd(NULL, 0);
	string(b, cwd ? cwd : "");
	free(cwd);
	section_offset(&w, w.line_sec);
	fixed(b, 0, 8); /* CU range list uses absolute addresses */
	section_offset(&w, w.ranges_sec);
	write_abbreviations(&w.abbrev);
	line_header(&w);
	write_cie(&w.frame, machine == 243);
	for (u32 i = 0; i < types->count; i++)
		if (w.marked[i])
			write_type(&w, i);
	for (u32 i = 0; i < d->nf; i++) {
		const struct debug_function *f = &d->functions[i];
		if (obj->syms[f->symbol].type == OBJ_FUNC && obj->syms[f->symbol].size) {
			write_function(&w, f, machine);
			write_fde(&w, f);
		}
	}
	for (u32 i = 0; i < d->ng; i++)
		write_global(&w, &d->globals[i]);
	byte(b, 0);
	fixed(&w.ranges, 0, 8);
	fixed(&w.ranges, 0, 8);
	for (u32 i = 0; i < w.nrefs; i++)
		patch32(b, w.refs[i].at, w.type_offsets[w.refs[i].type]);
	patch32(b, 0, b->n - 4);
	patch32(&w.line, 0, w.line.n - 4);
	obj_append(obj, w.info_sec, b->bytes, b->n, 1);
	obj_append(obj, w.line_sec, w.line.bytes, w.line.n, 1);
	obj_append(obj, w.abbrev_sec, w.abbrev.bytes, w.abbrev.n, 1);
	obj_append(obj, w.ranges_sec, w.ranges.bytes, w.ranges.n, 1);
	obj_append(obj, w.frame_sec, w.frame.bytes, w.frame.n, 8);
	free(w.type_offsets);
	free(w.file_indices);
	free(w.marked);
	free(w.refs);
	free(w.info.bytes);
	free(w.line.bytes);
	free(w.abbrev.bytes);
	free(w.ranges.bytes);
	free(w.frame.bytes);
	return true;
}

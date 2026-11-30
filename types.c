#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "types.h"
#include "mem.h"

static const struct {
	const char *name;
	u32 size;
} builtins[TY_BUILTIN_COUNT] = {
	[TY_VOID] = { "void", 0 },
	[TY_BOOL] = { "_Bool", 1 },
	[TY_CHAR] = { "char", 1 },
	[TY_SCHAR] = { "signed char", 1 },
	[TY_UCHAR] = { "unsigned char", 1 },
	[TY_SHORT] = { "short", 2 },
	[TY_USHORT] = { "unsigned short", 2 },
	[TY_INT] = { "int", 4 },
	[TY_UINT] = { "unsigned int", 4 },
	[TY_LONG] = { "long", 8 },
	[TY_ULONG] = { "unsigned long", 8 },
	[TY_LLONG] = { "long long", 8 },
	[TY_ULLONG] = { "unsigned long long", 8 },
	[TY_FLOAT] = { "float", 4 },
	[TY_DOUBLE] = { "double", 8 },
	[TY_LDOUBLE] = { "long double", 16 },
};

/* Fill the cached properties of a builtin or enum type from its kind. */
static void classify(struct types *ts, type_id id)
{
	struct type *t = &ts->t[id];
	enum type_kind k = t->kind == TY_ENUM ? (enum type_kind)ts->t[t->base].kind : (enum type_kind)t->kind;

	t->cls = 0;
	t->ir = (struct ctype) { IRT_NONE, 0 };
	if (t->kind == TY_POINTER) {
		t->cls = TC_POINTER;
		t->ir = (struct ctype) { IRT_INT, 64 };
		t->promoted = t->unqual;
		return;
	}
	if (t->kind == TY_ARRAY || type_is_record(ts, id) || t->kind == TY_FUNCTION) {
		t->promoted = t->unqual;
		return;
	}
	u32 size = t->kind == TY_ENUM ? ts->t[t->base].size : builtins[k].size;
	if (k >= TY_BOOL && k <= TY_ULLONG) {
		t->cls = TC_INTEGER;
		if (k == TY_CHAR || k == TY_SCHAR || k == TY_SHORT || k == TY_INT || k == TY_LONG || k == TY_LLONG)
			t->cls |= TC_SIGNED;
		t->ir = (struct ctype) { IRT_INT, (u8)(size * 8) };
	} else if (k >= TY_FLOAT && k <= TY_LDOUBLE) {
		t->cls = TC_FLOAT;
		/* long double: x87 extended precision (80 bits, 16 bytes in memory) */
		t->ir = (struct ctype) { IRT_FLOAT, k == TY_FLOAT ? 32 : k == TY_DOUBLE ? 64 : 80 };
	}
	/* Every integer type of rank below int fits in int in LP64. */
	t->promoted = (k >= TY_BOOL && k <= TY_USHORT) ? TY_INT : t->kind == TY_ENUM ? t->base : t->unqual;
}

static type_id push(struct types *ts, struct type t)
{
	if (ts->count == ts->cap) {
		ts->cap *= 2;
		ts->t = xrealloc(ts->t, ts->cap * sizeof(*ts->t));
	}
	ts->t[ts->count] = t;
	return ts->count++;
}

void types_init(struct types *ts, const char *source)
{
	ts->cap = 64;
	ts->count = 0;
	ts->t = xmalloc(ts->cap * sizeof(*ts->t));
	ts->paramcap = 64;
	ts->nparams = 0;
	ts->params = xmalloc(ts->paramcap * sizeof(*ts->params));
	ts->table_cap = 256;
	ts->table = xcalloc(ts->table_cap, sizeof(*ts->table));
	ts->membercap = 64;
	ts->nmembers = 0;
	ts->members = xmalloc(ts->membercap * sizeof(*ts->members));
	ts->source = source;
	ts->va_list_tag = 0;

	for (u32 k = 0; k < TY_BUILTIN_COUNT; k++) {
		u32 size = builtins[k].size;
		push(ts, (struct type) {
			.kind = (u8)k,
			.flags = k == TY_VOID ? 0 : TF_COMPLETE,
			.size = size,
			.align = size ? size : 1,
			.unqual = k,
		});
		classify(ts, k);
	}
}

void types_free(struct types *ts)
{
	free(ts->t);
	free(ts->params);
	free(ts->table);
	free(ts->members);
}

/* ---- interning of derived types ---- */

static u32 hash_type(const struct types *ts, const struct type *t, const type_id *params)
{
	u32 h = 2166136261u;
#define MIX(v) do { h ^= (u32)(v); h *= 16777619u; } while (0)
	MIX(t->kind);
	MIX(t->quals);
	/* A qualified type is what it qualifies and its qualifiers: nothing else (its flags change when the
	   struct or enum it qualifies is completed, after it was interned). */
	if (t->quals) {
		MIX(t->unqual);
		return h;
	}
	MIX(t->flags);
	/* Unqualified types are identified by their structure; qualified ones by what they qualify. */
	MIX(t->quals ? t->unqual : 0);
	MIX(t->base);
	MIX(t->nparams);
	MIX(t->count);
	for (u32 i = 0; i < t->nparams; i++)
		MIX(params[i]);
#undef MIX
	(void)ts;
	return h;
}

static bool same_type(const struct types *ts, type_id id, const struct type *t, const type_id *params)
{
	const struct type *u = &ts->t[id];
	if (t->quals)
		return u->kind == t->kind && u->quals == t->quals && u->unqual == t->unqual;
	if (u->kind != t->kind || u->quals != t->quals || u->flags != t->flags
			|| (t->quals && u->unqual != t->unqual) || u->base != t->base || u->nparams != t->nparams
			|| u->count != t->count)
		return false;
	return t->nparams == 0 || memcmp(ts->params + u->params, params, t->nparams * sizeof(*params)) == 0;
}

static void table_place(struct types *ts, type_id id)
{
	const struct type *t = &ts->t[id];
	u32 mask = ts->table_cap - 1;
	u32 i = hash_type(ts, t, ts->params + t->params) & mask;
	while (ts->table[i])
		i = (i + 1) & mask;
	ts->table[i] = id + 1;
}

/* Find or create a derived type (function types are their own unqualified type). */
static type_id intern(struct types *ts, struct type t, const type_id *params)
{
	u32 mask = ts->table_cap - 1;
	for (u32 i = hash_type(ts, &t, params) & mask; ts->table[i]; i = (i + 1) & mask)
		if (same_type(ts, ts->table[i] - 1, &t, params))
			return ts->table[i] - 1;

	if (t.nparams) {
		while (ts->nparams + t.nparams > ts->paramcap) {
			ts->paramcap *= 2;
			ts->params = xrealloc(ts->params, ts->paramcap * sizeof(*ts->params));
		}
		memcpy(ts->params + ts->nparams, params, t.nparams * sizeof(*params));
		t.params = ts->nparams;
		ts->nparams += t.nparams;
	}

	type_id id = push(ts, t);
	if (t.kind == TY_FUNCTION || t.unqual == UINT32_MAX) {
		ts->t[id].unqual = id;
		classify(ts, id);
	}

	if ((ts->count - TY_BUILTIN_COUNT) * 2 > ts->table_cap) {
		free(ts->table);
		ts->table_cap *= 2;
		ts->table = xcalloc(ts->table_cap, sizeof(*ts->table));
		for (type_id j = TY_BUILTIN_COUNT; j < ts->count; j++)
			if ((ts->t[j].kind != TY_ENUM && ts->t[j].kind != TY_STRUCT && ts->t[j].kind != TY_UNION)
					|| ts->t[j].quals)
				table_place(ts, j);
	} else {
		table_place(ts, id);
	}
	return id;
}

type_id type_qualified(struct types *ts, type_id id, u8 quals)
{
	const struct type *base = &ts->t[ts->t[id].unqual];
	quals |= ts->t[id].quals;
	if (!quals || base->kind == TY_FUNCTION)
		return base->unqual;
	if (base->kind == TY_ARRAY) {
		/* Qualifying an array type qualifies its elements (C11 6.7.3p9). */
		type_id elem = type_qualified(ts, base->base, quals);
		if (ts->t[id].flags & TF_VLA)
			return type_vla(ts, elem, ts->t[id].count, ts->t[id].nparams);
		return type_array(ts, elem, base->count, base->flags & TF_COMPLETE);
	}

	struct type t = *base;
	t.quals = quals;
	t.unqual = base->unqual;
	t.nparams = 0; /* only non-function types get qualified */
	return intern(ts, t, NULL); /* the cached properties are copied from the base */
}


type_id type_function(struct types *ts, type_id ret, u32 nparams, const type_id *params, u8 flags)
{
	struct type t = {
		.kind = TY_FUNCTION,
		.flags = flags | TF_COMPLETE,
		.size = 1,
		.align = 1,
		.base = ret,
		.nparams = nparams,
	};
	return intern(ts, t, params);
}

type_id type_enum(struct types *ts, u32 name_offset, u32 name_length)
{
	/* Enums are nominal: never interned. Incomplete until completed. */
	type_id id = push(ts, (struct type) {
		.kind = TY_ENUM,
		.size = 4,
		.align = 4,
		.base = TY_INT,
		.name_offset = name_offset,
		.name_length = name_length,
	});
	ts->t[id].unqual = id;
	classify(ts, id);
	return id;
}

void type_enum_complete(struct types *ts, type_id e, type_id underlying)
{
	struct type *t = &ts->t[e];
	t->flags |= TF_COMPLETE;
	t->base = underlying;
	t->size = ts->t[underlying].size;
	t->align = ts->t[underlying].align;
	/* Qualified versions made while the enum was incomplete share its properties. */
	for (type_id i = TY_BUILTIN_COUNT; i < ts->count; i++) {
		if (ts->t[i].unqual == e) {
			ts->t[i].flags |= TF_COMPLETE;
			ts->t[i].base = underlying;
			ts->t[i].size = t->size;
			ts->t[i].align = t->align;
			classify(ts, i);
			ts->t[i].promoted = underlying;
		}
	}
}

type_id type_pointer(struct types *ts, type_id pointee)
{
	struct type t = {
		.kind = TY_POINTER,
		.flags = TF_COMPLETE,
		.size = 8,
		.align = 8,
		.base = pointee,
		.unqual = UINT32_MAX,
	};
	return intern(ts, t, NULL);
}

type_id type_array(struct types *ts, type_id element, u32 count, bool complete)
{
	const struct type *e = &ts->t[element];
	u64 size = complete ? (u64)count * e->size : 0;
	struct type t = {
		.kind = TY_ARRAY,
		.flags = complete ? TF_COMPLETE : 0,
		.size = size > UINT32_MAX ? UINT32_MAX : (u32)size,
		.align = e->align,
		.base = element,
		.count = complete ? count : 0,
		.unqual = UINT32_MAX,
	};
	return intern(ts, t, NULL);
}

type_id type_vla(struct types *ts, type_id element, u32 index, u32 serial)
{
	/* Each variable length array type is distinct: never interned. */
	type_id id = push(ts, (struct type) {
		.kind = TY_ARRAY,
		.flags = TF_COMPLETE | TF_VLA,
		.align = ts->t[element].align,
		.base = element,
		.count = index,
		.nparams = serial,
	});
	ts->t[id].unqual = id;
	classify(ts, id);
	return id;
}

bool type_is_vm(const struct types *ts, type_id id)
{
	for (;;) {
		const struct type *t = &ts->t[id];
		if (t->flags & TF_VLA)
			return true;
		if (t->kind == TY_POINTER || t->kind == TY_ARRAY || t->kind == TY_FUNCTION)
			id = t->base;
		else
			return false;
	}
}

type_id type_struct(struct types *ts, bool is_union, u32 name_offset, u32 name_length)
{
	/* Nominal, like enums: never interned; incomplete until completed. */
	type_id id = push(ts, (struct type) {
		.kind = is_union ? TY_UNION : TY_STRUCT,
		.size = 0,
		.align = 1,
		.name_offset = name_offset,
		.name_length = name_length,
	});
	ts->t[id].unqual = id;
	classify(ts, id);
	return id;
}

bool type_struct_complete(struct types *ts, type_id s, const struct member *members, u32 n)
{
	bool is_union = ts->t[s].kind == TY_UNION;
	u64 bitpos = 0, size = 0; /* struct: next free bit */
	u32 align = 1;

	while (ts->nmembers + n > ts->membercap) {
		ts->membercap *= 2;
		ts->members = xrealloc(ts->members, ts->membercap * sizeof(*ts->members));
	}
	u32 first = ts->nmembers;
	for (u32 i = 0; i < n; i++) {
		const struct type *m = &ts->t[members[i].type];
		u32 a = m->align ? m->align : 1;
		if (members[i].align > a)
			a = members[i].align;
		struct member mb = members[i];
		if (mb.flags & MF_BITFIELD) {
			/*
			 * The System V rules (as GCC lays them out): a bit-field goes at the
			 * next free bit unless it would straddle a boundary of its type's
			 * size; a zero-width one skips to such a boundary; unnamed ones do
			 * not affect the alignment of the structure.
			 */
			u64 unit = (u64)(m->size ? m->size : 1) * 8;
			u64 at = is_union ? 0 : bitpos;
			if (mb.bit_width == 0 || at / unit != (at + mb.bit_width - 1) / unit)
				at = (at + unit - 1) / unit * unit;
			mb.offset = (u32)(at / unit * unit / 8);
			mb.bit_offset = (u8)(at % unit);
			at += mb.bit_width;
			if (!is_union)
				bitpos = at;
			if ((at + 7) / 8 > size)
				size = (at + 7) / 8;
			if (mb.symbol != MEMBER_UNNAMED && a > align)
				align = a;
			ts->members[ts->nmembers++] = mb;
			continue;
		}
		u64 offset = is_union ? 0 : ((bitpos + 7) / 8 + a - 1) / a * a;
		mb.offset = (u32)offset;
		if (!is_union)
			bitpos = (offset + m->size) * 8; /* a flexible array member adds nothing */
		if (offset + m->size > size)
			size = offset + m->size;
		if (a > align)
			align = a;
		ts->members[ts->nmembers++] = mb;
	}
	size = (size + align - 1) / align * align;

	struct type *t = &ts->t[s];
	t->members = first;
	t->nmembers = n;
	t->align = align;
	t->size = size > UINT32_MAX ? UINT32_MAX : (u32)size;
	t->flags |= TF_COMPLETE;
	/* Qualified versions made while it was incomplete share the layout. */
	for (type_id i = TY_BUILTIN_COUNT; i < ts->count; i++) {
		if (i != s && ts->t[i].unqual == s) {
			ts->t[i].members = first;
			ts->t[i].nmembers = n;
			ts->t[i].align = align;
			ts->t[i].size = t->size;
			ts->t[i].flags |= TF_COMPLETE;
		}
	}
	return size <= UINT32_MAX;
}

type_id type_slice(struct types *ts, type_id element)
{
	type_id id = intern(ts, (struct type) {
		.kind = TY_SLICE, .flags = TF_COMPLETE, .unqual = UINT32_MAX,
		.base = element, .size = 16, .align = 8,
	}, NULL);
	if (!ts->t[id].nmembers) {
		struct member members[] = {
			{ .symbol = MEMBER_SLICE_PTR, .type = type_pointer(ts, element) },
			{ .symbol = MEMBER_SLICE_LEN, .type = TY_ULONG },
		};
		type_struct_complete(ts, id, members, 2);
	}
	return id;
}

const struct member *type_member(const struct types *ts, type_id s, u32 symbol, u32 *offset)
{
	const struct type *t = &ts->t[ts->t[s].unqual];
	for (u32 i = 0; i < t->nmembers; i++) {
		const struct member *m = &ts->members[t->members + i];
		if (m->symbol == symbol) {
			*offset = m->offset;
			return m;
		}
		if (m->symbol == MEMBER_ANONYMOUS) {
			/* An anonymous struct/union: its members belong to the enclosing one. */
			u32 inner;
			const struct member *found = type_member(ts, m->type, symbol, &inner);
			if (found) {
				*offset = m->offset + inner;
				return found;
			}
		}
	}
	return NULL;
}

/* ---- classification ---- */

static enum type_kind real_kind(const struct types *ts, type_id id)
{
	const struct type *t = &ts->t[id];
	return t->kind == TY_ENUM ? (enum type_kind)ts->t[t->base].kind : (enum type_kind)t->kind;
}







/* Integer conversion rank (C11 6.3.1.1p1). */
static int rank(enum type_kind k)
{
	switch (k) {
	case TY_BOOL: return 0;
	case TY_CHAR: case TY_SCHAR: case TY_UCHAR: return 1;
	case TY_SHORT: case TY_USHORT: return 2;
	case TY_INT: case TY_UINT: return 3;
	case TY_LONG: case TY_ULONG: return 4;
	default: return 5; /* long long */
	}
}


static type_id make_unsigned(enum type_kind k)
{
	switch (k) {
	case TY_INT: return TY_UINT;
	case TY_LONG: return TY_ULONG;
	case TY_LLONG: return TY_ULLONG;
	default: return k;
	}
}

type_id type_usual_arith(const struct types *ts, type_id a, type_id b)
{
	/* Common case: both integer operands promote to the same type. */
	type_id pa = ts->t[a].promoted;
	if (pa == ts->t[b].promoted && (ts->t[a].cls & ts->t[b].cls & TC_INTEGER))
		return pa;

	enum type_kind ka = real_kind(ts, a), kb = real_kind(ts, b);

	if (ka == TY_LDOUBLE || kb == TY_LDOUBLE) return TY_LDOUBLE;
	if (ka == TY_DOUBLE || kb == TY_DOUBLE) return TY_DOUBLE;
	if (ka == TY_FLOAT || kb == TY_FLOAT) return TY_FLOAT;

	a = type_promote(ts, a);
	b = type_promote(ts, b);
	ka = (enum type_kind)ts->t[a].kind;
	kb = (enum type_kind)ts->t[b].kind;
	if (ka == kb)
		return a;

	bool sa = type_is_signed(ts, a), sb = type_is_signed(ts, b);
	if (sa == sb)
		return rank(ka) >= rank(kb) ? a : b;

	type_id u = sa ? b : a, s = sa ? a : b;
	enum type_kind ku = (enum type_kind)ts->t[u].kind, ks = (enum type_kind)ts->t[s].kind;
	if (rank(ku) >= rank(ks))
		return u;
	if (ts->t[s].size > ts->t[u].size)
		return s; /* the signed type can represent all values of the unsigned one */
	return make_unsigned(ks);
}

bool type_compatible(const struct types *ts, type_id a, type_id b)
{
	if (a == b)
		return true;
	const struct type *ta = &ts->t[a], *tb = &ts->t[b];
	if (ta->quals != tb->quals)
		return false;
	/* An enum is compatible with its underlying type (C11 6.7.2.2p4). */
	if (ta->kind == TY_ENUM && !tb->quals && ta->base == b)
		return true;
	if (tb->kind == TY_ENUM && !ta->quals && tb->base == a)
		return true;
	if (ta->kind != tb->kind)
		return false;
	if (ta->kind == TY_POINTER)
		return type_compatible(ts, ta->base, tb->base);
	if (ta->kind == TY_ARRAY)
		return type_compatible(ts, ta->base, tb->base)
			&& (!(ta->flags & TF_COMPLETE) || !(tb->flags & TF_COMPLETE) || (ta->flags & TF_VLA)
			    || (tb->flags & TF_VLA) || ta->count == tb->count);
	if (ta->kind != TY_FUNCTION)
		return false; /* distinct nominal types (enum, struct, union) */
	if (!type_compatible(ts, ta->base, tb->base))
		return false;
	/* A non-prototype declaration `int f()` is compatible with any prototype. */
	if (!(ta->flags & TF_PROTOTYPED) || !(tb->flags & TF_PROTOTYPED))
		return true;
	if (ta->nparams != tb->nparams || (ta->flags & TF_VARIADIC) != (tb->flags & TF_VARIADIC))
		return false;
	for (u32 i = 0; i < ta->nparams; i++) {
		/* Top-level qualifiers of parameters are ignored (C11 6.7.6.3p15). */
		type_id pa = ts->t[ts->params[ta->params + i]].unqual;
		type_id pb = ts->t[ts->params[tb->params + i]].unqual;
		if (!type_compatible(ts, pa, pb))
			return false;
	}
	return true;
}


/* ---- names ---- */

struct sbuf {
	char *buf;
	usize size, len;
};

static void put(struct sbuf *s, const char *str, usize n)
{
	for (usize i = 0; i < n && s->len + 1 < s->size; i++)
		s->buf[s->len++] = str[i];
	s->buf[s->len] = '\0';
}

static void puts_(struct sbuf *s, const char *str)
{
	put(s, str, strlen(str));
}

static const char *quals_text(u8 quals)
{
	static const char *const text[16] = {
		"", "const", "volatile", "const volatile", "restrict", "const restrict",
		"volatile restrict", "const volatile restrict",
		"_Atomic", "const _Atomic", "volatile _Atomic", "const volatile _Atomic",
		"restrict _Atomic", "const restrict _Atomic", "volatile restrict _Atomic", "const volatile restrict _Atomic",
	};
	return text[quals & 15];
}

/*
 * Spell type `id` around the declarator text `inner`, in C declarator
 * syntax as clang prints it: "int *", "const char *", "int (*)[10]",
 * "int (*)(int)".
 */
static void spell(const struct types *ts, type_id id, const char *inner, struct sbuf *s)
{
	const struct type *t = &ts->t[id];
	char buf[512];

	switch (t->kind) {
	case TY_POINTER: {
		const struct type *b = &ts->t[t->base];
		bool paren = b->kind == TY_ARRAY || b->kind == TY_FUNCTION;
		const char *q = quals_text(t->quals);
		snprintf(buf, sizeof(buf), "%s*%s%s%s%s", paren ? "(" : "", q, *q && *inner ? " " : "", inner,
			 paren ? ")" : "");
		spell(ts, t->base, buf, s);
		return;
	}
	case TY_ARRAY:
		if (t->flags & TF_VLA)
			snprintf(buf, sizeof(buf), "%s[*]", inner);
		else if (t->flags & TF_COMPLETE)
			snprintf(buf, sizeof(buf), "%s[%u]", inner, t->count);
		else
			snprintf(buf, sizeof(buf), "%s[]", inner);
		spell(ts, t->base, buf, s);
		return;
	case TY_FUNCTION: {
		struct sbuf p = { buf, sizeof(buf), 0 };
		buf[0] = '\0';
		put(&p, inner, strlen(inner));
		puts_(&p, "(");
		for (u32 i = 0; i < t->nparams; i++) {
			if (i)
				puts_(&p, ", ");
			char pbuf[256];
			struct sbuf ps = { pbuf, sizeof(pbuf), 0 };
			pbuf[0] = '\0';
			spell(ts, ts->params[t->params + i], "", &ps);
			puts_(&p, pbuf);
		}
		if (t->flags & TF_VARIADIC)
			puts_(&p, t->nparams ? ", ..." : "...");
		else if (!t->nparams && (t->flags & TF_PROTOTYPED))
			puts_(&p, "void");
		puts_(&p, ")");
		spell(ts, t->base, buf, s);
		return;
	}
	default:
		break;
	}

	if (t->quals) {
		puts_(s, quals_text(t->quals));
		puts_(s, " ");
	}
	switch (t->kind) {
	case TY_SLICE:
		puts_(s, "[](");
		spell(ts, t->base, "", s);
		puts_(s, ")");
		break;
	case TY_ENUM:
	case TY_STRUCT:
	case TY_UNION:
		puts_(s, t->kind == TY_ENUM ? "enum " : t->kind == TY_STRUCT ? "struct " : "union ");
		if (t->unqual == ts->va_list_tag && ts->va_list_tag)
			puts_(s, "__va_list_tag");
		else if (t->name_length)
			put(s, ts->source + t->name_offset, t->name_length);
		else
			puts_(s, "(anonymous)");
		break;
	default:
		puts_(s, builtins[t->kind].name);
	}
	if (*inner) {
		puts_(s, " ");
		puts_(s, inner);
	}
}

const char *type_name(const struct types *ts, type_id id, char *buf, usize size)
{
	struct sbuf s = { buf, size, 0 };
	buf[0] = '\0';
	spell(ts, id, "", &s);
	return buf;
}

/*
 * __builtin_va_list, as on x86-64 System V: `struct __va_list_tag {
 * unsigned gp_offset, fp_offset; void *overflow_arg_area, *reg_save_area; }[1]`.
 */
type_id type_va_list(struct types *ts)
{
	if (!ts->va_list_tag) {
		type_id tag = type_struct(ts, false, 0, 0);
		type_id vp = type_pointer(ts, TY_VOID);
		struct member m[4] = {
			{ .symbol = MEMBER_UNNAMED, .type = TY_UINT },
			{ .symbol = MEMBER_UNNAMED, .type = TY_UINT },
			{ .symbol = MEMBER_UNNAMED, .type = vp },
			{ .symbol = MEMBER_UNNAMED, .type = vp },
		};
		type_struct_complete(ts, tag, m, 4);
		ts->va_list_tag = tag;
	}
	return type_array(ts, ts->va_list_tag, 1, true);
}

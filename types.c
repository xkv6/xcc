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
	u32 size = t->kind == TY_ENUM ? ts->t[t->base].size : builtins[k].size;

	t->cls = 0;
	t->ir = (struct ctype) { IRT_NONE, 0 };
	if (k >= TY_BOOL && k <= TY_ULLONG) {
		t->cls = TC_INTEGER;
		if (k == TY_CHAR || k == TY_SCHAR || k == TY_SHORT || k == TY_INT || k == TY_LONG || k == TY_LLONG)
			t->cls |= TC_SIGNED;
		t->ir = (struct ctype) { IRT_INT, (u8)(size * 8) };
	} else if (k >= TY_FLOAT && k <= TY_LDOUBLE) {
		t->cls = TC_FLOAT;
		/* long double is computed as double (64-bit); its size and alignment follow the ABI. */
		t->ir = (struct ctype) { IRT_FLOAT, k == TY_FLOAT ? 32 : 64 };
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
	ts->source = source;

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
}

/* ---- interning of derived types ---- */

static u32 hash_type(const struct types *ts, const struct type *t, const type_id *params)
{
	u32 h = 2166136261u;
#define MIX(v) do { h ^= (u32)(v); h *= 16777619u; } while (0)
	MIX(t->kind);
	MIX(t->quals);
	MIX(t->flags);
	MIX(t->kind == TY_FUNCTION ? 0 : t->unqual); /* functions are their own unqualified type */
	MIX(t->base);
	MIX(t->nparams);
	for (u32 i = 0; i < t->nparams; i++)
		MIX(params[i]);
#undef MIX
	(void)ts;
	return h;
}

static bool same_type(const struct types *ts, type_id id, const struct type *t, const type_id *params)
{
	const struct type *u = &ts->t[id];
	if (u->kind != t->kind || u->quals != t->quals || u->flags != t->flags
			|| (t->kind != TY_FUNCTION && u->unqual != t->unqual) || u->base != t->base || u->nparams != t->nparams)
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
	if (t.kind == TY_FUNCTION) {
		ts->t[id].unqual = id;
		ts->t[id].promoted = id;
		ts->t[id].cls = 0;
		ts->t[id].ir = (struct ctype) { IRT_NONE, 0 };
	}

	if ((ts->count - TY_BUILTIN_COUNT) * 2 > ts->table_cap) {
		free(ts->table);
		ts->table_cap *= 2;
		ts->table = xcalloc(ts->table_cap, sizeof(*ts->table));
		for (type_id j = TY_BUILTIN_COUNT; j < ts->count; j++)
			if (ts->t[j].kind != TY_ENUM || ts->t[j].quals)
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
	if (ta->kind != TY_FUNCTION || tb->kind != TY_FUNCTION)
		return false;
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

static void name_into(const struct types *ts, type_id id, struct sbuf *s)
{
	const struct type *t = &ts->t[id];

	if (t->quals & Q_CONST) puts_(s, "const ");
	if (t->quals & Q_VOLATILE) puts_(s, "volatile ");
	if (t->quals & Q_RESTRICT) puts_(s, "restrict ");

	switch (t->kind) {
	case TY_ENUM:
		puts_(s, "enum ");
		if (t->name_length)
			put(s, ts->source + t->name_offset, t->name_length);
		else
			puts_(s, "(anonymous)");
		break;
	case TY_FUNCTION:
		name_into(ts, t->base, s);
		puts_(s, " (");
		for (u32 i = 0; i < t->nparams; i++) {
			if (i)
				puts_(s, ", ");
			name_into(ts, ts->params[t->params + i], s);
		}
		if (t->flags & TF_VARIADIC)
			puts_(s, t->nparams ? ", ..." : "...");
		else if (!t->nparams && (t->flags & TF_PROTOTYPED))
			puts_(s, "void");
		puts_(s, ")");
		break;
	default:
		puts_(s, builtins[t->kind].name);
	}
}

const char *type_name(const struct types *ts, type_id id, char *buf, usize size)
{
	struct sbuf s = { buf, size, 0 };
	buf[0] = '\0';
	name_into(ts, id, &s);
	return buf;
}

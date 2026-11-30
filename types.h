#ifndef TYPES_H
#define TYPES_H

#include "utils.h"
#include "ir.h"

/*
 * C types (LP64 data model: char 8, short 16, int 32, long 64,
 * long long 64 bits; plain char is signed).
 *
 * Types are referenced by a 32-bit `type_id`. The unqualified
 * builtin types have fixed ids equal to their kind; qualified and
 * function types are interned (structurally identical types share
 * one id, so type equality is an integer comparison); enums are
 * nominal (each definition is a distinct type).
 */
typedef u32 type_id;

enum type_kind {
	TY_VOID,
	TY_BOOL,
	TY_CHAR,
	TY_SCHAR,
	TY_UCHAR,
	TY_SHORT,
	TY_USHORT,
	TY_INT,
	TY_UINT,
	TY_LONG,
	TY_ULONG,
	TY_LLONG,
	TY_ULLONG,
	TY_FLOAT,
	TY_DOUBLE,
	TY_LDOUBLE,
	TY_BUILTIN_COUNT,
	TY_ENUM = TY_BUILTIN_COUNT,
	TY_FUNCTION,
	TY_POINTER,
	TY_ARRAY,
	TY_STRUCT,
	TY_UNION,
	TY_SLICE,
};

enum {
	Q_CONST = 1,
	Q_VOLATILE = 2,
	Q_RESTRICT = 4,
	Q_ATOMIC = 8,
};

enum {
	TF_COMPLETE = 1,
	TF_VARIADIC = 2,
	TF_PROTOTYPED = 4,
	TF_VLA = 8,        /* variable length array: size known at run time (`count` indexes the parser's sizes) */
};

/* Classification bits, precomputed per type so that queries are a load. */
enum {
	TC_INTEGER = 1, /* incl. _Bool, char and enums */
	TC_FLOAT = 2,
	TC_SIGNED = 4,
	TC_POINTER = 8,
};

/* A struct or union member. */
struct member {
	u32 symbol;       /* interned name, MEMBER_ANONYMOUS or MEMBER_UNNAMED */
	u32 name_offset, name_length;
	type_id type;
	u32 offset;       /* bit-fields: of the storage unit (a `type`-sized object holding the bits) */
	u16 align;        /* _Alignas: requested alignment (0: natural) */
	u8 bit_offset;    /* bit-fields: first bit in the unit (from the least significant) */
	u8 bit_width;     /* bit-fields: width (MEMBER_BITFIELD set) */
	u8 flags;
};

/* `struct member.symbol` of an anonymous struct/union member (whose members are found through it). */
#define MEMBER_ANONYMOUS UINT32_MAX
/* `struct member.symbol` of an unnamed bit-field (padding: never found, never initialized). */
#define MEMBER_UNNAMED (UINT32_MAX - 1)
#define MEMBER_SLICE_PTR (UINT32_MAX - 2)
#define MEMBER_SLICE_LEN (UINT32_MAX - 3)

enum {
	MF_BITFIELD = 1,
};

struct type {
	u8 kind;
	u8 quals;
	u8 flags;
	u32 size;
	u32 align;
	type_id unqual;   /* the unqualified version (itself if unqualified) */
	type_id base;     /* function: return type; enum: underlying type; pointer: pointee; array: element */
	u32 nparams;      /* function; VLA: serial of its length */
	u32 params;       /* function: index of the parameter types in `types.params` */
	u32 count;        /* array: number of elements (0 and !TF_COMPLETE if unknown) */
	u32 members;      /* struct/union: index of the first member in `types.members` */
	u32 nmembers;
	u32 name_offset;  /* enum/struct/union: tag name in the source (length 0 if anonymous) */
	u32 name_length;
	/* Cached properties (same for all qualified versions of a type): */
	u8 cls;           /* TC_* */
	struct ctype ir;  /* machine representation */
	type_id promoted; /* after the integer promotions, unqualified */
};

struct types {
	struct type *t;
	u32 count, cap;
	type_id *params;
	u32 nparams, paramcap;
	u32 *table; /* interning hash table: id + 1, 0 = empty */
	u32 table_cap;
	struct member *members;
	u32 nmembers, membercap;
	const char *source; /* for enum tag names */
	type_id va_list_tag; /* struct __va_list_tag, once created (0: not yet) */
};

void types_init(struct types *ts, const char *source);
void types_free(struct types *ts);

static inline const struct type *type_get(const struct types *ts, type_id id)
{
	return &ts->t[id];
}

static inline enum type_kind type_kind(const struct types *ts, type_id id)
{
	return (enum type_kind)ts->t[id].kind;
}

type_id type_qualified(struct types *ts, type_id id, u8 quals);
static inline type_id type_unqualified(const struct types *ts, type_id id)
{
	return ts->t[id].unqual;
}
type_id type_function(struct types *ts, type_id ret, u32 nparams, const type_id *params, u8 flags);
type_id type_enum(struct types *ts, u32 name_offset, u32 name_length);
void type_enum_complete(struct types *ts, type_id e, type_id underlying);
type_id type_pointer(struct types *ts, type_id pointee);
type_id type_slice(struct types *ts, type_id element);
/* `count` is ignored when !complete (`int a[]`). */
type_id type_array(struct types *ts, type_id element, u32 count, bool complete);
/* A variable length array of `element` (always a new type); `index`/`serial` identify its run-time length. */
type_id type_vla(struct types *ts, type_id element, u32 index, u32 serial);
/* Variably modified: a VLA, or derived from one (C11 6.7.6p3). */
bool type_is_vm(const struct types *ts, type_id id);
type_id type_struct(struct types *ts, bool is_union, u32 name_offset, u32 name_length);
/* Lay out the members (offsets are computed here). False if the type is too large. */
bool type_struct_complete(struct types *ts, type_id s, const struct member *members, u32 n);
/*
 * Find member `symbol` of struct/union `s` (searching anonymous members too).
 * Returns the member, with its total byte offset in *offset, or NULL.
 */
const struct member *type_member(const struct types *ts, type_id s, u32 symbol, u32 *offset);
/* __builtin_va_list: an array of one target-specific `struct __va_list_tag`. */
type_id type_va_list(struct types *ts);

static inline bool type_is_integer(const struct types *ts, type_id id)
{
	return ts->t[id].cls & TC_INTEGER;
}

static inline bool type_is_float(const struct types *ts, type_id id)
{
	return ts->t[id].cls & TC_FLOAT;
}

static inline bool type_is_arith(const struct types *ts, type_id id)
{
	return ts->t[id].cls & (TC_INTEGER | TC_FLOAT);
}

static inline bool type_is_pointer(const struct types *ts, type_id id)
{
	return ts->t[id].cls & TC_POINTER;
}

static inline bool type_is_scalar(const struct types *ts, type_id id)
{
	return ts->t[id].cls & (TC_INTEGER | TC_FLOAT | TC_POINTER);
}

static inline bool type_is_record(const struct types *ts, type_id id)
{
	return ts->t[id].kind == TY_STRUCT || ts->t[id].kind == TY_UNION || ts->t[id].kind == TY_SLICE;
}

static inline bool type_is_array(const struct types *ts, type_id id)
{
	return ts->t[id].kind == TY_ARRAY;
}

/* Pointee of a pointer, element of an array. */
static inline type_id type_base(const struct types *ts, type_id id)
{
	return ts->t[id].base;
}

/* Integer types only. */
static inline bool type_is_signed(const struct types *ts, type_id id)
{
	return ts->t[id].cls & TC_SIGNED;
}

static inline bool type_is_complete(const struct types *ts, type_id id)
{
	return ts->t[id].flags & TF_COMPLETE;
}

/* Integer promotions (C11 6.3.1.1p2); other types are returned unchanged (unqualified). */
static inline type_id type_promote(const struct types *ts, type_id id)
{
	return ts->t[id].promoted;
}

/* Usual arithmetic conversions (C11 6.3.1.8): the common real type. */
type_id type_usual_arith(const struct types *ts, type_id a, type_id b);
/* Compatible types (C11 6.2.7), ignoring nothing: qualifiers must match. */
bool type_compatible(const struct types *ts, type_id a, type_id b);

/* Machine representation in the IR. */
static inline struct ctype type_ir(const struct types *ts, type_id id)
{
	return ts->t[id].ir;
}

/* Whether `t` is void, possibly qualified. */
static inline bool type_is_void(const struct types *ts, type_id id)
{
	return ts->t[id].kind == TY_VOID;
}

/* Human-readable spelling for diagnostics, e.g. "const unsigned long", "int (*)[4]". */
const char *type_name(const struct types *ts, type_id id, char *buf, usize size);

#endif

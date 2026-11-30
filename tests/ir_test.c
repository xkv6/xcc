/*
 * Unit tests for the IR: value numbering, algebraic simplification,
 * dead-node collection. Builds graphs directly through the
 * constructors, using Param nodes as opaque (non-constant) values.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ir.h"

static int failures;
static int checks;

#define CHECK(cond) \
	do { \
		checks++; \
		if (!(cond)) { \
			failures++; \
			fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
		} \
	} while (0)

static struct ir ir;
static ir_ref start, x, y;

static void setup(void)
{
	ir_init(&ir);
	start = ir_start(&ir);
	x = ir_param(&ir, IR_I64, 0);
	y = ir_param(&ir, IR_I64, 1);
	/* Params are unused until a test uses them; pin them so they stay alive. */
	ir_keep(&ir, x);
	ir_keep(&ir, y);
}

/* Discard an unanchored result (and whatever only it was using). */
static void drop(ir_ref r)
{
	ir_kill_if_unused(&ir, r);
}

static u8 op(ir_ref r) { return ir_node(&ir, r)->op; }
static i64 value(ir_ref r) { return ir_node(&ir, r)->u.value; }
static bool is_const(ir_ref r, i64 v) { return op(r) == NODE_CONST && value(r) == v; }
static bool is_node(ir_ref r, u8 o, ir_ref a, ir_ref b)
{
	return op(r) == o && ir_in(&ir, r, 0) == a && (b == IR_NONE || ir_in(&ir, r, 1) == b);
}

/* Anchor a result with a Return and check that nothing else is alive. */
static void expect_live_at(int line, ir_ref result, u32 expected)
{
	ir_return(&ir, start, ir_initial_memory(&ir), result);
	CHECK(ir.live == expected);
	if (ir.live != expected)
		fprintf(stderr, "  line %d: live = %" PRIu32 ", expected %" PRIu32 "\n", line, ir.live, expected);
	ir_free(&ir);
}

#define expect_live(r, n) expect_live_at(__LINE__, (r), (n))

static ir_ref c(i64 v) { return ir_const(&ir, IR_I64, v); }
static ir_ref add(ir_ref a, ir_ref b) { return ir_binary(&ir, NODE_ADD, a, b); }
static ir_ref sub(ir_ref a, ir_ref b) { return ir_binary(&ir, NODE_SUB, a, b); }
static ir_ref mul(ir_ref a, ir_ref b) { return ir_binary(&ir, NODE_MUL, a, b); }
static ir_ref dvd(ir_ref a, ir_ref b) { return ir_binary(&ir, NODE_SDIV, a, b); }
static ir_ref neg(ir_ref a) { return ir_unary(&ir, NODE_NEG, IR_I64, a); }

/* Start, Stop, initial memory, x, y and Return are always alive. */
#define BASE 6

static void test_gvn(void)
{
	setup();
	ir_ref k = c(7);
	CHECK(c(7) == k);
	drop(k);
	CHECK(ir_param(&ir, IR_I64, 0) == x);
	ir_ref s = add(x, y);
	CHECK(add(y, x) == s);           /* commutative canonical order */
	ir_ref d1 = sub(x, y), d2 = sub(y, x);
	CHECK(d1 != d2);                 /* SUB is not commutative */
	drop(d1);
	drop(d2);
	ir_ref m = mul(x, y);
	CHECK(mul(y, x) == m);
	drop(m);
	expect_live(s, BASE + 1);

	setup();
	ir_ref a = sub(add(x, y), add(y, x)); /* same node twice => x - x */
	CHECK(is_const(a, 0));
	expect_live(a, BASE + 1);
}

static void test_folding(void)
{
	setup();
	ir_ref r = mul(c(4), c(5));
	r = add(c(3), r);
	CHECK(is_const(r, 23));
	expect_live(r, BASE + 1);

	setup();
	CHECK(is_const(r = neg(c(5)), -5)); drop(r);
	CHECK(is_const(r = dvd(c(-7), c(2)), -3)); drop(r);                /* C truncates */
	CHECK(is_const(r = dvd(c(INT64_MIN), c(-1)), INT64_MIN)); drop(r); /* wraps, no UB */
	CHECK(is_const(r = add(c(INT64_MAX), c(1)), INT64_MIN)); drop(r);
	r = dvd(c(1), c(0)); /* never folded */
	CHECK(op(r) == NODE_SDIV);
	expect_live(r, BASE + 3);
}

/* long double constants: interned 80-bit values, folded at full precision. */
static void test_long_double(void)
{
	struct ctype f80 = { IRT_FLOAT, 80 }, f64 = { IRT_FLOAT, 64 }, i64t = { IRT_INT, 64 };
	i64 one = ir_float_bits(f80, 1.0L), three = ir_float_bits(f80, 3.0L), q, r, back;
	CHECK(ir_float_bits(f80, 0.0L) == 0);                 /* +0.0 is index 0, like all-zero bits */
	CHECK(ir_float_bits(f80, -0.0L) != 0);
	CHECK(ir_float_bits(f80, 1.0L) == one);               /* interned */
	CHECK(ir_fold(NODE_FDIV, f80, f80, one, three, &q));
	CHECK(ir_float_value(f80, q) == 1.0L / 3.0L);         /* not the double quotient */
	CHECK(ir_float_value(f80, q) != (long double)(1.0 / 3.0));
	CHECK(ir_fold(NODE_FPTRUNC, f80, f64, q, 0, &r));
	CHECK(ir_bits_double(r) == 1.0 / 3.0);
	CHECK(ir_fold(NODE_FPEXT, f64, f80, r, 0, &back));
	CHECK(ir_float_value(f80, back) == (long double)(1.0 / 3.0));
	CHECK(ir_fold(NODE_SITOFP, i64t, f80, INT64_MAX, 0, &r));
	CHECK(ir_float_value(f80, r) == (long double)INT64_MAX); /* exact: 64-bit mantissa */
	CHECK(ir_fold(NODE_FPTOSI, f80, i64t, r, 0, &back) && back == INT64_MAX); /* and back */
	CHECK(ir_fold(NODE_FPTOSI, f80, i64t, ir_float_bits(f80, 0x1p63L), 0, &back) == false); /* 2^63: out of range */
	CHECK(ir_fold(NODE_FLT, f80, (struct ctype){ IRT_INT, 32 }, one, three, &r) && r == 1);
	u8 bytes[10];
	ir_float_bytes(f80, one, bytes);
	CHECK(bytes[7] == 0x80 && bytes[8] == 0xff && bytes[9] == 0x3f); /* the x87 layout of 1.0 */

	/* Divisions that may trap are not merged by value numbering (code motion could run one early). */
	setup();
	ir_ref d1 = dvd(x, y);
	ir_keep(&ir, d1);
	ir_ref d2 = dvd(x, y);
	CHECK(d1 != d2);
	ir_ref k1 = dvd(x, c(3));
	ir_keep(&ir, k1);
	CHECK(dvd(x, c(3)) == k1);
	ir_unkeep(&ir, k1);
	drop(k1);
	drop(d2);
	ir_unkeep(&ir, d1);
	expect_live(d1, BASE + 1);
}

static void test_identities(void)
{
	setup(); CHECK(add(x, c(0)) == x); CHECK(add(c(0), x) == x); expect_live(x, BASE);
	setup(); CHECK(sub(x, c(0)) == x); expect_live(x, BASE);
	setup(); CHECK(mul(x, c(1)) == x); CHECK(mul(c(1), x) == x); expect_live(x, BASE);
	setup(); CHECK(dvd(x, c(1)) == x); expect_live(x, BASE);
	setup(); CHECK(neg(neg(x)) == x); expect_live(x, BASE);

	ir_ref r;
	setup(); r = mul(x, c(0)); CHECK(is_const(r, 0)); expect_live(r, BASE + 1);
	setup(); r = sub(x, x); CHECK(is_const(r, 0)); expect_live(r, BASE + 1);
	setup(); r = mul(x, c(-1)); CHECK(is_node(r, NODE_NEG, x, IR_NONE)); expect_live(r, BASE + 1);
	setup(); r = dvd(x, c(-1)); CHECK(is_node(r, NODE_NEG, x, IR_NONE)); expect_live(r, BASE + 1);
	setup(); r = sub(c(0), x); CHECK(is_node(r, NODE_NEG, x, IR_NONE)); expect_live(r, BASE + 1);
	setup(); r = add(x, neg(y)); CHECK(is_node(r, NODE_SUB, x, y)); expect_live(r, BASE + 1);
	setup(); r = add(neg(x), y); CHECK(is_node(r, NODE_SUB, y, x)); expect_live(r, BASE + 1);
	setup(); r = sub(x, neg(y)); CHECK(r == add(x, y)); expect_live(r, BASE + 1);
	setup(); r = neg(sub(x, y)); CHECK(is_node(r, NODE_SUB, y, x)); expect_live(r, BASE + 1);
	setup(); r = add(x, y); r = sub(r, y); CHECK(r == x); expect_live(r, BASE);
	setup(); r = add(x, y); r = sub(r, x); CHECK(r == y); expect_live(r, BASE);
	setup(); r = add(x, y); r = sub(x, r); CHECK(is_node(r, NODE_NEG, y, IR_NONE)); expect_live(r, BASE + 1);
	setup(); r = sub(x, y); r = add(r, y); CHECK(r == x); expect_live(r, BASE);
	setup(); r = sub(x, y); r = sub(r, x); CHECK(is_node(r, NODE_NEG, y, IR_NONE)); expect_live(r, BASE + 1);
	setup(); r = add(x, c(1)); r = sub(r, x); CHECK(is_const(r, 1)); expect_live(r, BASE + 1);
}

/* A value known to be 0 or 1 (a comparison through _Bool, a Phi of them) compared with 0. */
static void test_booleans(void)
{
	ir_ref r, lt, b, z8;
	/* (_Bool)(x < y) != 0 => x < y */
	setup();
	lt = ir_binary(&ir, NODE_SLT, x, y);
	b = ir_unary(&ir, NODE_TRUNC, IR_I8, lt);
	z8 = ir_const(&ir, IR_I8, 0);
	r = ir_binary(&ir, NODE_NE, b, z8);
	CHECK(op(r) == NODE_SLT);
	expect_live(r, BASE + 1);
	/* (_Bool)(x < y) == 0 => (x < y) ^ 1, as i32 */
	setup();
	lt = ir_binary(&ir, NODE_SLT, x, y);
	b = ir_unary(&ir, NODE_TRUNC, IR_I8, lt);
	r = ir_binary(&ir, NODE_EQ, b, ir_const(&ir, IR_I8, 0));
	CHECK(ctype_eq(ir_type(&ir, r), IR_I32) && op(r) != NODE_EQ);
	drop(r);
	ir_free(&ir);
	/* x & 1 is 0 or 1; x & 2 is not */
	setup();
	r = ir_binary(&ir, NODE_NE, ir_binary(&ir, NODE_AND, x, c(1)), c(0));
	CHECK(op(r) == NODE_TRUNC);
	drop(r);
	r = ir_binary(&ir, NODE_NE, ir_binary(&ir, NODE_AND, x, c(2)), c(0));
	CHECK(op(r) == NODE_NE);
	drop(r);
	ir_free(&ir);
	/* a Phi still missing an input (a loop's back edge) is not known */
	setup();
	{
		ir_ref loop = ir_loop(&ir, start);
		ir_ref vals[2] = { c(0), IR_NONE };
		ir_ref phi = ir_phi(&ir, loop, IR_I64, 2, vals);
		ir_keep(&ir, phi);
		r = ir_binary(&ir, NODE_NE, phi, c(0));
		CHECK(op(r) == NODE_NE);
		drop(r);
	}
	ir_free(&ir);
}

static void test_reassociation(void)
{
	ir_ref r;

	setup();
	r = add(add(x, c(1)), c(2));
	CHECK(op(r) == NODE_ADD && ir_in(&ir, r, 0) == x && is_const(ir_in(&ir, r, 1), 3));
	expect_live(r, BASE + 2);

	setup();
	r = sub(x, c(3)); /* canonicalized to x + -3 */
	CHECK(op(r) == NODE_ADD && is_const(ir_in(&ir, r, 1), -3));
	expect_live(r, BASE + 2);

	setup();
	/*
	 * Build inner expressions first: C leaves argument evaluation order
	 * unspecified, and with value numbering an outer c(5) created first
	 * would be the same node the inner call consumes (callers must
	 * ir_keep() refs they hold across construction, as the parser does).
	 */
	r = sub(x, c(5));
	r = add(r, c(5));
	CHECK(r == x);
	expect_live(r, BASE);

	setup();
	r = mul(mul(x, c(2)), c(3));
	CHECK(op(r) == NODE_MUL && ir_in(&ir, r, 0) == x && is_const(ir_in(&ir, r, 1), 6));
	expect_live(r, BASE + 2);

	setup();
	r = add(x, c(3));
	r = add(c(2), r);
	r = add(c(1), r); /* constants gather from either side */
	CHECK(op(r) == NODE_ADD && ir_in(&ir, r, 0) == x && is_const(ir_in(&ir, r, 1), 6));
	expect_live(r, BASE + 2);
}

static void test_sharing_and_keep(void)
{
	setup();
	/* A shared operand must survive when one of its users is simplified away. */
	ir_ref s = add(x, y);
	ir_keep(&ir, s);
	ir_ref t = add(s, c(1));
	ir_ref u = sub(t, c(1)); /* (s + 1) - 1 => s, t becomes dead */
	ir_unkeep(&ir, s);
	CHECK(u == s);
	CHECK(op(s) == NODE_ADD);
	expect_live(u, BASE + 1);

	setup();
	/* Dead nodes are recycled: building and discarding does not grow the array. */
	for (int i = 0; i < 1000; i++)
		ir_kill_if_unused(&ir, add(mul(x, c(i + 2)), y));
	CHECK(ir.count < 16);
	expect_live(x, BASE);
}

static void test_gvn_table_growth(void)
{
	setup();
	ir_ref first = c(0);
	ir_keep(&ir, first);
	for (int i = 1; i < 5000; i++)
		ir_keep(&ir, c(i));
	for (int i = 0; i < 5000; i++)
		CHECK(c(i) == (ir_ref)(first + (ir_ref)i));
	for (int i = 0; i < 5000; i += 2) {
		ir_unkeep(&ir, c(i));
		ir_kill_if_unused(&ir, c(i));
	}
	for (int i = 1; i < 5000; i += 2)
		CHECK(c(i) == (ir_ref)(first + (ir_ref)i)); /* survives tombstones and rehash */
	ir_free(&ir);
}


/*
 * Differential fuzzing: build random expression trees through the IR
 * constructors (as the parser does, pinning the left operand while the
 * right one is built), then check that evaluating the optimized graph
 * gives the same result as evaluating the original tree, and that no
 * dead nodes are left behind.
 */
struct ast {
	u8 op;      /* NODE_CONST, NODE_PARAM or an operation */
	bool zext;  /* a comparison (i32) widened back to i64 */
	i64 value;  /* constant value or param index */
	struct ast *l, *r;
};

static struct ast ast_pool[1 << 12];
static u32 ast_used;
static u64 rng = 0x853c49e6748fea9bu;

static u64 next_random(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

#define NPARAMS 3
static ir_ref params[NPARAMS];

static bool is_compare(u8 op)
{
	return op >= NODE_EQ && op <= NODE_ULE;
}

static struct ast *gen(int depth, ir_ref *out)
{
	static const i64 interesting[] = { 0, 1, -1, 2, 3, -2, 7, 5, 63, 64, INT64_MIN, INT64_MAX };
	static const u8 ops[] = {
		NODE_ADD, NODE_SUB, NODE_MUL, NODE_SDIV, NODE_UDIV, NODE_SMOD, NODE_UMOD,
		NODE_AND, NODE_OR, NODE_XOR, NODE_SHL, NODE_SAR, NODE_SHR, NODE_NEG, NODE_NOT,
		NODE_EQ, NODE_NE, NODE_SLT, NODE_SLE, NODE_ULT, NODE_ULE,
	};
	struct ast *t = &ast_pool[ast_used++];
	memset(t, 0, sizeof(*t)); /* the pool is reused across trees */

	if (depth == 0 || next_random() % 4 == 0) {
		if (next_random() % 2) {
			t->op = NODE_CONST;
			t->value = interesting[next_random() % (sizeof(interesting) / sizeof(*interesting))];
			*out = c(t->value);
		} else {
			t->op = NODE_PARAM;
			t->value = (i64)(next_random() % NPARAMS);
			*out = params[t->value];
		}
		return t;
	}

	ir_ref a, b;
	t->op = ops[next_random() % (sizeof(ops) / sizeof(*ops))];
	t->l = gen(depth - 1, &a);
	if (t->op == NODE_NEG || t->op == NODE_NOT) {
		*out = ir_unary(&ir, t->op, IR_I64, a);
		return t;
	}
	ir_keep(&ir, a);
	t->r = gen(depth - 1, &b);
	ir_unkeep(&ir, a);
	*out = ir_binary(&ir, t->op, a, b);
	if (is_compare(t->op)) {
		t->zext = true;
		*out = ir_unary(&ir, NODE_ZEXT, IR_I64, *out);
	}
	return t;
}

/* Evaluate with the same semantics as the IR (ir_fold); false on undefined behaviour. */
static bool eval_ast(const struct ast *t, const i64 *args, i64 *out)
{
	i64 x, y = 0;
	switch (t->op) {
	case NODE_CONST: *out = t->value; return true;
	case NODE_PARAM: *out = args[t->value]; return true;
	}
	if (!eval_ast(t->l, args, &x) || (t->r && !eval_ast(t->r, args, &y)))
		return false;
	if (!t->zext)
		return ir_fold(t->op, IR_I64, IR_I64, x, y, out);
	i64 cmp;
	return ir_fold(t->op, IR_I64, IR_I32, x, y, &cmp) && ir_fold(NODE_ZEXT, IR_I32, IR_I64, cmp, 0, out);
}

static bool eval_ir(ir_ref r, const i64 *args, i64 *out)
{
	const struct ir_node *n = ir_node(&ir, r);
	i64 x, y = 0;
	switch (n->op) {
	case NODE_CONST: *out = n->u.value; return true;
	case NODE_PARAM: *out = args[n->u.in[1]]; return true;
	}
	if (!eval_ir(n->u.in[0], args, &x) || (n->nin > 1 && !eval_ir(n->u.in[1], args, &y)))
		return false;
	return ir_fold((enum ir_op)n->op, ir_type(&ir, n->u.in[0]), n->type, x, y, out);
}

static void print_ast(const struct ast *t)
{
	if (t->op == NODE_CONST) { fprintf(stderr, "%lld", (long long)t->value); return; }
	if (t->op == NODE_PARAM) { fprintf(stderr, "p%lld", (long long)t->value); return; }
	fprintf(stderr, "(%s ", ir_op_name((enum ir_op)t->op));
	print_ast(t->l);
	if (t->r) { fputc(' ', stderr); print_ast(t->r); }
	fputc(')', stderr);
}

static u32 mark_reachable(ir_ref r, u8 *seen)
{
	if (seen[r])
		return 0;
	seen[r] = 1;
	u32 count = 1;
	const struct ir_node *n = ir_node(&ir, r);
	for (u32 i = 0; i < n->nin; i++)
		if (ir_in(&ir, r, i))
			count += mark_reachable(ir_in(&ir, r, i), seen);
	return count;
}

static void test_fuzz(void)
{
	static u8 seen[1 << 16];
	int compared = 0, leaks = 0, mismatches = 0;

	for (int iter = 0; iter < 20000; iter++) {
		ir_init(&ir);
		start = ir_start(&ir);
		for (int i = 0; i < NPARAMS; i++) {
			params[i] = ir_param(&ir, IR_I64, (u32)i);
			ir_keep(&ir, params[i]);
		}

		ast_used = 0;
		ir_ref result;
		struct ast *tree = gen(1 + (int)(next_random() % 6), &result);
		ir_return(&ir, start, ir_initial_memory(&ir), result);

		/* No leaks: everything alive is reachable from Stop (params are pinned). */
		memset(seen, 0, ir.count);
		u32 reachable = mark_reachable(ir.stop, seen);
		for (int i = 0; i < NPARAMS; i++)
			reachable += mark_reachable(params[i], seen);
		if (reachable != ir.live)
			leaks++;

		for (int k = 0; k < 8; k++) {
			i64 args[NPARAMS];
			for (int i = 0; i < NPARAMS; i++)
				args[i] = k < 4 ? (i64)(next_random() % 7) - 3 : (i64)next_random();
			i64 expect, got;
			if (!eval_ast(tree, args, &expect))
				continue; /* division by zero is UB: any result is allowed */
			compared++;
			if (!eval_ir(result, args, &got) || got != expect) {
				if (!mismatches && getenv("FUZZ_DEBUG")) {
					fprintf(stderr, "args %lld %lld %lld: expect %lld got %lld\n", (long long)args[0],
						(long long)args[1], (long long)args[2], (long long)expect, (long long)got);
					print_ast(tree);
					fputc('\n', stderr);
					ir_dump_dot(&ir, stderr, 0);
				}
				mismatches++;
			}
		}
		ir_free(&ir);
	}

	CHECK(leaks == 0);
	CHECK(mismatches == 0);
	CHECK(compared > 50000);
	if (leaks || mismatches)
		fprintf(stderr, "  fuzz: %d leaks, %d mismatches out of %d evaluations\n", leaks, mismatches, compared);
}

static void test_memory(void)
{
	ir_ref m0, s1, s2, r;

	setup();
	m0 = ir_initial_memory(&ir);
	s1 = ir_slot(&ir, 8, 4);
	ir_keep(&ir, s1);
	ir_ref a0 = s1, a4 = ir_binary(&ir, NODE_ADD, s1, ir_const(&ir, IR_I64, 4));
	ir_keep(&ir, a4);
	ir_ref m1 = ir_store(&ir, start, m0, a0, ir_const(&ir, IR_I32, 11), false);
	ir_ref m2 = ir_store(&ir, start, m1, a4, ir_const(&ir, IR_I32, 22), false);
	ir_keep(&ir, m2);
	/* Forwarding: through a store to a disjoint offset of the same slot. */
	r = ir_load(&ir, start, m2, a0, IR_I32);
	CHECK(r == ir_const(&ir, IR_I32, 11));
	r = ir_load(&ir, start, m2, a4, IR_I32);
	CHECK(r == ir_const(&ir, IR_I32, 22));
	/* A variable index into the slot may alias either store: no bypass. */
	ir_ref var = ir_binary(&ir, NODE_ADD, s1, x);
	ir_keep(&ir, var);
	r = ir_load(&ir, start, m2, var, IR_I32);
	CHECK(op(r) == NODE_LOAD && ir_in(&ir, r, 1) == m2);
	/* A foreign pointer (a parameter) cannot reach the private slot. */
	r = ir_load(&ir, start, m2, y, IR_I32);
	CHECK(op(r) == NODE_LOAD && ir_in(&ir, r, 1) == m0);
	ir_free(&ir);

	setup();
	m0 = ir_initial_memory(&ir);
	s1 = ir_slot(&ir, 4, 4);
	s2 = ir_slot(&ir, 4, 4);
	ir_keep(&ir, s1);
	ir_keep(&ir, s2);
	ir_ref g = ir_global(&ir, 0);
	ir_keep(&ir, g);
	m1 = ir_store(&ir, start, m0, s1, ir_const(&ir, IR_I32, 1), false);
	m2 = ir_store(&ir, start, m1, g, ir_const(&ir, IR_I32, 2), false);
	ir_keep(&ir, m2);
	/* Distinct objects never alias. */
	r = ir_load(&ir, start, m2, s1, IR_I32);
	CHECK(r == ir_const(&ir, IR_I32, 1));
	/* A call clobbers globals and escaped slots, not private ones. */
	ir_ref call = ir_call(&ir, start, m2, ir_global(&ir, 1), 0, 0, NULL);
	ir_ref m3 = ir_proj(&ir, call, 1, IR_MEM);
	ir_keep(&ir, m3);
	r = ir_load(&ir, start, m3, s1, IR_I32);
	CHECK(r == ir_const(&ir, IR_I32, 1));
	r = ir_load(&ir, start, m3, g, IR_I32);
	CHECK(op(r) == NODE_LOAD && ir_in(&ir, r, 1) == m3);
	ir_escape(&ir, s2);
	ir_ref m4 = ir_store(&ir, start, m3, s2, ir_const(&ir, IR_I32, 5), false);
	ir_ref call2 = ir_call(&ir, start, m4, ir_global(&ir, 1), 0, 0, NULL);
	ir_ref m5 = ir_proj(&ir, call2, 1, IR_MEM);
	r = ir_load(&ir, start, m5, s2, IR_I32);
	CHECK(op(r) == NODE_LOAD && ir_in(&ir, r, 1) == m5);
	/* Zeroed memory reads as zero; storing back a loaded value is a no-op. */
	ir_ref m6 = ir_clear(&ir, start, m0, s1, 4);
	ir_keep(&ir, m6);
	CHECK(ir_load(&ir, start, m6, s1, IR_I32) == ir_const(&ir, IR_I32, 0));
	ir_ref l = ir_load(&ir, start, m0, g, IR_I32);
	CHECK(ir_store(&ir, start, m0, g, l, false) == m0);
	ir_free(&ir);

	setup();
	/* Dead stores: overwritten, or into a write-only private slot. */
	m0 = ir_initial_memory(&ir);
	ir_ref gg = ir_global(&ir, 0);
	m1 = ir_store(&ir, start, m0, gg, ir_const(&ir, IR_I64, 1), false); /* same size as x */
	m2 = ir_store(&ir, start, m1, gg, x, false);
	s1 = ir_slot(&ir, 4, 4);
	ir_ref m3b = ir_store(&ir, start, m2, s1, y, false);
	ir_return(&ir, start, m3b, x);
	ir_optimize_memory(&ir);
	CHECK(op(ir_in(&ir, ir_in(&ir, ir.stop, 0), 1)) == NODE_STORE);
	CHECK(ir_in(&ir, ir_in(&ir, ir.stop, 0), 1) == m2);
	CHECK(ir_in(&ir, m2, 1) == m0);
	ir_free(&ir);
}

static void test_dead_and_irreducible(void)
{
	/* A loop variable nothing reads: Phi <-> Add cycle, deleted. */
	setup();
	ir_ref loop = ir_loop(&ir, start);
	ir_ref ins[2] = { ir_const(&ir, IR_I64, 0), IR_NONE };
	ir_ref phi = ir_phi(&ir, loop, IR_I64, 2, ins);
	ir_ref inc = ir_binary(&ir, NODE_ADD, phi, ir_const(&ir, IR_I64, 1));
	ir_set_input(&ir, phi, 2, inc);
	ir_ref iff = ir_if(&ir, loop, x);
	ir_set_input(&ir, loop, 1, ir_cproj(&ir, iff, 0));
	ir_return(&ir, ir_cproj(&ir, iff, 1), ir_initial_memory(&ir), y);
	ir_remove_dead(&ir);
	CHECK(op(phi) == NODE_DEAD && op(inc) == NODE_DEAD);
	CHECK(op(loop) == NODE_LOOP && op(iff) == NODE_IF);
	ir_free(&ir);

	/* A loop entered only through its back edge (a label in its body) becomes a Region. */
	setup();
	loop = ir_loop(&ir, IR_NONE);
	ir_ref ins2[2] = { ir_const(&ir, IR_I64, 7), IR_NONE };
	phi = ir_phi(&ir, loop, IR_I64, 2, ins2);
	ir_keep(&ir, phi);
	iff = ir_if(&ir, start, x);
	ir_ref body[2] = { ir_cproj(&ir, iff, 0), loop };
	ir_ref label = ir_region(&ir, 2, body);
	ir_ref vals[2] = { y, phi };
	ir_ref lphi = ir_phi(&ir, label, IR_I64, 2, vals);
	ir_unkeep(&ir, phi);
	ir_set_input(&ir, loop, 1, label);
	ir_set_input(&ir, phi, 2, lphi);
	ir_keep(&ir, lphi);
	ir_return(&ir, ir_cproj(&ir, iff, 1), ir_initial_memory(&ir), y);
	ir_prune_unreachable(&ir);
	CHECK(op(loop) == NODE_REGION && ir_node(&ir, loop)->nin == 1 && ir_in(&ir, loop, 0) == label);
	/* The header Phi merged only the label's Phi, which then merged y and itself: both are y. */
	u32 phis = 0;
	for (ir_ref r = 1; r < ir.count; r++)
		phis += op(r) == NODE_PHI;
	CHECK(phis == 0);
	ir_unkeep(&ir, y); /* the pin moved to the replacement */
	ir_free(&ir);
}

/* Calling through the preheader is legal only when the first trip is certain. */
static void test_hoist_readonly_call(void)
{
	for (int known = 0; known <= 1; known++) {
		setup();
		const struct ir_symbol symbols[] = { { .readonly_integer = true } };
		ir.symbols = symbols;
		ir_ref initial = ir_initial_memory(&ir), loop = ir_loop(&ir, start);
		ir_ref vals[2] = { c(0), IR_NONE };
		ir_ref count = ir_phi(&ir, loop, IR_I64, 2, vals);
		vals[0] = initial;
		ir_ref mem = ir_phi(&ir, loop, IR_MEM, 2, vals);
		ir_ref cmp = ir_binary(&ir, NODE_SLT, count, known ? c(5) : y);
		ir_ref iff = ir_if(&ir, loop, cmp);
		ir_ref body = ir_cproj(&ir, iff, 0), end = ir_cproj(&ir, iff, 1);
		ir_ref call = ir_call(&ir, body, mem, ir_global(&ir, 0), 0, 1, &x);
		ir_ref back = ir_proj(&ir, call, 0, IR_CTRL), after = ir_proj(&ir, call, 1, IR_MEM);
		ir_set_input(&ir, loop, 1, back);
		ir_set_input(&ir, mem, 2, after);
		ir_set_input(&ir, count, 2, add(count, c(1)));
		ir_ref ret = ir_return(&ir, end, mem, count);
		CHECK(!ir_readonly_integer(&ir));
		ir_hoist_calls(&ir);
		CHECK(ir_in(&ir, call, 0) == (known ? start : body));
		CHECK(ir_in(&ir, call, 1) == (known ? initial : mem));
		CHECK(ir_in(&ir, loop, 0) == (known ? back : start));
		CHECK(ir_in(&ir, loop, 1) == (known ? body : back));
		CHECK(ir_in(&ir, ret, 1) == (known ? after : mem));
		ir_free(&ir);
	}
}

static void test_trap(void)
{
	setup();
	ir_ref mem = ir_initial_memory(&ir);
	ir_trap(&ir, start, mem);
	ir_trap(&ir, IR_NONE, mem);
	ir_prune_unreachable(&ir);
	ir_remove_dead(&ir);
	CHECK(ir_node(&ir, ir.stop)->nin == 1);
	ir_ref trap = ir_in(&ir, ir.stop, 0);
	CHECK(op(trap) == NODE_TRAP);
	CHECK(ir_in(&ir, trap, 0) == start && ir_in(&ir, trap, 1) == mem);
	ir_free(&ir);
}

static void test_atomic_orders_memory(void)
{
	setup();
	ir_ref addr = ir_global(&ir, 0);
	ir_ref store = ir_store(&ir, start, ir_initial_memory(&ir), addr, x, false);
	ir_ref atomic = ir_atomic(&ir, start, store,
				  ir_atomic_desc(AT_FENCE, 0, MO_SEQ_CST), IR_NONE, IR_NONE, IR_NONE);
	ir_ref after = ir_proj(&ir, atomic, 0, IR_MEM);
	ir_ref value = ir_load(&ir, start, after, addr, IR_I64);
	ir_return(&ir, start, after, value);
	ir_optimize_memory(&ir);
	CHECK(ir_node(&ir, value)->op == NODE_LOAD);
	CHECK(ir_in(&ir, value, 1) == after && ir_in(&ir, atomic, 1) == store);
	CHECK(ir_may_clobber(&ir, atomic, addr, 8));
	ir_free(&ir);
}

static void test_asm_orders_memory(void)
{
	setup();
	ir_ref addr = ir_global(&ir, 0);
	ir_ref store = ir_store(&ir, start, ir_initial_memory(&ir), addr, x, false);
	const struct ir_asm as = { .text = "", .clobbers = { "memory" }, .nclobbers = 1, .extended = true };
	const ir_ref args[] = { IR_NONE };
	ir_ref assembly = ir_asm(&ir, start, store, &as, args, 0);
	ir_ref after = ir_proj(&ir, assembly, 0, IR_MEM);
	ir_ref value = ir_load(&ir, start, after, addr, IR_I64);
	ir_return(&ir, start, after, value);
	ir_optimize_memory(&ir);
	ir_remove_dead(&ir);
	CHECK(op(assembly) == NODE_ASM && op(value) == NODE_LOAD);
	CHECK(ir_in(&ir, value, 1) == after && ir_in(&ir, assembly, 1) == store);
	CHECK(ir_may_clobber(&ir, assembly, addr, 8));
	ir_free(&ir);
}

int main(void)
{
	test_asm_orders_memory();
	test_atomic_orders_memory();
	test_gvn();
	test_folding();
	test_long_double();
	test_identities();
	test_booleans();
	test_reassociation();
	test_sharing_and_keep();
	test_gvn_table_growth();
	test_memory();
	test_dead_and_irreducible();
	test_hoist_readonly_call();
	test_trap();
	test_fuzz();

	printf("ir_test: %d/%d checks passed\n", checks - failures, checks);
	return failures != 0;
}

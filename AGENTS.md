# AGENTS.md

Guidance for coding agents working in this repository.

## What this is

`xcc` is an early-stage C compiler written in C11. The project's goal is a
**small, fast, memory-frugal optimizing compiler** (competitive with GCC on
output, far less bloated), built around a **Sea of Nodes** IR. Efficiency in
both compile time and memory is a primary design constraint, not an
afterthought: keep that in mind for every change.

Current pipeline:

1. **Lexer** (`lexer.c`): produces tokens *on demand* (`lexer_next()`); no
   token list is ever stored.
2. **Parser** (`parser.c`): recursive descent; builds the IR directly while
   parsing, through IR constructors that run peephole optimizations first.
3. **IR** (`ir.c`): Sea of Nodes graph; `ir_dump_dot()` prints it as Graphviz.
4. **Driver** (`xcc.c`): reads a file (argv[1], default `test.c`), parses,
   prints the IR as `dot` on stdout. Diagnostics go to stderr; exit status is
   1 on errors.

Supported language so far: one `return <expr>;` statement, where `<expr>` uses
integer constants (decimal, octal, hex, binary, `u`/`l` suffixes), `+ - * /`,
unary `-`, and parentheses. No code generation yet.

## Layout

| File | Purpose |
|------|---------|
| `xcc.c` | `main()`, `read_file()`. |
| `lexer.h` / `lexer.c` | `enum token_type`, 12-byte `struct token` (offset + length + type), `lexer_next()`, `lexer_position()` (offset → row/column, only for diagnostics). Keywords: gperf perfect hash → static `keywords[]` table. Character classes: static `char_class[]` table (not `<ctype.h>`). |
| `parser.h` / `parser.c` | `ir_parse()`; private `struct parser` (all parser state lives here, no globals). |
| `ir.h` / `ir.c` | Node/type definitions, constructors (`ir_start`, `ir_param`, `ir_const`, `ir_unary`, `ir_binary`, `ir_return`), `ir_fold`, algebraic simplification, global value numbering, `ir_kill_if_unused`, `ir_keep`/`ir_unkeep`, `ir_dump_dot`. |
| `mem.h` / `mem.c` | `xmalloc`/`xrealloc`/`xcalloc` (abort on OOM) and an arena allocator with `arena_snapshot`/`arena_restore`. |
| `utils.h` | Fixed-width typedefs (`u8`..`u64`, `i8`..`i64`, `usize`, `f32`, `f64`), `<stdbool.h>`, `struct string`. |
| `stb_ds.h` | Vendored third-party library; **currently unused** by the build. Do not edit. |
| `test.c` | Default input program (not a test suite). |
| `tests/ir_test.c` | IR unit tests + differential fuzzer (random expression trees: optimized graph vs. direct evaluation, plus leak check). |
| `tests/run.sh`, `tests/cases/` | End-to-end golden tests: each `*.c` is compiled and stdout+stderr+exit status compared with `*.expected`. |
| `Makefile`, `config.mk` | Build. Compiler and flags live in `config.mk`. |

## Build and run

```sh
make                  # builds ./xcc with -std=c11 -Wall -Wextra -pedantic -O2
./xcc [file.c]        # default input: ./test.c
./xcc | dot -Tpdf -o test.pdf
make graph            # renders and opens in zathura (interactive; avoid in automation)
make clean
```

- New `.c` files must be added to `SRC` in the `Makefile`. Header dependencies
  are tracked automatically (`-MMD -MP`).
- The build is **warning-free**; keep it that way.
- **Run `make check` after every change.** It runs `tests/ir_test` (unit
  tests + fuzzer) and `tests/run.sh` (golden tests).
- Run it under sanitizers for anything touching memory or the IR:
  `make clean check CFLAGS="-std=c11 -Wall -Wextra -pedantic -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all" LDFLAGS="-fsanitize=address,undefined"`
  (then `make clean` before a normal build).
- New behaviour gets a golden case: add `tests/cases/<name>.c`, run
  `tests/run.sh --update`, and **review the generated `.expected` diff** before
  committing; never blindly regenerate to make failures go away. Node numbers
  in the dot output are allowed to change; labels and edges must stay correct.
- New IR rules get a unit test in `tests/ir_test.c`; the fuzzer covers
  interactions, and should be extended (`gen()`) when new node kinds appear.
- For performance work, measure with `valgrind --tool=callgrind` (instruction
  counts) and `valgrind --tool=massif` (heap peak) on a large generated
  input, and compare against the previous build. Don't claim a speedup
  without numbers.

## IR design (read before touching `ir.c`)

- Nodes live in one growable array `ir->nodes` and reference each other by
  `ir_ref` (u32 index); `IR_NONE` (0) is the null ref. `struct ir_node` is
  **24 bytes** (enforced by `_Static_assert`); don't grow it casually.
- **The node array can be reallocated by any constructor.** Never hold a
  `struct ir_node *` across a call that may create nodes; hold the `ir_ref`
  and re-fetch with `ir_node(ir, r)`.
- Inputs are stored inline (`u.in[IR_MAX_INPUTS]`, currently 2). Nodes with
  more inputs (Region, Phi, calls) will need an out-of-line input slice; route
  all input access through `ir_in()` so that change stays local.
- Outputs (def-use edges) live in the shared pool `ir->uses`; each node owns a
  `[outoff, outoff + outcap)` slice. Always use `set_input()` /
  `remove_use()` so both edge directions stay consistent.
- Dead nodes are marked `NODE_DEAD` and pushed on `ir->free_list`; the next
  `node_new()` recycles the slot (and its use slice). Delete through
  `ir_kill_if_unused()`, which also kills inputs that become unused.
- Peephole optimizations run **in the constructors, before allocation**:
  constant folding (`ir_fold`, on `u64` so the compiler never hits signed
  overflow UB; division by zero is never folded), then algebraic rules in
  `simplify_unary`/`simplify_binary`, then GVN lookup. Canonical forms the rules
  rely on: for commutative ops a constant operand is on the right (otherwise
  the lower ref first); `x - c` becomes `x + (-c)`; constants are reassociated
  (`(x + c1) + c2 => x + (c1 + c2)`, same for `*`).
- **Global value numbering**: pure value nodes (`gvn_eligible()`) are
  hash-consed in `ir->gvn` (linear probing, Fibonacci hashing, backward-shift
  deletion, no tombstones) keyed by op + the 8-byte payload `u.value` (unused
  input slots must stay zero). Consequence: **any node may be shared**.
- **Ownership**: a ref passed to a public constructor is consumed; operands the
  result doesn't use are deleted. A caller that holds a ref while building
  other nodes must pin it with `ir_keep()`/`ir_unkeep()` (the parser pins the
  left operand while parsing the right one). Pins are placeholder uses, popped
  in LIFO order (`remove_use` scans from the end, so this is O(1)).
- Inside `ir.c`, rules use the `build_*` functions, which **never delete
  anything**; dropped operands are recorded with `drop()` and deleted once by
  `collect()` in the public `ir_unary`/`ir_binary`, which protects the result.
  Never call the public constructors or `ir_kill_if_unused` from rule code.
- Adding a node kind: add to `enum ir_op`, decide if it is `gvn_eligible`,
  write a `build_*`/constructor (with folding/rules where applicable), add a
  case to `ir_dump_dot()`, unit tests, and extend the fuzzer.

## Lexer / parser notes

- The source buffer must be NUL-terminated (`source[size] == '\0'`); the lexer
  relies on this sentinel to look ahead without bounds checks. Embedded NULs
  are reported as unexpected characters.
- Lexemes are `source[offset .. offset+length)`, not NUL-terminated; string and
  character lexemes exclude the quotes. Nothing is copied or allocated.
- Numbers are lexed as C preprocessing numbers (`TOKEN_INTEGER` /
  `TOKEN_REAL`); the parser validates digits and suffixes (`parse_integer`).
- Lexer errors come back as `TOKEN_ERROR` with the message in `lexer.error`;
  `advance()` reports and skips them, so parsing code never sees them.
- New keyword: it must already be in the perfect hash (`keywords[]` slot ==
  `hash_keyword(word)`). Adding a word not in the current set requires
  regenerating the hash (gperf) and both tables.
- Expressions are `struct value`: either an IR node or (when `node ==
  IR_NONE`) an immediate constant. Constant subexpressions are folded with
  `ir_fold()` and never create nodes; `materialize()` creates a constant node
  only when it meets a non-constant operand. Keep folding logic in `ir_fold`,
  not in the parser.
- Grammar: `parse_statement` → `parse_expression` → `parse_addition` →
  `parse_term` → `parse_unary`. Nesting is capped at `MAX_NESTING` to
  protect the C stack. Report errors with `error(p, msg)` (prints
  `error:row:col: msg` to stderr and resynchronises via `parser_sync()`) or
  `warning(p, tok, msg)`.

## Code style

- Tabs; function opening brace on its own line; `snake_case`; types as
  `struct foo` / `enum foo` (typedefs only for scalar aliases like `ir_ref`).
- Use `utils.h` typedefs (`u32`, `usize`, `i64`, ...). Prefer `u32` for
  indices/offsets/sizes inside compiler data structures to keep them compact.
- Enum constants prefixed by kind: `TOKEN_*`, `NODE_*`, `TYPE_*`.
- File-local helpers are `static`; header guards `#ifndef FOO_H`.
- Strict C11 (`-pedantic`): no GNU extensions. Use `<inttypes.h>` macros
  (`PRIu32`, `PRId64`) for printing fixed-width integers.
- Allocate with `xmalloc`/`xrealloc`; don't add per-node/per-token `malloc`.

## Commits

History uses short lowercase messages, optionally with a conventional prefix
(`feat: implemented initial lexer`). Keep commits focused. License is
BSD-3-Clause (`LICENSE`).

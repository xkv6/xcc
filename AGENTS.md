# AGENTS.md

Guidance for coding agents working in this repository.

## What this is

`xcc` is an early-stage C compiler written in C11. The project's goal is a
**small, fast, memory-frugal optimizing compiler** (competitive with GCC on
output, far less bloated), built around a **Sea of Nodes** IR. Efficiency in
both compile time and memory is a primary design constraint, not an
afterthought: keep that in mind for every change.

Current pipeline:

0. **Preprocessor** (`pp.c`): a pass that turns a file and its headers into
   one preprocessed text, which the rest reads as a single file (see below).
1. **Lexer** (`lexer.c`): produces tokens *on demand* (`lexer_next()`); no
   token list is ever stored.
2. **Parser** (`parser.c`): recursive descent; builds the IR directly while
   parsing, through IR constructors that run peephole optimizations first.
   Works **one function at a time**: each function's graph is handed to a
   callback as soon as it is complete, then the IR memory is reused
   (`ir_reset`) for the next one.
3. **IR** (`ir.c`): Sea of Nodes graph; `ir_dump_dot()` prints it as Graphviz.
4. **Code generation** (`cg.c`, target-independent; `x86.c` for x86-64
   System V and `riscv.c` for RV64 LP64): CFG, global code motion, instruction selection,
   SSA register allocation, encoding straight into an ELF relocatable
   object (`elf.c`). `inlineasm.c` assembles inline templates with
   Clang. `dwarf.c` writes optional debug sections.
5. **Driver** (`xcc.c`): `xcc [-o out] [-c] [--dot] [--mir] [-I dir]
   [-D name[=v]] [-U name] [-nostdinc] [-E] [--pp-deps] [-Wall] [-Wextra]
   [-Werror] [-w] [-l lib] [-L dir] file.c... [file.o...]` (default
   `test.c`). Compiles to objects and links with the system's `cc`
   (`-c`: objects only; temporary objects go to `$TMPDIR`); several files
   are compiled in one process (sharing the preprocessor's file cache).
   `--target=x86_64-elf` (no OS: freestanding, no `__linux__`/`__unix__`,
   linked `-nostdlib -static`), `-ffreestanding` (`__STDC_HOSTED__` 0,
   only xcc's headers incl. `include/freestanding/` limits.h and
   stdint.h, implies `-fno-builtin`), `-mgeneral-regs-only` (floating
   point is an error per function, checked on the final graph; the
   variadic prologue saves no xmm); linker options (`-nostdlib`,
   `-static`, `-T`, `-Wl,`...) and `.s`/`.S` files go to `cc`.
   `--dot` prints one dot `digraph` with a `subgraph cluster_N` per
   function instead (what the golden tests compare), `--mir` the machine
   code before and after register allocation, `-E` the preprocessed text,
   `--pp-deps` what each inclusion depended on. `-g` emits DWARF 4
   debug information. `-g0` disables it. `-O*` and `-std=` are
   accepted and ignored. Diagnostics go to stderr; exit status 1 on errors.

Supported language:
- **Types**: all arithmetic types (`_Bool`, `char`/`signed`/`unsigned char`,
  `short`, `int`, `long`, `long long` signed and unsigned, `float`, `double`,
  `long double` as x87 80-bit extended precision), `enum` (tags, constants, GCC-style
  underlying type), `typedef`, qualifiers (`const` is enforced), casts,
  `sizeof`/`_Alignof`, integer promotions and the usual arithmetic
  conversions, integer/floating/character literals with C typing rules,
  `_Static_assert`. LP64 data model; plain `char` is signed.
- **Operators**: all arithmetic, bitwise, shift, comparison and logical
  operators (`&&`/`||` short-circuit), `?:`, comma, `=` and every compound
  assignment, prefix/postfix `++`/`--`.
- **Control flow**: `if`/`else`, `while`, `do`/`while`, `for` (with
  declarations), `break`, `continue`, `switch` (fallthrough, `default`
  anywhere, `case` labels in nested statements: Duff's device), `goto` and
  labels (also into loops: irreducible control flow).
- **Memory**: pointers (incl. function pointers), arrays (multi-dimensional),
  structs and unions (layout per the ABI, anonymous members, flexible array
  members), full declarator syntax, `& * [] . ->`, pointer arithmetic and
  comparisons, `void *`/null pointer conversions, string literals, globals,
  `static`/`extern` locals, tentative definitions, C11 initializers (braces,
  brace elision, designators), calls (direct and through pointers, prototype
  checks, default promotions, structs passed/returned by value), bit-fields
  (System V layout), compound literals, variable length arrays (incl.
  `int a[n][m]` parameters), `_Alignas`, `_Thread_local`.
- **Expressions**: `_Generic`, `typeof`/`typeof_unqual`, `__func__`; string
  and character literals with `L`/`u`/`U`/`u8` prefixes, `\u`/`\U` names
  (UTF-8/16/32 encoding).
- **Functions**: definitions and prototypes; conflicting-declaration checks;
  variadic definitions through `__builtin_va_list`, `__builtin_va_start`/
  `_arg`/`_end`/`_copy` (what `<stdarg.h>` will expand to).
- **Preprocessor**: all of C11 6.10 (`#include`/`#include_next`, object
  and function-like macros, `#`/`##`, `__VA_ARGS__`, `__VA_OPT__`, GNU
  `, ## __VA_ARGS__`, `#if` expressions with `defined`/`__has_include`,
  `#line`, `#error`/`#warning`, `#pragma once`, `_Pragma`, predefined
  macros for x86-64 Linux). `__GNUC__` is *not* defined, so glibc's headers
  use their standard C paths; they compile.
- **eXtended C** (`.xc` files; `.c`/`.h` stay C11): modules and slices,
  see "eXtended C" below.
- Not yet: `_Complex`, `_BitInt`, `#pragma pack` (other
  pragmas are ignored), targets other than x86-64
  and 64-bit RISC-V.

## Layout

| File | Purpose |
|------|---------|
| `xcc.c` | `main()`, `read_file()`. |
| `lexer.h` / `lexer.c` | `enum token_type`, 12-byte `struct token` (offset + length + type), `lexer_next()`, `lexer_position()` (offset → row/column, only for diagnostics). Keywords: gperf perfect hash → static `keywords[]` table. Character classes: static `char_class[]` table (not `<ctype.h>`). |
| `parser.h` / `parser.c` | `parse_translation_unit()`, `struct options`, `function_callback`; private `struct parser` (all parser state lives here; no globals). Semantic analysis (types, conversions, diagnostics) happens here while building the IR. |
| `types.h` / `types.c` | C types: `type_id` handles, builtins at fixed ids, interned qualified/function types, nominal enums; promotions, usual arithmetic conversions, compatibility, `type_name()` for messages. Hot queries are inline loads of cached properties. |
| `diag.h` / `diag.c` | Diagnostics: `file:line:col: error/warning/note/fatal error:` with the source line and a `^~~~` range underline, colors on a terminal (`NO_COLOR` respected), error limit (20), edit distance for "did you mean". Holds the preprocessor's file table (`diag_file`, one per inclusion) and line map (`diag_line`): parser positions are offsets in the preprocessed text, mapped back to file and line; "In file included from" chains. `diag_report_file()` reports at a position in a file (preprocessor errors). |
| `pp.h` / `pp.c` | The preprocessor (see "Preprocessor" below). |
| `include/` | xcc's own headers (`stddef.h`, `stdarg.h`, `stdbool.h`, `stdalign.h`, `stdnoreturn.h`, `iso646.h`, `float.h`), searched before the system's; `stddef.h`/`stdarg.h` honor glibc's `__need_*` protocol. `include/freestanding/` (`limits.h`, `stdint.h`) only with `-ffreestanding`: then the system's directories are not searched at all. |
| `symbol.h` / `symbol.c` | Identifier interning: name → dense u32 symbol id (FNV-1a + open addressing); names point into the source, nothing is copied. |
| `ir.h` / `ir.c` | Node/type definitions, constructors (`ir_start`, `ir_param`, `ir_const`, `ir_unary`, `ir_binary`, `ir_return`), `ir_fold`, algebraic simplification, global value numbering, `ir_kill_if_unused`, `ir_keep`/`ir_unkeep`, `ir_dump_dot`. |
| `cg.h` / `cg.c` | Target-independent code generation: machine IR (`struct minst`/`mop`, virtual registers), `struct target`, CFG, dominators, loops, scheduling, liveness, register allocation, out-of-SSA. |
| `riscv.c` / `riscv.h` | RV64 LP64 target, ISA selection, register allocation hooks, RVV aggregate operations, and instruction encoding. |
| `x86.c` | The x86-64 System V target: ABI classification, instruction selection, x87 long double, va_list, encoder, frame/prologue/epilogue. |
| `compile.h` / `compile.c` | One translation unit from source to object (`compile_file`, thread-safe), the options shared by the driver and build.c (`compile_option`), the system include directories. |
| `project.h` / `project.c` | `xcc build`: compiles and runs build.c, executes the graph (thread pool, object cache in `.xcc-cache/`, archives and links into `xcc-out/`). |
| `include/xcc/build.h`, `lib/xcc_build.c` | The build API projects use, and the runtime linked into build.c runners (records the graph, writes it for xcc). |
| `build.c` | xcc's own build description: `xcc build` (xcc-out/bin/xcc), `xcc build test`. |
| `obj.h` / `elf.c` | Object being built (sections, symbols, relocations; format-independent) and the ELF64 relocatable writer. |
| `inlineasm.h` / `inlineasm.c` | GNU inline-assembly operand allocation, template expansion, and import of assembled ELF fragments. |
| `dwarf.h` / `dwarf.c` | DWARF 4 source lines, declarations, types, locations, and call-frame information. |
| `mem.h` / `mem.c` | `xmalloc`/`xrealloc`/`xcalloc` (abort on OOM) and an arena allocator with `arena_snapshot`/`arena_restore`. |
| `utils.h` | Fixed-width typedefs (`u8`..`u64`, `i8`..`i64`, `usize`, `f32`, `f64`), `<stdbool.h>`, `struct string`. |
| `stb_ds.h` | Vendored third-party library; **currently unused** by the build. Do not edit. |
| `test.c` | Default input program (not a test suite). |
| `tests/ir_test.c` | IR unit tests + differential fuzzer (random expression trees: optimized graph vs. direct evaluation, plus leak check). |
| `tests/run.sh`, `tests/cases/` | End-to-end golden tests: each `*.c` is compiled (`--dot`) and stdout+stderr+exit status compared with `*.expected`. Cases with a `// xcc-run` line (`run_*.c`) are compiled to a program and run instead: its output is compared (code generation). |
| `tests/bench/` | Benchmarks of the generated code: small kernels (`*.c`) and xcc compiled by itself; `bench.py` checks outputs against GCC, reports run time, `.text` size, compile time and memory, `--save`/`--compare` a JSON baseline. |
| `tests/build.sh`, `tests/build/demo/`, `tests/build/bare/`, `tests/build/pkg/` (packages and libraries built only as used) | `xcc build` end to end on a demo project: what is recompiled after which change, options, steps, errors; and a program for no OS (`xcc_kernel`, `.S` entry with raw syscalls, linker script, command step) run on the host (part of `make check`). |
| `tests/abi.py` | Calling-convention test: random signatures (every scalar, long double, structs/unions of all class mixes, sret, stack and variadic arguments incl. structs), callee and caller compiled by different compilers, both ways; output must match GCC's. |
| `tests/fuzz.py` (gotos) | Also generates forward gotos out of blocks (`gblock`), backward gotos bounded by a counter (`gloop`) and Duff's devices; the reference evaluator implements them with exceptions. The interpreter also runs `VaStart`/`VaArg` and `Alloca`. |
| `tests/fuzz.py` (memory) | The generator also emits local arrays (indices kept in bounds), pointers to locals, struct locals and copies, globals (reset by the harness before each call) and calls to earlier functions; the interpreter models memory as persistent states, stack frames per call and static data read back from the dot output. |
| `tests/fuzz.py` | Differential fuzzer vs. the system C compiler (`make fuzz`): random functions with all integer types and double, casts, every operator, if/loops/switch/break/continue; GCC runs them, the xcc graph is executed by an interpreter in the script (control flow, Phis), results must match. A reference evaluator skips argument sets with C undefined behaviour. `--native` compiles the same functions with `xcc -c` and runs them instead of interpreting the graph (code generation); on a mismatch `fuzz-funcs.c`/`fuzz-native.c` are kept. |
| `Makefile`, `config.mk` | Build. Compiler and flags live in `config.mk`. |

## Build and run

```sh
make                  # builds ./xcc with -std=c11 -Wall -Wextra -pedantic -O2
./xcc file.c -o prog  # compile and link (default input: ./test.c, output a.out)
./xcc -c file.c       # file.o
./xcc --dot file.c | dot -Tpdf -o test.pdf
./xcc --mir -c file.c # machine code before/after register allocation (stderr)
./xcc --stats -c file.c # instructions, moves, spill stores, reloads, allocation rounds
tests/bench/bench.py --save base.json      # benchmarks; later: --compare base.json
./xcc build && ./xcc build test            # xcc built by itself (build.c), into xcc-out/
./xcc -finline-limit=300 ...               # options: -fno-inline, -fno-builtin, -mno-red-zone,
                                           # -fno-omit-frame-pointer, -march=/-mtune=cpu (native)
make graph            # renders test.c and opens in zathura (interactive; avoid in automation)
make clean
```

- New `.c` files must be added to `SRC` in the `Makefile`. Header dependencies
  are tracked automatically (`-MMD -MP`).
- The build is **warning-free**; keep it that way.
- **Run `make check` after every change.** It runs `tests/ir_test` (unit
  tests + fuzzer) and `tests/run.sh` (golden tests). For front-end or
  optimizer changes also run `make fuzz` (needs python3 and `cc`;
  graph fuzzer, native fuzzer and `tests/abi.py`; `FUZZ_N=...` sets the
  number of functions, `tests/fuzz.py [--native] N SEED` and
  `tests/abi.py N SEED` reproduce a run). Backend changes: `--native` and
  `abi.py` with several seeds, and `tests/bench/bench.py --compare` against
  a baseline saved before the change (code quality is measured, not
  assumed; `--stats` shows what register allocation did). Extend the generator in `tests/fuzz.py` when adding
  language features.
- Run it under sanitizers for anything touching memory or the IR:
  `make clean check CFLAGS="-std=c11 -Wall -Wextra -pedantic -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all" LDFLAGS="-fsanitize=address,undefined"`
  (then `make clean` before a normal build).
- When the fuzzer reports a mismatch, reduce it before debugging: the input
  is printed (or saved as `fuzz-failure.c` if xcc failed). Check first that the
  harness is right (GCC with `-fsanitize=undefined` must not report UB; the
  Python reference and graph interpreter have had bugs too), then fix xcc and
  add the reduced program as a golden case.
- Golden cases can pass options with a first line `// xcc-flags: -Wall`.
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
- Inputs: up to 2 inline (`u.in`); variable-arity nodes (Region, Loop, Phi,
  Stop) use an out-of-line slice of `ir->ins` (`IRF_EXT`). Always go through
  `ir_in()`. Param/CProj keep a non-edge payload in `u.in[1]` (`nin` is 1).
- Values are typed by machine representation (`struct ctype`: i8/i16/i32/i64,
  f32/f64); signedness is in the op (`SDIV`/`UDIV`, `SLT`/`ULT`,
  `SAR`/`SHR`, `SEXT`/`ZEXT`, `SITOFP`/`UITOFP`, ...). Comparisons yield i32
  0/1. Integer constants are stored sign-extended from their width, floats as
  double bits (rounded to float for f32): use `ir_normalize()`. `ir_fold()`
  folds with exact C semantics at the operand width and **refuses** undefined
  cases (division by zero, INT_MIN/-1, bad shift counts, out-of-range
  float-to-int); never fold those.
- Control: Start (tuple) -> If -> CProj true/false -> Region/Loop merges, Phi
  input `i` belongs to Region input `i - 1`, Return nodes collected by Stop.
  Control nodes are never deleted by `kill()` (the parser holds the current
  control unpinned); `ir_prune_unreachable()` and `ir_simplify_control()`
  (end of each function) remove unreachable control, single-input Regions and
  empty if/else diamonds. `ir_region_remove_input()` drops a dead Region input
  together with the matching Phi inputs.
- Integer-only rules must check the type: float rules are restricted
  (NaN, -0.0), e.g. only `x * 1.0`, `x / 1.0`, and `==`/`!=` inversion.
- `ir_subsume(old, new)` replaces a node everywhere and re-optimizes its users
  (worklist via `idealize()`); it calls `ir->on_subsume` so holders of plain
  refs (the parser's bindings and pending snapshots) can follow. In debug
  builds an edge to a deleted node aborts with "internal error" (catches
  use-after-free of refs early).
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
  **Aliasing hazard**: two values the caller holds may be the *same* node
  (e.g. both operands of `(short)a != (unsigned short)a`). Before consuming or
  discarding one, pin the other. Every bug found by the fuzzers so far in the
  parser was a variant of this.
- Inside `ir.c`, rules use the `build_*` functions, which **never delete
  anything**; dropped operands are recorded with `drop()` and deleted once by
  `collect()` in the public `ir_unary`/`ir_binary`, which protects the result.
  Never call the public constructors or `ir_kill_if_unused` from rule code.
- Adding a node kind: add to `enum ir_op`, decide if it is `gvn_eligible`,
  write a `build_*`/constructor (with folding/rules where applicable), add a
  case to `ir_dump_dot()`, unit tests, and extend the fuzzer.

## Memory model (read before touching loads, stores or aliasing)

- Memory is a value of type `IRT_MEM`, threaded through the graph: Start's
  `Proj 0` is the initial state; `Store`, `Copy`, `Clear` and `Call` (via
  `Proj 1`) produce new states; `Load` reads one; `Return` takes the final
  one; merges get memory Phis. In the parser it is one more binding
  (`p->mem`, pinned, part of every snapshot; `set_mem()`).
- Loads, stores and calls keep a control input so a later scheduler can't
  hoist them above their guards. Volatile loads are `VLoad` tuples in the
  memory chain (never removed); volatile stores carry `IRF_VOLATILE`.
- Addresses are i64 values. `decompose()` gives base + offset: objects are
  `Slot` (stack) and `Global`; `object + variable` keeps the object with an
  unknown offset. `may_alias()`: distinct objects never alias; the same
  object aliases if exact offsets overlap (or any offset is unknown); a
  *foreign* pointer (Param, Load result, call result, constant) can't reach a
  *private* slot (one whose address never escaped). Anything else (Phis,
  arbitrary arithmetic) may alias everything.
- **Escapes** (`ir_escape()`) must be recorded whenever an address leaves the
  direct accesses: stored to memory, passed to a call, returned, converted to
  an integer, copied into a struct. Missing one is a miscompile.
- Peepholes in `ir_load`/`ir_store`: store-to-load forwarding, bypassing
  non-aliasing stores/copies/clears, calls (for private slots) and volatile
  loads; zeroed memory reads as 0; storing back a just-loaded value is a no-op.
  `ir_optimize_memory()` (end of function): dead overwritten stores and
  write-only private slots.
- Parser: only variables whose address is taken (prescan of `&name` in the
  body, `scan_address_taken`; not `&p->x` or `&p[i]`, which take what p
  points to), aggregates and volatile locals live in memory
  (`entity.in_memory`, `entity.addr` = slot or `entity.global`). Lvalues are
  lazy (`V_LVAL` + `value.addr`): `rvalue()` loads/decays at exactly the
  points C converts lvalues; `sizeof`, `&`, `++`/`--` and assignment targets
  use the unconverted value. Struct values are represented by their address;
  struct arguments are passed as the address of a copy, struct results through
  a hidden first parameter (`p->sret`).
- Static storage (`p->globals`, `p->symbols` for the IR's names): functions,
  objects, string literals (`.str.N`). Initializers are collected as items
  (`init_list`) and emitted as stores after a `Clear` (locals) or as bytes and
  relocations (static data, `emit_static_init`, constants only).
- Constant results from constructors are always turned back into immediates
  (`from_node`): a shared constant node may be deleted by its other users.
- Variable arguments: `VaStart` (ctrl, mem, ap, number of named Params) and
  `VaArg` (ctrl, mem, ap, type code) are opaque memory effects; the va_list
  object (`__builtin_va_list` = System V `struct __va_list_tag[1]`,
  `type_va_list()`) is always escaped. `ir->is_variadic` marks the function.
- VLAs: `Alloca` (ctrl, mem, size, align) returns a new address; a block
  that allocates saves the stack position (`StackSave`, first VLA of the
  block) and `StackRestore`s it at its end and on `break`/`continue` out of
  it (`vla_scope_*`). A VLA type (`TF_VLA`, never interned) keeps its length
  in the parser's `p->vlas[type.count]`, checked against `type.nparams`
  (the serial of the function); `size_value()` gives `sizeof` as a value
  (any array of a VLA is a VLA). Parameter lengths are parsed silently in
  the prototype (`proto_depth`) and evaluated on function entry
  (`eval_param_vlas`). Jumps into a VLA's scope are errors (`vla_jump_ok`).
- Bit-fields: `struct member` has `bit_offset`/`bit_width` (`MF_BITFIELD`)
  within a unit of the declared type at `offset`; values carry
  `bit_offset`/`bit_width` as lvalues; reads shift and extend
  (`load_bitfield`), writes are read-modify-write (`store_bitfield`). They
  read as `bitfield_type()` (int for narrow ones).

## Control flow beyond structured statements

- Labels (`struct label`, per function, by symbol in `p->label_of`): the
  prescan (`scan_address_taken`) counts the gotos to each label. Gotos
  before the definition are snapshots merged at it; if more gotos follow,
  the label becomes a Region with a Phi per variable (like a loop header)
  whose last input is an IR_NONE placeholder: each later goto fills it and
  appends a new one. The Phis are never simplified before the end of the
  function, and the placeholder is only removed by `ir_prune_unreachable()`
  (a label reached only by its own gotos would otherwise turn
  `x = Phi(x + 1)` into the cycle `x = x + 1`).
- Snapshots of gotos record the entity of each value (`decls`): variables
  whose scope the goto was not in are indeterminate at the label.
- A loop entered only through a label in its body (goto, or a `case` label:
  Duff's device) becomes a Region when its entry is pruned. Unreachable
  loops are still built when a label may follow (`label_ahead`).
- `ir_remove_dead()` (end of each function) deletes values nothing
  observable depends on, including dead cycles through Phis.

## Preprocessor (read before touching `pp.c`)

- Output = input text copied in chunks (`flush`, from `src.copy` up to the
  next expansion, directive or end of file), so unexpanded code keeps its
  columns. A directive leaves its line empty (newline kept); a skipped group
  copies nothing; an expansion is written token by token with spaces
  around. Whenever the output's lines stop matching the file's (skips,
  includes, multi-line invocations, backslash-newlines), `remap()` adds a
  line map entry, applied lazily at the next copy.
- Files are read once per process into `struct pp_cache` (line-spliced,
  with the splice positions kept so lines still count right), with what is
  known about them: `#pragma once`, the include guard (detected: `#ifndef X`
  first, nothing after its `#endif`). Macro state is per translation unit
  (`pp_run` starts from the predefined text and `-D`/`-U`, run as silent
  sources).
- Tokens (`struct ptok`) point into file texts or the arena; file tokens
  carry PF_FILE (and are never copied as tokens: the text is). Expansion is
  Prosser's algorithm with hide sets; expansions go on `pend` (a stack read
  before the file) for rescanning. Arguments are pre-expanded by
  `expand_list` (pending tokens only, `no_file`).
- Dependencies (for reusing header results later): each inclusion
  (`struct pp_include`) records the first lookup of each name whose macro
  did not come from inside it: tested (`#if`, `#ifdef`, `defined`, include
  guards), expanded (with the definition's hash), or absent (an identifier
  that was no macro). The main file records none. In the main file,
  identifiers that can't be macros (`maybe_macro`: first character and
  length of every macro ever defined) skip the name table.
- Fatal errors (missing include, unterminated comment, nesting) stop the
  translation unit (`out->fatal`, not parsed); other errors still parse.
- The address-taken prescan of the parser runs over the preprocessed text,
  so `&x` hidden in a macro is seen.
- `-E` output compared with `gcc -E -P` (whitespace-insensitive) on the C
  standard's examples (`tests/cases/pp_std_*.c`).

## Lexer / parser notes

- **Evaluation order**: never index a table with a call that may grow it
  (`p->syms.syms[symbols_intern(...)]`, `p->labels[label_index(...)]`): the
  array may be read before the call reallocates it. Compute the index first.
  This bug appeared three times; large headers expose it.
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
- `struct value` carries the C type, the source range (for diagnostics) and
  flags: `V_ICE` (integer constant expression, required for case labels,
  enum values, `_Static_assert`), `V_EFFECT` (for "expression result unused"),
  `V_ASSIGN` (for "assignment as condition"), `V_FLIT`. `var` is non-zero
  (entity index + 1) for an lvalue read straight from a variable.
- All arithmetic goes through `combine()` (binary operators: type checks,
  usual conversions, constant folding with overflow warnings, op selection)
  and `convert()` (C conversions incl. `_Bool`); implicit conversions with
  diagnostics through `convert_implicit()`.
- **Variables are not memory in Sea of Nodes**: a local is a name bound to the
  node holding its current value; assignment re-binds it (`bind()`). The scope
  stack is `p->ents` (`struct entity`: variables, typedefs, enumerators,
  functions); each symbol's `binding` is its innermost entity, so lookup is
  O(1). Tags (`enum`) have their own namespace (`p->tags`, `symbol.tag`).
  Bindings pin their nodes. A variable is in scope in its own initializer.
- **Control flow** (no AST): `snapshot_take()` copies the current function's
  variable bindings (from `p->fn_base`; snapshots never cover file-scope
  entities) at a split; `merge()` joins snapshots into a Region with a Phi per
  variable whose binding differs. Statement-local snapshots live in the arena
  (`arena_snapshot`/`arena_restore` around each construct); snapshots kept in
  break/continue lists (`snaplist_add`) are heap-allocated because they
  outlive nested statements. Loops create a header Phi per mutable variable
  (pinned until the back edge is set), then delete or simplify them in
  `loop_end()`. `for` steps are parsed after the body by saving and restoring
  the lexer (`save_lex`/`restore_lex`). `switch` dispatches through a chain of
  `==` tests; `default` gets a Region input filled in at the end
  (`CTRL_PLACEHOLDER`). `sizeof` operands and short-circuited operands are
  parsed in unevaluated mode (`begin_unevaluated`), which undoes their effects.
- `p->ctrl == IR_NONE` means unreachable code: still parsed and checked, no
  control nodes built.
- Grammar: `parse_declaration` → `parse_init_declarators` →
  `parse_function_body` → `parse_compound` → `parse_statement` →
  `parse_expression` (comma) → `parse_assignment` → `parse_conditional` →
  `parse_binary` (precedence climbing; `&&`/`||` in `parse_logical`) →
  `parse_cast` → `parse_unary` → `parse_postfix` → `parse_primary`. Recursion
  goes through `enter()`/`leave()` (capped at `MAX_NESTING`).
- Trial parses run with `p->silent` (diagnostics counted in `p->silenced`,
  not printed), e.g. `_Generic`'s `default` and VLA lengths in prototypes.
- Functions on the recursive expression path must keep their stack frames
  small (the nesting limit is 2048 and ASan triples frame sizes): use
  `tname(p, t, NULL)` (rotating parser buffers), not `char buf[128]` locals,
  and parser-owned buffers for large scratch data.
- **Diagnostics** must be precise and helpful; follow clang's wording for
  similar problems. `error_tok`/`error_at`/`error_value` (a value's source
  range) report without resynchronizing; `error_expected()` /
  `expect_closing()` (adds a "to match this '('" note) / `expect_semicolon()`
  (points right after the previous token) resynchronize with
  `parser_sync()`; file-scope errors use `sync_top()`. `warning_at` honours
  `-w`/`-Werror`; `note_at` attaches context (previous definition, declared
  here) and is suppressed with its warning. Aim for exactly one diagnostic per
  real problem: unsupported constructs are reported once and skipped
  (`skip_derived`, struct bodies), unknown type names declare as `int`, failed
  initializers still declare the variable. Every new diagnostic gets a golden
  case under `tests/cases/diag_*.c`.

## Code generation (read before touching `cg.c`, `x86.c`)

- Per function, right after parsing (`cg_function`, called from the
  driver's callback): `build_cfg` (blocks from control nodes, reverse
  post-order, Cooper-Harvey-Kennedy dominators, loop depths), `schedule`
  (Click's global code motion: pinned nodes stay, floating values go to
  the latest block under the earliest legal one with the smallest loop
  depth; memory anti-dependences via `ir_may_clobber`), then the target's
  `isel` into machine IR, `regalloc`, the target's `emit`. Per-function
  data is in `g->arena`; the target hooks (`struct target`) are all a new
  target needs: registers per class, isel, emit, move, swap, jump.
- A division that may trap (non-constant or zero divisor) is never value-
  numbered with another (`may_trap` in `ir.c`) nor hoisted by the
  scheduler, and neither is anything computed from it.
- Machine IR is SSA on virtual registers (`VREG0`+); physical registers
  appear only as fixed constraints (`fixedv`: a vreg allowed one
  register). Calls, returns and entry move values with `MOP_PCOPY`
  parallel copies to/from fixed vregs. Two-address instructions are
  `MF_TIED` (`fix_tied` copies a source that is still live).
- Register allocation (SSA-based, no interference graph): liveness
  (bitsets, one reused buffer), constraints (forbidden registers from
  clobbers and live fixed registers, collected per value through time-
  stamped events, and propagated through tied pairs), `check_pressure`
  (spill everywhere: cheapest values until every point fits the
  registers), `insert_spills` (only the values spilled in this round;
  a value whose definition the target says is `rematerializable` -
  constants, static/slot addresses, GOT and .rodata loads - is computed
  again before each use instead of stored), `forward_hints` (a value
  copied into a fixed register is hinted to it; copies and Phi inputs get
  an affinity for their destination's register), `assign` (greedy in
  dominance order with hints; a failure spills the cheapest value holding
  a register the failing one could take, and goes on with the next block,
  then the round restarts), out of SSA (`lower_moves`: Phis become
  parallel moves on split critical edges, cycles broken with `swap`).
  Plain register copies from isel are `MOP_COPY` (coalescable), not
  target moves.
- **`cg_vreg()`, `cg_insert()`, `cg_slot()` reallocate their arrays**:
  never hold a `struct vreg *`/`struct minst *` across them (copy the
  struct, or re-fetch). The fix_tied use-after-free was this bug.
- x86 isel folds addresses into operands (`fold_address`: base + index *
  scale + disp, rip-relative statics, frame slots) and computes which
  nodes need a register (`compute_value_uses`, a worklist from roots).
  Pseudo-instructions with internal branches are expanded by the encoder
  (`X_U2F`, `X_F2U`, `X_VAARG`, `X_VAAGG`, `X_VASTART`, `X_X87`).
- System V ABI: `classify` implements the eightbyte merge of 3.2.3
  (INTEGER over X87: a union of `long` and `long double` goes in
  registers); structs returned in registers are built in the callee's
  own copy (`sret_slot`); `al` is set for variadic calls; `va_list` is
  the real `__va_list_tag` (register save area in the prologue).
- `long double`: IR type f80 (`IRT_FLOAT`, 80 bits). Its constants don't
  fit the 8-byte payload: they are indices into an interned table in
  `ir.c` (`ir_float_value`/`ir_float_bits`/`ir_float_bytes`; index 0 is
  +0.0), folded with the host's long double (an x87 host is required
  for now, `_Static_assert`ed). In the backend f80 values live in xmm
  registers as their 16 bytes (moves, spills and Phis treat them like
  other floats); every operation is one `X_X87` instruction that goes
  through a scratch slot onto the x87 stack and back, so the x87 stack
  is empty between instructions (except st0 between `X87_RET` and the
  return, and between a call and its `X87_POP`, emitted even when the
  result is unused).
- Frame: without `alloca`/VLAs, no frame pointer: slots are
  rsp-relative (outgoing arguments at the bottom), rsp 16-aligned after
  the prologue, rbp is a sixth callee-saved register; leaves with a frame
  of at most 128 bytes use the red zone (no rsp adjustment). With
  `alloca` (or `-fno-omit-frame-pointer`) rbp-based as before;
  `-mno-red-zone` for kernel code. Slots aligned beyond 16 get room to be
  rounded up and are addressed through a register computed in the entry
  block (`x->aligned`).
- `switch`: the parser builds the dispatch at the end of the statement
  (`switch_dispatch`), when all case values are known: sorted cases are
  grouped into clusters (a run of 4+ cases covering at most 3x their
  number of values becomes a `JumpTable` node: one unsigned range test,
  then an indirect jump; holes go to no match), searched with a binary
  tree of `<` tests, single cases in chains of up to 3. Each case label
  is a Region with a placeholder input (like `default`). `JumpTable`
  (ctrl, index, table constant in `ir->tables`) has one CProj per
  target; blocks have any number of successors; x86 emits a .rodata
  table of 32-bit offsets (`PC32` relocations against .text, added once
  the blocks are placed).
- Splitting around calls (`split_calls`, before allocation): a float
  (no callee-saved xmm) live across a call is stored before it and
  reloaded after it into a new register; uses then read the definition
  that reaches them, with Phis where both do (SSA repair, Braun et al.;
  trivial Phis removed). Work is proportional to the variables' places.
- Layout (`layout`, after out-of-SSA): small blocks a predecessor jumps
  to are duplicated into it (`tail_duplicate`), jump-only blocks are
  threaded away, blocks are chained to fall through within loops, loops
  whose header only tests are rotated. Emission: branches in loops never
  cross or end on a 32-byte boundary for the processors with Intel's
  JCC erratum (`-march=`/`-mtune=` skylake..cometlake, or `native` on
  one: `x86_tune`; multi-byte nops; off for generic x86-64); branch relaxation in
  two passes (rel8 where the previous pass says it fits, verified).
- In-block order and anti-dependences: a load goes before a later
  producer that may write what it reads, except one its address depends
  on (`after_producers`): it was built after it, so its memory state
  skipped the producer only where they were proven apart (a slot still
  private then; `ir_may_clobber` sees its final escape). Ignoring that
  made a cycle that dropped a Clear's order (`run_sched_antidep.c`).
- Unreferenced local functions (static, header `static inline`s) are
  dropped from the object before it is written
  (`obj_drop_unused_functions`): reachable from global functions and
  other sections' relocations, through the functions' own; .text is
  compacted. Jump table relocations (against .text) carry their
  function (`obj_reloc.owner`) to move or go with it; dropped symbols are
  `OBJ_DEAD`, not written.
- A Copy of a small object (up to 32 bytes) whose memory state is a
  Clear of it then stores into it (an initialized struct, a compound
  literal) becomes those stores at the destination, plus zeros for the
  rest (`known_contents` in `ir_copy`); the object is then write-only.
  The source of a struct copy is not escaped (its contents move, not its
  address).
- After allocation (`forward_reloads`): within a block, a reload of a
  spill slot whose value is still in the register it was stored from (or
  reloaded into) becomes a register move, or nothing. Only spill slots
  (no pointer reaches them); any operand that may be written and calls'
  clobbers end what a register is known to hold.
- x86 isel: `x * 2^k` is a shift; a load used only by an extension is
  read by it (`movzx r, [m]`); Copy/Clear addresses fold into operands.
- Rematerializable values (addresses, float constants) are scheduled like
  other values when that takes them out of a loop without calls, else
  computed at each use (`kind` K_REMAT).
- Load folding (`fold_choice`/`foldable_load` in x86.c): a load with a
  single user in the same block, with nothing that writes memory
  scheduled in between, becomes the user's memory operand (ALU, float
  arithmetic, integer compares, also a compare fused into its only If).
  Addresses fold constant offsets onto a register base even when the
  whole address can't be one operand (`bodies + i*56 + 24`). Compares
  with a constant on the left are mirrored (`cmp x, imm`). TLS is initial-exec (`GOTTPOFF`), global data
  goes through the GOT (`REX_GOTPCRELX`, relaxed by the linker), calls
  are `PLT32`.
- Output must not depend on the host compiler: the parser builds at most
  one node per statement where order matters (C leaves the evaluation
  order of call arguments unspecified, so `f(ir_const(...),
  ir_const(...))` numbers nodes differently under GCC and xcc).
  Bootstrap check: xcc built by GCC and xcc built by xcc must produce
  byte-identical objects for xcc's own sources.

## RISC-V

- `--target=riscv64-elf` builds freestanding RV64 objects. Use
  `--target=riscv64-linux` for freestanding static programs that use Linux
  syscalls. This also defines the Linux preprocessor macros. Neither mode
  searches the host's libc headers.
- `-march=rv64im` is the default. Explicit ISA strings accept I, M, A, F,
  D, C, V, Zicsr, Zifencei, Zba, Zbb and Zbs. G expands to IMAFD, Zicsr
  and Zifencei. Without M, integer multiplication and division use
  inline software sequences. A, C
  and Zbs are available to assembly sources. The C backend emits I, M, F,
  D, Zba, Zbb and V instructions.
- `-march=rva22u64`, `-march=rva22s64`, `-march=rva23u64` and
  `-march=rva23s64` select the matching subset of those ISA features.
  `rva22` and `rva23` alias their user-mode profiles. V is enabled in
  the RVA23 profiles. An optional extension can follow a profile name,
  for example `-march=rva22u64_v`. Zba fuses address scaling with addition and Zbb lowers bit builtins to native instructions.
- V enables RVV 1.0 strip-mined copies and clears of aggregates of at
  least 32 bytes. Code obtains the runtime vector length from `vsetvli`.
  `-mgeneral-regs-only` keeps these operations scalar for kernel code.
- Both targets use the LP64 soft-float psABI. With F or D, scalar floating
  arithmetic uses FP instructions and passes bit patterns in integer
  registers. The backend supports integer and aggregate arguments and
  results, variadic functions, over-aligned stack objects and VLAs.
  LP64D, binary128 `long double` and general RVV loop vectorization
  are pending.
- xcc emits ELF objects directly, including ISA attributes, paired
  PC-relative address relocations and direct-call relocations. Clang
  assembles `.S` files and drives LLD for static executable links.
  For a build description, select `xcc_target(k, "riscv64-elf")` and
  use `xcc_flag(k, "-march=rva23s64")` if desired. `xcc_kernel` also
  applies `-mgeneral-regs-only`.
- Run `make check-riscv` with Clang, LLD, llvm-objdump, and
  `qemu-riscv64` with RVA22/RVA23 CPU models. For differential coverage,
  use `tests/fuzz.py --riscv 500 42`.

## Kernel code

- Use `--target=x86_64-elf -mno-red-zone -mgeneral-regs-only` or
  `--target=riscv64-elf -mgeneral-regs-only`. On RV64, select an ISA with
  A for atomic read-modify-write operations and Zicsr for CSR access.
- `<stdatomic.h>` supports naturally aligned 1-, 2-, 4- and 8-byte integer
  and pointer atomics, including `atomic_flag`. Both `_Atomic T` and
  `_Atomic(T)` work. Plain reads, writes and compound updates of atomic
  objects use sequential consistency. The scalar GNU `__atomic_*_n`,
  `__atomic_fetch_*`, and fence builtins work with ordinary storage too.
  Consume is lowered as acquire. Weak compare-exchange may use the strong
  implementation. Atomic floating-point and aggregate types are pending.
- `NODE_ATOMIC` threads control, memory and an instruction descriptor
  through a single ordered IR operation, including fences and kernel
  instructions. Ordinary accesses cannot move past it. x86 emits MOV,
  XCHG, LOCK arithmetic or CMPXCHG as appropriate. RV64 uses FENCE, AMOs
  and constrained LR/SC loops, with masked word updates for subword RMW.
- `<xcc/kernel.h>` exposes interrupt masking, CPU relax, wait and I/O
  fences, x86 port I/O, control registers, MSRs and INVLPG, plus RV64 CSR
  operations, SFENCE.VMA and FENCE.I. A literal zero passed to
  `xcc_sfence_vma` selects the architectural wildcard for that operand.
  `__asm__ __volatile__ ("" ::: "memory")` emits a compiler-only barrier.
- `XCC_INTERRUPT` on x86 takes a hardware-frame pointer and an optional
  unsigned 64-bit error code. It requires both kernel code generation
  flags. `XCC_MACHINE_INTERRUPT` and `XCC_SUPERVISOR_INTERRUPT` on RV64
  take no parameters and require `-mgeneral-regs-only`. Wrappers save
  caller-saved registers and call the C body under the normal ABI, then
  use IRETQ, MRET or SRET. On RV64 the entry stack must already be a valid,
  aligned kernel stack. Stack switching and nested trap CSR management
  belong to the kernel's entry code.
- RV64 `_Thread_local` uses the local-exec ABI. The kernel or runtime must
  initialize `tp` and copy the TLS template for each context. x86
  continues to use its existing FS-based initial-exec TLS.
- `make check` includes a native contention test and synthetic x86
  interrupt frames. `make check-riscv` runs atomics and TLS under QEMU
  user mode. `make check-riscv-system` boots a bare image and checks
  CSR access, interrupt masking, two-hart locking and machine- and
  supervisor-mode trap round trips.

## Inline assembly, ELF sections, and debugging

- Statement-level `asm`, `__asm`, and `__asm__` accept GNU basic and
  extended templates. A declared C identifier named `asm` retains its
  ordinary meaning. Extended templates support numbered and named operands,
  `%%`, and `%=`. Use `r` for integer and pointer registers, `m` for
  addressable memory, and `i` or `n` for integer constants. `i` and
  `s` also accept non-TLS symbol addresses. x86-64 also
  accepts `a`, `b`, `c`, `d`, `S`, `D`, and `q`. Outputs support
  read-write, early-clobber, and matching operands. The clobber list
  accepts registers, `cc`, `memory`, and x86 `redzone`. Assembly
  statements are ordered memory effects. `asm goto` uses `%lN` and
  `%l[name]` to reach C labels through local assembly exit stubs.
- Nonempty templates use Clang's integrated assembler with the selected
  target. xcc imports the assembled code and its relocations into the
  function's ELF section. RV64 fragments use `.option norelax` to keep
  their size fixed. File-scope asm, floating-point operands,
  comma-separated constraint alternatives, and templates that emit
  bytes in other sections are pending. Separate `.S` files remain
  available for these cases.
- Apply `__attribute__((section(".init.text")))` to a function
  declaration or a static-storage object. Named sections derive their
  ELF flags from the declarations. `.bss.*` and `.tbss.*` use NOBITS
  and require zero initialization. Linker scripts control final placement.
  Whole-project pruning is disabled when templates or section attributes
  can introduce references outside the C graph.
- `-g` emits DWARF 4 line tables, function ranges, types, globals,
  parameters, and stack locations for function-scope locals. It keeps a
  frame pointer and emits `.debug_frame` unwind rules for ordinary
  function prologues and epilogues. Nested local scopes, inlined call
  sites, and unwinding across interrupt entry wrappers are pending.
  `-g0` disables debug output. Run `make check-toolchain` with
  `llvm-dwarfdump`, `readelf`, and the RV64 linker and QEMU tools.

## IR optimizations at the end of each function

- `ir_strength_reduce` (after dead code removal): per Loop node, basic
  induction variables (`phi = Phi(loop, init, phi + c)`); `sext(i)` of a
  32-bit counter whose top test (`i < n`, signed; `zext` with unsigned)
  guards its increment by 1 becomes a 64-bit counter and the test is
  made on it (the narrow one dies); `iv * k` (k invariant, not 1/2/4/8)
  and `iv + invariant` (the iv used only there) become induction
  variables of their own. Invariance is asked on demand
  (`sr_invariant`, memoized in the marks).
- `ir_hoist_calls` can move a direct call to an already-defined static
  integer function before a loop. Its graph must prove it only reads memory.
  The argument values and incoming memory must be invariant, and the entry
  comparison must prove the first iteration runs so faults stay guarded.
- The x86-64 selector pairs adjacent double stores with matching expression
  trees (straight-line SLP vectorization). It emits two-lane SSE2 arithmetic,
  scalar broadcasts and unaligned 16-byte loads/stores. The check uses the
  final schedule to exclude volatile accesses and potentially overlapping
  reads between stores. Each lane keeps its original operation order.
- x86-64 lowers unsigned 32/64-bit constant division with reciprocal
  multiplication and shifts. Signed division by a positive power of two
  biases negative dividends to preserve rounding toward zero. The allocator
  can exchange commutative operands to reuse a dying input register. After
  allocation, simple register-only assignments on two loop branches with a
  common successor can become a conditional move.
- Inlining (`ir_save`/`ir_inline`): after a function is finished, its
  graph is saved if small (`INLINE_LIMIT` operations, `inline_cost`:
  constants, projections, Regions and Phis are free; `-finline-limit=`;
  not variadic, no alloca) and instantiated at later direct prototyped
  calls through the normal constructors (so it folds with the
  arguments: constant Ifs take one way, calls made direct are inlined in
  turn up to depth 4, via `ir->inline_lookup`). Larger limits grew xcc
  itself faster than they sped it up. A result may be an argument node:
  the caller pins it before releasing the arguments.
- Jump threading (`ir_thread_jumps`, after `ir_simplify_control`): an If
  on a Phi of its own Region whose other users are none (`a && b`,
  `a || b`): the inputs that are constants go straight to their side, the
  others keep a smaller If. Booleans: `x != 0`/`x == 0` of a value known
  to be 0/1 (`is_boolean`: comparisons, `_Bool` truncations, Phis of
  them; a Phi missing an input is not known) are `x`/`x ^ 1`.
- Bit builtins (`__builtin_ctz/clz/popcount[l|ll]`, `bswap16/32/64`,
  `__builtin_expect`): `NODE_CTZ/CLZ/POPCNT/BSWAP`, folded (ctz/clz of 0
  never), bsf/bsr/bswap; popcnt with `-march` (not `-mtune`) for a
  processor that has it (`g->popcnt`), else bit-parallel sums.
- `sqrt`/`sqrtf` (the library's): `FSqrt` and the call only when the
  result is NaN, so negative inputs still set `errno`. A square or sum of
  squares needs only `FSqrt`. `-fno-builtin` keeps the library call.

## eXtended C: modules (read before touching names or `import`)

- A module is one `.xc` file, `a/b.xc` for `a::b`, which starts with
  `module a::b;` (required: compiled on its own it must know its name;
  checked against the import path). Its file-scope declarations
  (functions, objects, typedefs, tags, enumerators) are `a::b::...`;
  C headers it `#include`s stay plain C (`printf` is `printf`). Non-static
  is public, static private. `import a::b [as x];` makes `a::b::name`
  (or `x::name`) usable; there is no `using`. Unqualified names in a
  module's file find a local first, then the module's own name, then
  file scope. Link names are mangled `a__b__name`, so C can call them.
  Import cycles are errors.
- Preprocessor (`module_line`): in `.xc` files, an `import` line reads
  `a/b.xc` (searched like `"a/b.xc"`, once per translation unit, fatal
  if missing; a module on the include stack is a cycle) right after the
  statement, which stays in the text for the parser. The module's own
  macros are dropped at its end (`src.saved_macros`); its C headers'
  macros stay, like their include guards. `src.module`/`named`: the
  module line must come and match.
- Parser: in an imported module (`imported_at`: an `.xc` diag file
  other than file 0, the translation unit's own) only declarations
  count: a function definition declares its prototype and its body is
  skipped (`skip_group`), an object's initializer is skipped as tokens
  (`skip_import_initializer`) and it is declared extern, static
  definitions are not declared at all.
- Programs need the modules they import: the driver compiles the `.xc`
  files a file read (`compile_deps`) when it links; `xcc build` adds them
  to the artifact as library code (`add_imports`, from the summaries'
  `imports`; the first phase repeats for them).
- Lexer: `a::b::c` (blanks allowed around `::`) is one
  TOKEN_IDENTIFIER spanning the text (`::` is one pp punctuator, as in
  C23). Parser: `is_qualified`, `qualified_symbol` (first part: the
  file's alias or a top-level module), `decl_symbol` (what a declaration
  binds), `lookup_symbol` (with the module fallback); every ordinary and
  tag name goes through them (members and labels don't). Qualified
  symbols are (module, name) pairs in the symbol table
  (`symbols_qualify`, `symbol.module`), no strings are built. A name's
  module comes from the file its token is in (`file_at`: the line map),
  per diag file (`file_module`, `file_kind`); `has_modules` keeps plain
  C on the old path. `global_name`/`link_name` give the object names;
  functions are emitted by their global's name.
- Tests: `tests/cases/*.xc` (run.sh runs them too), modules under
  `tests/cases/modules/`.

## eXtended C: slices

- `[](T)` is a slice of a complete, fixed-size object type `T`. It has
  the layout and calling convention of a record with `T *ptr` followed
  by `size_t len`. A slice can be copied, passed, or returned by value.
  Use `{ .ptr = p, .len = n }` to initialize one from a pointer and count.
- `a[lo:hi]` creates a view of the half-open range `[lo, hi)`. The lower
  bound defaults to zero. For an array or a slice, the upper bound
  defaults to its length. A raw pointer requires an explicit upper
  bound, and the caller must ensure its storage covers the range.
  Invalid ranges and out-of-range slice indices trap at run time.
  Slices borrow their storage, which must outlive every access.
- Initialization, assignment, calls with a prototype, returns, and
  explicit slice casts can convert an array to a compatible slice.
  `[](const char) s = "hello";` borrows the literal and sets `s.len` to
  five. The same rule applies to wide and UTF literals using their
  element types. Only the appended terminator is excluded, so embedded
  NULs count. Conditional expressions selecting between literals of
  the same element type carry the selected length into a slice context.
  Ordinary C string and array contexts use the C rules.

## The build system (read before touching `project.c`)

- `xcc build [step...] [-Dname=value] [-j N] [-v] [--clean]` in a
  directory with a build.c. The runner (build.c + lib/xcc_build.c,
  compiled through the object cache, linked by `cc`, kept in
  `.xcc-cache/runner/` by their objects' keys) is run with a graph file
  and the `-D` values; it writes the graph as tab-separated records (see
  the comment of lib/xcc_build.c), which `read_graph` reads.
- Object cache: a manifest (`.xcc-cache/m/<key>`) per (compiler, flags,
  include dirs, defines, source path and contents); it lists every file
  the compilation read (`compile_deps`: from the preprocessor's
  inclusions) with size, time and contents' hash, and the object
  (`.xcc-cache/o/<key>.o`, the key also covering every file read). A hit
  needs every file's contents unchanged (`file_now`: hashed once per
  build). The compiler is identified by the hash of its own binary.
  Not tracked yet: headers that would be found earlier in the search
  path if they appeared, and `__DATE__`/`__TIME__`.
- Whole projects (default; `-fno-whole-project` per artifact): two
  phases. First every file's summary (front end only, no code): the
  graphs of its functions other files may inline (`ir_save`d, small,
  `ir_saved_exportable`: no symbol of internal linkage, string literals
  included) and the external functions it calls; cached like objects
  (`.xcc-cache/s/`). Then the objects, each compiled with its artifact's
  table (its files' and linked libraries' graphs, by name; a name defined
  twice: none), its key extended by the hashes of the graphs it may use
  (`object_key`): changing an inlined function recompiles its callers.
  Graphs cross translation units by name (`ir->symbol_lookup` maps or
  declares the symbol; same-unit graphs keep their indices,
  `inline_owner`) and keep long double constants as bytes (the constant
  table is per thread); serialization (`ir_saved_serialize`) is field by
  field (struct padding would make the bytes, hence the keys, differ).
- Only what is used (`reach`, between the phases): summaries also list
  each definition (function, object, incl. statics and string literals)
  with the symbols it refers to (functions: Global nodes of the final
  graph, after inlining; objects: relocations; `refs_function`/
  `refs_global` in compile.c), and assembly files are assembled in the
  first phase so their undefined symbols are roots (`undefined_symbols`
  reads the ELF). Per program: roots are its own sources' external
  definitions (always built whole: the system or a linker script may
  want any of them) and assembly's uses; library code (`xcc_package`
  sources, `pkgsource` records; static libraries of the build that are
  not installed) gets a keep set (union over the programs linking it,
  in the object key); compile.c skips what is not in it (`keep`). A
  library linked by a `-fno-whole-project` program or one with opaque
  linker references is built whole (`vetoed`).
- Targets: `xcc_kernel` = an executable with `--target=x86_64-elf
  -mno-red-zone -mgeneral-regs-only`; `xcc_target`, `xcc_linker_script`
  (`-T`, its contents in the link key: file arguments are hashed). A bare
  target links `-nostdlib -static -Wl,--build-id=none`. `.s`/`.S`
  sources are assembled by `cc -c` (with the artifact's -I/-D; `.S`
  dependencies from `-MD`), have no summary. `xcc_step_command` runs any
  program in order with the step's runs (`run.artifact == UINT32_MAX`).
  Code is position-independent (rip-relative, GOT relaxed by the linker),
  so a kernel links at any address within ±2 GB of itself.
- Archives (`ar`) and links (`cc`) are redone only when their command or
  an input file changed (`.xcc-cache/link/`). Libraries come before the
  executables; an executable links its libraries' system libraries.
- Threads: POSIX threads (not C11 threads: sanitizers only see pthreads).
  What compiling shares or keeps globally must be thread-safe: the
  `pp_cache` (a mutex around lookups and what is learnt about a file:
  `#pragma once`, include guards), the long double constant table
  (`_Thread_local`, freed by `ir_thread_cleanup`), no `localtime`-style
  static buffers. Each job's diagnostics go to its own `open_memstream`
  and are printed whole. Check with `-fsanitize=thread` on a parallel
  build of xcc itself.

## Code style

- Tabs; function opening brace on its own line; `snake_case`; types as
  `struct foo` / `enum foo` (typedefs only for scalar aliases like `ir_ref`).
- Use `utils.h` typedefs (`u32`, `usize`, `i64`, ...). Prefer `u32` for
  indices/offsets/sizes inside compiler data structures to keep them compact.
- Enum constants prefixed by kind: `TOKEN_*`, `NODE_*`, `TY_*` (C types),
  `IRT_*` (IR types), `TC_*`/`TF_*`/`Q_*` (type classes, flags, qualifiers).
- File-local helpers are `static`; header guards `#ifndef FOO_H`.
- Strict C11 (`-pedantic`): no GNU extensions. Use `<inttypes.h>` macros
  (`PRIu32`, `PRId64`) for printing fixed-width integers.
- Allocate with `xmalloc`/`xrealloc`; don't add per-node/per-token `malloc`.

## Commits

History uses short lowercase messages, optionally with a conventional prefix
(`feat: implemented initial lexer`). Keep commits focused. License is
BSD-3-Clause (`LICENSE`).

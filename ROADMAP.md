# Undalang Roadmap and Design Direction

## 1. Introduction

**Undalang** is a general-purpose programming language focused on one idea:

**Easy to start with, powerful when you need control.**

It should feel clean and readable for beginners, while leaving room for advanced capabilities such as typed functions, structs, memory control, pointers, and C interoperability as the language matures.

Example beginner-style code:

```unda
let name = "Mehmet Hamza"
print("Hello", name)
```

Unda is meant to begin as a practical language for:
- scripts and automation
- file/data processing
- small CLI tools
- simple app logic and game scripting

The current focus is small native desktop apps, see phase 7.

---

## 2. Core Philosophy

1. **Readable first**: syntax should stay clear and concise.
2. **Practical minimalism**: small, useful feature set before complexity.
3. **Progressive power**: advanced control should be added in layers.
4. **No “toy language” trap**: early versions should already solve real problems.

---

## 3. Language Highlights

### Pipeline operator

Data-flow should stay readable:

```unda
"hello world"
    |> split(" ")
    |> map(upper)
    |> join("-")
    |> print
```

### Pattern matching

```unda
match value {
    0 -> print("zero")
    1 -> print("one")
    _ -> print("something else")
}
```

### Safe, explicit error handling

Unda should favor explicit, composable error handling (Result/`?`-style propagation) rather than hidden exception-heavy flows or unsafe manual patterns.

---

## 4. Implementation Language and Build Model

Undalang implementation should be written in **Go (Golang)**.

The first stable compiled strategy should target native executables through a **C backend**:

`.unda source`  
`→ lexer`  
`→ parser`  
`→ AST`  
`→ semantic analysis`  
`→ type checking`  
`→ C code generation`  
`→ GCC/Clang`  
`→ native executable`

Generated C is an internal backend target, not the user-facing language.

Planned future backends:
- LLVM IR backend
- direct native code backend

---

## 5. Development Roadmap

### Phase 0 — Foundation (bootstrapping) ✅
Goal: build the minimum language toolchain and execution loop.

Deliverables:
- lexer
- parser
- AST definitions
- evaluator/interpreter
- scoped environment
- core built-in functions
- REPL
- file execution (`unda run file.unda`)

Success criteria:
- simple expressions/statements run correctly
- variables and basic control flow work
- REPL and script mode are stable enough for daily language development

---

### Phase 1 — Practical Scripting Language ✅
Goal: make Unda useful for real small tools/scripts.

Deliverables:
- user-defined functions
- arrays/lists
- maps/dictionaries
- match expressions
- pipeline operator (`|>`)
- module/import system (basic)
- file I/O primitives
- standard library v1:
  - strings
  - arrays
  - maps
  - JSON
  - math
  - time
  - process/shell utilities

Success criteria:
- users can write non-trivial automation and data-processing scripts
- module boundaries and package layout are clear and predictable

---

### Phase 2 — Compiled Core (C backend) ✅ (foundation)
Goal: transition from interpreter-first to production-style compiled output.

Status:
- `semantic` package: symbol resolution, scope validation, and a kind-based type check (`unda check`)
- `compiler` package: C code generator plus an embedded C runtime (`unda build`, `unda run --native`)
- `diag` package: `file:line:col` diagnostics with source excerpts; runtime errors carry positions in both backends
- differential tests keep the interpreter and native output identical
- conservative mark-and-sweep garbage collector in the C runtime
- before phase 3: `//` comments, `while`/`for` loops with `break`/`continue`, destructuring `match` patterns with guards, character-based strings
- open items: `time.format` in the C runtime

Deliverables:
- semantic analysis pass
- symbol resolution and scope validation
- type checking foundations
- C code generator
- compiler CLI (`unda build`, `unda run`)
- GCC/Clang integration for native binaries
- source span mapping for diagnostics

Success criteria:
- compiled programs run correctly on major platforms supported by Go + C toolchains
- diagnostics include clear file/line context
- generated C remains internal and replaceable

---

### Phase 3 — Stronger Type System and Performance ✅
Goal: improve safety and correctness while preserving readability.

Status:
- optional type annotations on `let`, parameters and return types (`fn add(a: int, b: int) -> int`), checked statically where provable and at runtime in both backends
- the checker uses annotations as type information, so typed code gets more static errors
- `ok(v)`/`err(e)` result values, `ok(...)`/`err(...)` match patterns and the `?` operator, in both backends
- `try_` versions of the builtins that can fail at runtime (`try_read_file`, `try_write_file`, `try_append_file`, `json.try_parse`, `process.try_run`, `shell.try_run`)
- fixed a native GC bug where an inlined program body could keep values above the scanned stack range
- C backend optimizations: integer arithmetic and comparisons inline with a tag check (the generic path only runs, and only sets the error location, when the operands aren't both ints), direct calls to functions bound once with `fn`, and folding of constant integer expressions
- interpreter optimizations: small slice-based scopes instead of maps, no scope for blocks that declare nothing, shared small integers
- diagnostics suggest close matches for unknown names, module members, type names and standard modules (`did you mean "upper"?`)
- deferred to Phase 4: element types such as `array[int]`. checking them at runtime means walking the whole collection on every typed assignment, and they belong with user-defined types and generics

Benchmark results (fib(30), counting primes below 200000, map/filter/reduce over 1M ints), compared with the start of the phase:
- native: 36 → 11 ms, 141 → 20 ms, 57 → 55 ms (C: 2, 13, 11 ms; Python 3.14: 98, 936, 140 ms)
- interpreter: 1668 → 706 ms, 3258 → 1556 ms, 899 → 431 ms

Deliverables:
- optional type annotations
- richer type checker
- typed functions and return types
- improved error propagation model (`Result`/`?` style)
- optimization passes (early and conservative)
- improved compiler diagnostics and tooling

Success criteria:
- typed and untyped styles can coexist with clear rules
- common classes of runtime errors are caught at compile time

---

### Phase 4 — Systems-Level Capabilities ✅
Goal: progressively add low-level control for advanced users.

Status:
- structs: `struct Point { x: number, y: number }`, positional and named construction, field access, struct names as types, field assignment that copies (`p.x = 1`, also for map keys), checked statically and at runtime in both backends
- C FFI: `extern "lib" { fn name(a: i32) -> f64 }` with integer, float, bool and cstring types, checked conversions, linking by library name or path. native backend only for now; the interpreter would need cgo or a dlopen library such as purego
- opaque pointers: `ptr` in extern signatures and annotations for handles C gives out (`FILE *`, library objects). Unda code holds, compares and passes them back, nothing more; NULL is nil. this is the deliberately narrow pointer story: Unda values stay values, raw memory stays on the C side
- element types: `array[int]`, `map[string, array[Point]]`, nested and with structs. checked statically from literals, indexing and for loops, and at runtime element by element, naming the first element that doesn't fit
- C structs: `struct` inside an extern block gets a C layout and passes to and from C by value, nested structs included. the Unda side is an ordinary struct, conversions are checked field by field
- manual memory, carefully scoped: the `mem` module's buffers are malloc'd memory with a known size, freed only by `mem.free`. typed reads and writes at byte offsets are bounds checked, use after free and double free are runtime errors, and a buffer passes to C as a `ptr`. buffers are the one mutable value in the language, on purpose
- low-level modules: `bits` (and, or, xor, not, shifts, popcount on 64-bit ints) and `os` (exit codes, exists, is_dir, list_dir, mkdir, remove, cwd, getpid, with try_ variants for the ones that can fail). os.exit unwinds through the interpreter as a signal, so callbacks and the REPL see it like the native exit
- left for later: calling C from the interpreter (needs cgo or a dlopen library), pointers inside Unda itself (deliberately not planned, see above)

Potential deliverables:
- structs and user-defined data layouts
- pointers/references
- manual memory-control primitives (carefully scoped)
- C FFI
- low-level modules for systems integration

Success criteria:
- advanced features are opt-in and do not harm beginner experience
- interoperability and control features are reliable and well-documented

---

### Phase 5 — Backend Expansion
Goal: make compilation architecture backend-agnostic.

Status:
- backend layer: the `backend` package puts interp and native behind one interface, `unda run --backend=...` picks one, and the differential tests compare them
- bytecode VM, removed: a `vm` package compiled the analyzed program, with the checker's frames and slots, to a stack machine. operators, builtins and type checks are the interpreter's Go code, so behavior matches by construction. int fast paths, plain stores for proven assignments and reused frames for calls nothing captures make it 2.4-3.4x faster than the tree walker (fib(30) 205 ms against 692, Python 3.14 takes 99). it was dropped again: every language feature had to be written three times, and it sat between the interpreter (instant start, the REPL, the reference the tests compare against) and native (much faster, the only one with C calls) without being needed by either. native is the performance backend now
- not started: the LLVM and direct native backends. neither clang nor llc is installed here, and the C backend already produces native code through cc

Deliverables:
- backend abstraction layer in compiler architecture
- optional LLVM backend
- optional direct native code backend

Success criteria:
- front-end and semantic phases are shared cleanly across backends
- backend choice can be configured without language-level fragmentation

---

### Phase 6 — Usable Before Fast
Goal: close the gaps every new user hits, ship a first release, then chase C speed. in that order: correctness and usability first, then algorithmic problems, then constant factors.

Status:
- conversions: `int`, `float`, `string`, with `try_int` and `try_float` returning results. both backends accept the same text, checked by hand rather than left to strconv and strtod
- index assignment: `m[k] = v`, `xs[i] = v` and mixed paths like `cfg.servers[0].port = 80`, with value semantics. writing past the end of an array is an error
- in-place updates: an update reuses a container nothing else holds instead of copying it. the copy an update makes is owned, every read that lets a value go somewhere else (bound, passed, stored, iterated, returned by a builtin) clears that, reading an element out doesn't. operands and conditions don't escape since operators never hand an operand on. typed bindings only check the part that changed. the REPL undoes in-place changes when a later check fails. 200000 updates to a 1000-key map: native 5890 → 87 ms, interpreter 28213 → 245 ms (Python 3.14: 100)
- strict indexing: reading past the end of an array or a string, or `arrays.first`/`last` of an empty one, stops the program instead of giving `nil`, so a wrong index can't travel on as a quiet `nil`. `try_get(v, i)` is the try_ twin, for arrays, strings and maps

- writing real programs: found by writing CLI tools in Unda and fixing what got in the way (`examples/wordfreq.unda` is one)
  - `else if`
  - program arguments: `unda run file.unda a b`, `process.args()` is the program's own arguments in both backends (it used to be the Go binary's in the interpreter)
  - stdin and stderr: `read_line`, `read_stdin`, `eprint`, `eprintln`. the native runtime flushes stdout before touching stderr or stdin, so prompts show and output interleaves like the interpreter's
  - string interpolation, `"hi ${name}"`. the lexer skips over whole `${...}` parts (strings inside included), the parser parses each one with its real line and column, so errors inside point at the right place
  - string comparison (`<`, `>`, `<=`, `>=`, code point order), and the escapes `\r`, `\0`, `\x41`, `\u{...}`, `\$`. unknown escapes used to drop the backslash silently, `"\r"` was `r`
  - block bodies in match arms, `-> { ... }`
  - library: `arrays.sort`, `sort_by` (stable, keys can be arrays for multi-key sorts), `contains`, `index_of`, `sum`, `any`, `all`, `find`; `strings.index_of`, `chars`, `lines`, `repeat`, `pad_left`, `pad_right`; `maps.delete`, `entries`. sorting is one merge sort written the same way in Go and C, so a mixed array fails on the same pair in both backends
- `xs = arrays.append(xs, v)` appends in place when nothing else holds xs: 80000 appends 2.2 s → 4 ms native, the interpreter went from quadratic to linear too. a runtime identity check makes sure it's the real arrays.append, anything else is a plain call

Left from this phase, picked up when phase 7 needs them:
- error handling ergonomics: `unwrap_or`, `map_err`-style helpers so results don't always need a match
- enums / tagged unions with match, the one data modeling tool still missing
- `unda test` with `assert`, and `unda fmt`
- release v0.1 with binaries
- the interpreter reading variables by slot

---

### Phase 7 — Desktop Apps
Goal: Unui, a UI library that's as easy to work with as Electron, without shipping a browser. memory safe like Rust, without a borrow checker or lifetimes.

Who it's for: people coming from Electron and Vue who want a small app that starts fast, and people who find Rust too heavy for a small or medium one. not for an editor the size of Zed: GPUI has no garbage collector, uses threads and will stay faster there. kernels and drivers are out too.

How an app looks: a window, an HTML file, a CSS file and a state.
- style files are valid CSS and mean the same as in a browser. not all of CSS works, and what doesn't is an error with a line number, never silently ignored. no properties, units or defaults of our own
- templates are HTML with Vue-like attributes: `u-for="t in todos"`, `u-key`, `u-if`, `u-else`, `u-model`, `onclick="add"`, and `${...}` for text. expressions are Unda
- the state is one struct. a handler gets it and returns the new one, the screen follows. nobody changes the DOM by hand
- saving the HTML or CSS file updates the running app, without a build and with the state kept

How it's built: the element tree, CSS matching, layout and drawing are C code outside the GC heap, on SDL3 (window, input) and FreeType (text). Unda code only computes state and expressions, so a frame leaves little garbage. that C code doesn't get Unda's memory safety, so it stays small and runs under sanitizers.

Unda keeps compiling to C. gcc and clang optimize as well as LLVM would, C libraries are one `extern` away and the C compiler takes care of the struct ABI. LLVM comes back up only if measurements show a problem C can't solve.

Targets, measured on the same machine:
- typed code within 1.5x of C
- 1000 elements on screen: the worst frame stays under 16.6 ms, GC included
- saving a template or style shows on screen within 300 ms

Steps, in order:
1. typed functions as plain C ✅ `int`, `float` and `bool` parameters and results are `int64_t`, `double` and `bool` in C. slots of functions no closure captures are C locals, so the C compiler drops the type tags it can prove. the call depth is a parameter instead of a global counter, with the same limit and errors as before. fib(40): 1821 → 130 ms (C: 116). counting primes below 3M in a typed function: 1451 → 512 ms (C: 509). a float loop: 4158 → 136 ms (C: 137). untyped fib(40) went from 1273 to 793 ms
2. a prototype of the `unui` module ✅ the counter and a todo list are in `examples/unui`. block, inline and flex layout match Chromium's boxes within 0.05 px in the test cases, except where kerning changes a text width. it draws on the CPU: NVIDIA's OpenGL driver froze a desktop once while the todo app ran (Xid 13), and it took most of the memory. 996 elements in a 953x1233 window, everything rebuilt each frame: median 3.4 ms, worst 6.3 ms. with 50,000 structs in the state one GC pause takes 12 ms, see step 3. a mistake in a saved file is reported within 80 ms. resident memory of the todo screen: Unda 22 MB, GPUI 0.2.2 119 to 152 MB, Electron 42 709 MB over 8 processes, which counts shared pages more than once. without shared files: 9, 19 to 36 and 209 MB. the GPUI version has no working text input
3. GC pauses out of the way of frames ✅ a window collects after a frame or while it's idle, and no collection landed inside a frame in 1000 clicks. 996 elements with 50,000 structs in the state: the worst frame went from 17 to 10 ms. the pause itself is as long as before, 13 ms there and 65 ms with 300,000 structs, so input that comes in during one waits that long. marking in small steps would fix that and needs a check on every write to the heap, it comes when an app has such a state
4. background work ✅ `unui.start(win, work, arg, "loaded")` runs a function on another thread and hands its result to a handler. each thread has its own heap, the argument, the result and the variables the function uses are copied over, so there are no data races and no locks to learn. sharing big mutable data between threads stays out. copies cost time on the window's side, a pool instead of a thread per call comes when an app needs it
5. what a real app can't do without ✅ positioning for menus and popups ✅ (boxes and paint order match Chromium pixel for pixel in the test page), keys ✅ (`onkeydown.escape.window="close"`), images ✅ (PNG and JPEG, decoded on a thread and kept at the size on screen. 500 rows with covers scrolled from end to end: 34 MB at the peak, 27 without images), lists that only build the rows on screen ✅ (`u-virtual`. 100,000 rows: a frame went from 142 to 0.4 ms and memory from 335 to 22 MB. 5000 photos scrolled from end to end: 59 MB at the peak). on the way, one SDL texture flag took the todo screen's frame from 2.2 to 0.2 ms
6. a real app that somebody uses every day. it starts here and decides the order of what follows. a launcher is in `examples/unui/launcher.unda`: 63 installed apps on screen 36 ms after the start, 28 MB. it asked for `autofocus`, `oninput`, `unui.scroll_to` and a window without a frame, and found that a function with a closure in a loop didn't compile. still missing for it: SVG icons, and `text-overflow` for long lines
7. typed arrays and structs as plain C: `array[int]` is an `int64_t` array, a struct with typed fields a C struct. less memory, less for the GC to scan, and the rest of the way to C for data
8. C libraries: `extern` declarations generated from a header, and HTTP and SQLite as modules
9. compile the C runtime once and link it, it's most of the 0.5 s a build takes now, and a program with `unui` takes 3 s. enums for event kinds
10. the library itself: checked templates (`unda check` reads the HTML and reports unknown names), templates, styles and images embedded by `unda build` ✅, selecting and copying text ✅, text shaping and IME, accessibility, themes, an inspector, drawing on Wayland without Xwayland, and on the GPU if measurements ask for it
11. the app from step 6 in GPUI. compare build time, frame time, memory, binary size and lines of code

What we don't try to win: code that lays out memory by hand and counts microseconds, and the size of crates.io.

When to stop: step 11 decides. if Unda isn't clearly nicer to work with for that app, the direction is wrong and gets dropped. until then it doesn't change.

Not covered by step 1: typed arrays and structs still hold tagged values, and code at the top level of a file keeps its variables in memory, so hot loops belong in a function.

---

## 6. CLI and Tooling Direction

Initial command surface:
- `unda repl`
- `unda run <file.unda>`
- `unda build <file.unda> [-o output]`
- `unda fmt <path>`
- `unda check <file.unda>`

Tooling priorities:
1. clear error messages with source locations
2. deterministic formatting
3. consistent package/module layout
4. simple project initialization workflow

---

## 7. Non-Goals (Early Stages)

To keep scope realistic, early versions should avoid:
- building every advanced feature at once
- over-designing generics/macros before core stability
- exposing generated C as public API surface
- sacrificing readability for premature micro-optimizations

---

## 8. Design Guardrails

- Keep syntax small and teachable.
- Every new feature must improve real developer workflows.
- Add power incrementally, not all at once.
- Protect beginner ergonomics while enabling expert control.

Unda should evolve from a clean scripting language into a serious systems-capable language without losing its simplicity.

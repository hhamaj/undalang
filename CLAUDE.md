# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

Unda is a small programming language implemented in Go (standard library only, no dependencies) with two backends: a tree-walking interpreter and a C code generator with its own runtime. `README.md` is the language reference, `ROADMAP.md` records design decisions and what's next.

## Commands

Go may not be on PATH on this machine. If so, prefix commands with `nix --extra-experimental-features 'nix-command flakes' shell nixpkgs#go -c`.

```sh
go build -o unda ./cmd/unda                 # don't commit the binary, there is no .gitignore
go run ./cmd/unda run file.unda [args...]   # interpreter; --native builds and runs
go run ./cmd/unda check [--native] file.unda
go run ./cmd/unda build file.unda -o app --emit-c out.c   # --emit-c keeps the generated C

# what CI runs
gofmt -l .                                  # must print nothing
go vet ./...
go test ./...                               # about 2 minutes, native tests compile the C runtime each time
UNDA_TEST_GC_THRESHOLD=1 go test ./tests/ -run 'NativeMatches|NativeLocal|NativeExamples' -count=1

# one test, one differential program
go test ./tests -run TestEvalExpressions
go test ./tests -run 'TestNativeMatchesInterpreter/closures' -count=1

go test ./tests -bench . -run '^$'          # interpreter benchmarks
python3 -P bench/run.py                     # C vs native vs Python vs interpreter, from the repo root
```

All tests live in `tests/`, not next to the packages. Native tests need `cc` (or `$CC`) and are skipped without one, so a pass on a machine without a C compiler says nothing about the native backend.

## Architecture

`lexer` → `parser` → `ast`, then:

- **interp**: `runner` → `evaluator`, with values in `object` and the standard library in `builtins`. It does not run the semantic check first; errors in the program show up when the code runs.
- **native**: `semantic` → `compiler/cgen.go` → one C file, with `compiler/runtime/unda_runtime.c` embedded and prepended → `cc -O2`.

`backend` puts both behind one interface for `unda run`. The REPL uses the interpreter.

### Both backends must behave identically

This is the central rule. stdout, stderr (messages and `file:line:col`) and exit codes must match byte for byte. `differentialPrograms` in `tests/native_test.go` runs each program through both and compares. New language or library behavior gets an entry there; entries named `err_*` must end in a runtime error. `extern` and the `unui` module are the exceptions: native only, tested in `TestNativeExtern` and `tests/unui_test.go`.

Much of the runtime is therefore a hand-written C copy of Go code (value formatting, sorting, indexing, number parsing, JSON, error text). Change one side, change the other.

**Adding a builtin** touches:
1. `builtins/`: the Go implementation, registered in `NewWithIO` (globals) or `StdModules`. Ones that can fail for outside reasons are written once as a `fallible` and registered through `plain` and `attempt` (the `try_` twin).
2. `semantic/types.go`: its signature in `GlobalBuiltins` or `StdModules`. A test checks that these tables match `builtins`.
3. `compiler/runtime/unda_runtime.c`: the C implementation, plus the module tables or `u_global_builtin`. If it can't be done natively, set `NativeUnsupported` in the signature instead.
4. A differential program and the builtin list in `README.md`.

**Adding syntax** touches the lexer/parser, `ast` (including `Position`), `semantic/analyzer.go` and `semantic/walk.go` (which finds closures inside nodes), `evaluator`, and `cgen.go`.

### Name resolution and frames

`semantic` computes the slot layout that `cgen.go` relies on. It copies the interpreter's dynamic rules: function bodies are resolved after the enclosing module is declared, and a `Ref` may hold several candidates, of which the first initialized one wins at runtime. Frames that a closure might capture are heap allocated, and loop bodies that create closures get one frame per iteration. Slots of every other function become C locals (`s0`, `s1`, ...), so use `fgen.local`/`fgen.frame` instead of writing `S[...]` or `fr`.

Each function is emitted as `fn_N`, with plain C types for `int`/`float`/`bool` and no argument checks (the caller does them), and `fw_N`, the checked generic wrapper that function values point at. Call depth is a parameter of `fn_N`; emit `syncDepth` before anything that can reach `u_call`. The generated code leaves folding of known type tags to the C compiler, so check changes against `bench/run.py`.

The type check is conservative: it reports only what it can prove, and must keep accepting code whose types depend on runtime values.

### Value semantics and `Owned`

Arrays, maps and structs are values, but updates (`m[k] = v`, `p.x = v`, `xs = arrays.append(xs, v)`) happen in place when nothing else holds the container, tracked by an owned flag. Any read that lets a value go somewhere else (bound, passed, stored, iterated, returned by a builtin) must clear it with `object.Escape` / `u_escape`. Missing one makes an update visible through another binding. `TestInPlaceUpdatesKeepValueSemantics` covers this. The interpreter's `undoLog` reverts in-place changes when a later check of the same assignment fails.

### Native GC

The runtime has a conservative mark-and-sweep collector that scans the stack and registered roots. Unda values are allocated with `u_alloc`; memory from `u_xalloc`/malloc is not scanned, so never keep the only reference to an Unda value there. Static storage in generated code that can hold heap values must be registered in `u_register_roots`. Tests collect every 4 KiB by default; run the `UNDA_TEST_GC_THRESHOLD=1` command after touching the runtime or codegen. For compiled programs, `UNDA_GC_THRESHOLD=<bytes>` sets the threshold and `UNDA_GC_STATS=1` prints collection counts.

### The `unui` module

`compiler/runtime/unda_unui.c` goes into programs that import `unui`, after the runtime (`usesUnui` in `cgen.go`), and links SDL3, FreeType, fontconfig, libpng and libjpeg through `pkg-config`. Each frame rebuilds everything: build (template to elements), style, layout, paint. Elements live in arenas the GC doesn't scan, so Unda values they need go into `ui_held`. `ui_gc` collects after a frame or when idle, so a collection rarely lands inside one.

`unui.start` runs a function on its own thread with its own heap. Runtime and generated state is `U_TLS` for that, so new mutable statics need it too, and roots in `u_register_roots` must consist of UValues. Nothing is shared: `ui_copy_*` copies the argument, the result and the globals a function uses (`usesGlobal` in `cgen.go`) between heaps. A new kind of heap value needs a case there. Check changes with `-fsanitize=thread` on a program whose jobs don't fail, `longjmp` trips TSan.

The rule for CSS: whatever is supported means exactly what it means in Chromium, everything else is an error with a position. Never invent properties or friendlier defaults. `tests/unui/*.boxes` hold Chromium's boxes for the cases next to them; add a case for new layout behavior and regenerate with `electron tests/unui/chromium.js`. Cases must not contain text, its size depends on installed fonts.

`u-virtual` lists guess their rows at build time from what the last layout measured (`ui_rows`, kept in `UiKeep`), and `ui_measure_lists` checks the guess after layout and asks for another round (`ui->again`) when it was wrong. The rows that aren't built are a spacer (`UiEl.rows`), which has to take exactly the space the rows would.

`unda build` embeds layouts, styles and images (`compiler/embed.go`, `ui_files` in C), `unda run --native` and tests that call `compiler.Build` without `Embed` read them from disk. Open files of the program through `ui_open`, it knows both.

Images are decoded by one plain thread (`ui_pic_thread`) that runs no Unda code. It owns a `UiPic` while it's `PIC_BUSY`, everything else about pictures belongs to the window's thread. Image files are untrusted input: size checks go before allocations, and a bad file is a message on stderr, never a panic.

`UNDA_UI_SCRIPT` drives a window without a person (click, type, dump, shot, bench; see the comment above `ui_query`). With `SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software` it needs no display. To check memory safety, build the `--emit-c` output with `-fsanitize=address,undefined` and run it with a huge `UNDA_GC_THRESHOLD`, the collector's stack scan trips ASan.

### Control flow and errors in the interpreter

Runtime errors, `return`, `break`, `continue` and `os.exit` travel as `object.Object` values, so evaluation code must check results with `isAbrupt`/`isError` and pass them up. `EvalWithContext` stamps the source position on an error at the innermost node that has one; `cgen.go` sets the matching location with `U_LOC`.

## Conventions

Commit subjects follow `feat:`, `fix:`, `perf:`, `refactor:`, `docs:`. `.github/workflows/ci.yml` and `.gitlab-ci.yml` run the same steps; keep them in sync.

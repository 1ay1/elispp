# elispp

An Emacs Lisp implementation in modern, type-driven C++26 that aims to run
**unmodified GNU Emacs Lisp** (it bootstraps Emacs's own `byte-run.el`,
`backquote.el` and `subr.el`) and to run it faster than GNU Emacs's
interpreter, its bytecode VM and its native compiler.

```
cmake -S . -B build -G Ninja && ninja -C build
./build/elispp -p '(+ 1 2)'
./build/elispp --bootstrap -l file.el     # with Emacs's preloaded Lisp
tests/run.sh                              # differential tests vs GNU Emacs
bench/run.sh                              # benchmarks vs GNU Emacs
```

## Performance

Source `.el` is compiled at first call into a resolved closure tree. No
cons-walking interpreter, no alist environments. Measured against GNU Emacs
31.1 on the same machine (`bench/run.sh`; seconds, lower is better):

| benchmark | Emacs eval | Emacs bytecode | Emacs native -O2 | **elispp** |
|-----------|-----------:|---------------:|-----------------:|-----------:|
| fib(30)   | 0.825 | 0.042 | 0.048 | **0.037** |
| loop 20M  | 2.552 | 0.261 | 0.376 | **0.13–0.16** |
| cons      | 1.224 | 0.355 | 0.275 | **0.15–0.17** |
| closure   | 3.300 | 0.166 | 0.155 | **0.120** |
| mapcar    | 1.572 | 0.538 | 0.253 | **0.097** |
| dynbind   | 0.879 | 0.095 | 0.097 | **0.088** |
| hash      | 0.807 | 0.548 | 0.240 | 0.25 |

elispp runs straight from **source**. The Emacs bytecode and native numbers
need an ahead-of-time compile step.

Where the speed comes from:

* **Compile once, run resolved.** Lexical variables become frame slots on a VM
  stack. Arguments are evaluated directly into the callee's frame.
* **Precise closure conversion.** Only variables that are both captured *and*
  mutated get a cell, and that cell is Emacs's own `(SYM . VAL)` alist cons,
  so `(aref closure 2)` introspection is unchanged. Immutable captures are
  copied. The env alist is materialized lazily, only if something looks.
* **Self-specializing nodes.** `(< i n)` rewrites itself on first execution
  into a template instance that reads two slots and compares fixnums.
  `(setq i (1+ i))` fuses into an in-place increment.
* **Inlined core ops** with fixnum fast paths (`+ - < car cdr eq aref …`),
  guarded so that redefining the function falls back to a normal call.
* **Lazy compilation.** Top-level `defun` bodies compile on first call.
  Functions that are never called are never compiled.
* **Allocator.** 64 KiB bitmap blocks with an inline `cons` fast path. The GC
  is non-moving mark/sweep with conservative stack scanning, like Emacs.
* **Non-local exits** are zero-cost C++ exceptions. `catch`, `condition-case`
  and `handler-bind` share one Emacs-style handler stack.

### Startup

`elispp -Q --batch --eval 1` takes about **35 ms** (GNU Emacs: ~40 ms). Like
Emacs's pdumper, elispp saves the heap after loading the ~117 preloaded files
and restores it on later starts (`src/dump/pdump.cpp`). The first run builds
the snapshot (~170 ms). It is stored in
`$XDG_CACHE_HOME/elispp/loadup-HASH.dump` (default `~/.cache/elispp/`) and
rebuilt automatically when the binary, the load path, any preloaded file, or
an environment variable loadup read changes. Variables that loadup never
touched (`process-environment`, `exec-path`, user names ...) keep each
process's own values.

* `ELISPP_SNAPSHOT=0` disables it, `ELISPP_SNAPSHOT_FILE=path` overrides the
  location, and `ELISPP_SNAPSHOT_VERBOSE=1` reports writes, restores and why
  a snapshot was ignored.
* `ELISPP_TRACE_LOAD=t` prints per-file load time and splits it into read
  vs eval.

## Type-theoretic core

`src/core/types.hpp` puts a static type layer over dynamically typed Values:

* **`TypeTraits<T>`** is a typing judgement: a runtime test plus the Lisp
  predicate symbol used in `wrong-type-argument`.
* **`Ref<T>`** is a refinement type: a Value *proven* to inhabit `T`. You can
  only get one through a check (`as<T>`, `dyn<T>`, `match`) or an allocator,
  so `Ref<Cons>` field access needs no check.
* **Subtyping lattice**, computed at compile time
  (`Character <: Natnum <: Fixnum <: Integer <: Number`,
  `Cons <: List <: Sequence`, `Null <: Symbol ∧ List`). `Ref<A>` converts to
  `Ref<B>` iff `A <: B`, and the lattice is checked by `static_assert`.
* **Union types** such as `Union<"number-or-marker-p", Number, Marker>`.
* **`match(v, [](Ref<Cons>)…, [](Ref<String>)…, [](Value)…)`** dispatches on
  the arm's parameter type. A `Value` default arm must come last; that rule is
  enforced at compile time.
* **Symbols as literals:** `Q<"car">` uses a fixed-string template parameter
  and self-registers. There is no hand-maintained symbol table.
* **Primitives typed by their C++ signature:**

  ```cpp
  DEFUN("substring", (Str s, Opt<Value> from, Opt<Value> to) -> Value { ... });
  ```

  From the signature alone the compiler derives:
  * arity and `&optional`/`&rest`; a malformed lambda list is a compile error
  * per-argument checked casts with the right predicate symbol
  * conversion of the result back to Lisp

  Modules register themselves, so there is no central init list.

## Scope: Lisp only

elispp is the Lisp engine and nothing else. The display (TUI and GUI) lives in
the editor that embeds it. The boundary is `include/elispp/elispp.hpp`:

```cpp
struct MyHost : elispp::Host {                    // echo area, redisplay, input, frames
  void redisplay(bool force) override { ... }
  void install_primitives() override {
    DEFUN("window-body-width", (Opt<Value> w, Opt<Value> px) -> int64_t { ... });
  }
};
elispp::Runtime rt(opts, &host);
rt.add_buffer_observer(&damage);                  // exact changed ranges per edit
rt.run([&] { rt.bootstrap(); rt.watch_buffer(buf); ...; return 0; });
```

* **`Host`** is where every display, echo-area, input and frame/window
  primitive goes (`src/host/`). Each method has a batch default, so the CLI
  overrides nothing.
* **`BufferObserver`** gets `(start, old_end, new_end)` for each edit to a
  *watched* buffer. Your display engine redraws exactly the damaged region,
  with no diffing. Unwatched temp buffers cost one flag check.
* **Consume from CMake:** `add_subdirectory(elispp)` then
  `target_link_libraries(my-emacs PRIVATE elispp::lisp)`.
* `examples/embed.cpp` is a complete embedder in about 40 lines. `cli/` is the
  batch command and uses only the public API.

## Layout

```
include/elispp/  public API: elispp.hpp (Runtime, Host, BufferObserver), defun.hpp
src/core/        value representation, chars, symbols, the type layer
src/gc/          allocator + collector, constructors
src/runtime/     signals/handlers, specpdl, variables, funcall, obarrays, control prims
src/compiler/    Lisp → node-tree compiler, node evaluators, (bytecode entry)
src/prims/       typed primitives: data, arith (GMP bignums), strings/format, lists, hash
src/io/          reader, printer, load/require
src/editor/      buffer model, markers, buffer-locals, keymaps, regex, search
src/host/        the engine↔editor boundary: Host delegation, Runtime lifecycle
cli/             `elispp` batch command (an embedder like any other)
examples/        embedding example
lisp/            elispp-specific bootstrap Lisp
tests/           differential tests: every form is run under GNU Emacs and elispp
bench/           benchmarks against GNU Emacs eval / bytecode / native-comp
tools/           probe-load.el: find the first failing form of a file
```

The buffer *model* (text, markers, narrowing, buffer-locals, search) stays
in the engine because pure Lisp depends on it (`with-temp-buffer`,
`save-excursion`, `re-search-forward`). How buffers are *drawn* is the host's
job.

## Status

* **Boots all of GNU Emacs's preloaded Lisp.** Every file in `loadup.el`
  loads with zero failures in about 0.36 s from `.el` sources:
  `subr`, `simple`, `files`, `cl-generic`, `seq`, `nadvice`, `minibuffer`,
  `faces`, `font-lock`, `elisp-mode` and more. So `cl-defstruct`,
  `cl-defmethod`, `cl-loop`, `pcase`, `seq`, `setf`, advice and major modes all work.
* **Differential suites, byte-identical to `emacs -Q --batch`:**

  | suite | forms | covers |
  |-------|------:|--------|
  | core | 301 | reader, printer, bignums, closures, binding, errors, buffers |
  | subr | 121 | subr.el-level macros, setf/gv, regexps, string library |
  | textprop | 41 | interval splitting, stickiness, overlays, navigation |
  | insdel | 16 | undo records, change hooks, read-only, modification ticks |
  | syntax | 22 | scan-sexps/lists, comments, syntax-ppss, indentation, modes |

* **Data from the real Emacs.** `tools/gen-*.el` dump GNU Emacs's C-level
  variable defaults, case/width/syntax tables and the list of C primitives.
  They are embedded with `#embed`, so the standard tables are identical to
  Emacs's, and the missing-primitive list is computed by set difference
  rather than guessed.
* **Next:**
  * the `.elc` bytecode → node-IR translator (`compiler/bytecode.cpp`)
  * windows (with Host hooks)
  * processes and timers
  * syntax-aware regex classes
  * weak hash tables
  * a JIT tier

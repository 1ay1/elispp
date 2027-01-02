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
bench/suite.sh                            # ... of what packages do, 23 of them
bench/sweep.sh                            # ... of single primitives on big data: what is slower, worst first
bench/exits.sh                            # ... of one signal or throw caught, by how it is raised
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
* **Inlined core ops** with fixnum fast paths (`+ - < car cdr eq aref …`,
  `% / mod logand ash max min abs`, `zerop cadr vectorp keywordp type-of`,
  `gethash puthash plist-get elt substring symbol-value`, and the
  buffer's own `point char-after eobp bolp goto-char …`), guarded so that
  redefining the function falls back to a normal call.
* **Byte-code instructions are fused when a function is decoded**
  (`compiler/bytecode.cpp` `Fused`). Half of what byte-code does is fetch an
  operand and then use it, or compare and then branch on the answer: two
  trips through the dispatch, and a `t` or `nil` made only to be tested. The
  first of such a group (two to four instructions: `(< i n)` and its branch,
  `(setq i (1+ i))`, `(setq l (cdr l))`, `(eq (car x) 'k)`, an argument and
  its `call`) does all of it at once for the common operands and leaves
  anything else (a float, a bignum, a marker) to the instructions as written,
  which stay in place for jumps into them. The loop benchmark, byte-compiled:
  0.21 s to 0.10 (Emacs's VM 0.25, Emacs native 0.39). `ELISPP_NO_FUSE=1`
  turns it off; a build with `-DELISPP_OPSTAT` prints which pairs follow each
  other most, which is how the set was chosen.
* **The plain stretches of byte-code become machine code**
  (`compiler/jit.inc`, x86-64). A loop over numbers, a list, a vector or a
  string spends its time in the dispatch and in moving operands through the
  Lisp stack, not in the adding. So where a function loops (or starts with a
  long run of them) over stack moves, constants, small-integer arithmetic
  and comparisons, `eq` and the type tests, `car`/`cdr`, `aref`/`aset`,
  plain variables and calls of primitives (`gethash`, `char-after`, `memq`,
  `cons` ...), that stretch is compiled once it has come round 500 times.
  The Lisp stack stays the stack, so the interpreter and the machine code
  hand over to each other at any jump target; a push that the next
  instruction consumes is never made; a float, a bignum, an overflow, a
  wrong type or C-g writes the pending slots and returns to the interpreter
  at that instruction, which does it as ever. A primitive is called with
  every slot in memory, as the collector wants, and a C++ exception from it
  is kept and thrown again by the interpreter (nothing could unwind it
  through this code). A closure runs the code of the function it was made
  from, reading the variables it closed over from its own constants. A
  function that keeps meeting floats or bignums is compiled a second time
  with every kind of number in mind (arithmetic then calls the
  interpreter's own routine instead of leaving), and one that still keeps
  leaving goes back to the interpreter for good. Byte-compiled, in
  instructions: the loop benchmark 113 a turn to 28 (0.10 s to 0.03; Emacs's
  VM 0.25, Emacs native 0.39), a sieve over a vector 3.9 times fewer, a
  `puthash`/`gethash` loop a third fewer. Calls of Lisp functions are still
  the interpreter's, so code that mostly calls those gains nothing; float
  arithmetic costs what it did (the boxing is the cost); and the
  evaluator of source is untouched. `ELISPP_NO_JIT=1` turns it off,
  `ELISPP_JIT_HOT=1 ELISPP_JIT_MIN=1` compiles everything at once (how the
  test suites are run against it), `ELISPP_JIT_DUMP=DIR` writes each
  function's code for `objdump -D -b binary -mi386:x86-64`.
* **Lazy compilation.** Top-level `defun` bodies compile on first call.
  Functions that are never called are never compiled.
* **Allocator.** 64 KiB bitmap blocks with an inline `cons` fast path. The GC
  is non-moving mark/sweep with conservative stack scanning, like Emacs.
* **Non-local exits** are C++ exceptions where C++ has something to unwind,
  and a jump where it has not. `catch`, `condition-case`
  and `handler-bind` share one Emacs-style handler stack.
* **A signal or throw raised by Lisp jumps to its handler.** A C++ throw
  costs three microseconds and more (the unwinder looks every frame up,
  twice); GNU Emacs's `longjmp` a tenth of one. So `signal`, `error`,
  `throw`, a `car` of a non-list and a `scan-error` go to a `condition-case`
  or `catch` of the evaluator's (source or byte-code) by `__builtin_longjmp`
  whenever nothing between the two needs C++ unwinding: the evaluator keeps
  what a handler must put back on the specpdl and the handler list, and
  every other C++ frame (a primitive not marked as holding nothing, a C++
  call back into Lisp, the compiler) counts
  as a barrier a jump does not cross (`runtime/runtime.hpp`, *jumps*). `funcall`,
  `apply`, `mapc` and `mapcar` over a list hold nothing, so `seq-some`,
  `cl-some` and a `catch` around a `mapc` jump too. Per exit caught, byte-code,
  beside Emacs 31.1's byte-code: `(condition-case nil (signal ...))` 0.04 µs
  (Emacs 0.13), `(ignore-errors (error ...))` 0.21 (1.83), a `scan-error`
  0.14 (0.74), `(car 1)` 0.05 (0.28), a throw out of a `mapc` 0.05 (0.06),
  `seq-some` 0.27 (0.56); each was 3 to 9 µs (`bench/exits.sh`). A source-level
  `unwind-protect` is a stop on the way: the jump lands in it, its forms run
  in their own frame, and it sends the exit on. A sanitizer build, and
  `-DELISPP_NO_JUMPS`, throw as before.
* **A throw in sight of its catch is a return.** A C++ throw costs about ten
  microseconds through this many frames. When the compiler sees a `throw`
  whose `catch` (a written-out tag, or a `cl-block`'s) is around it in the
  same function with only sequencing, loops, branches and bindings between
  them (`cl-return` from a `dolist`, `(throw 'found x)` in a `while`), it
  emits a local exit: a flag those forms pass on (`compiler/nodes.hpp`
  `local_exit`). 100 000 such exits: 1.0 s before, 0.009 s now.
* **Text properties are a gap vector of runs** (`editor/textprop.hpp`
  `RunVec`): font-lock puts its faces run after run, and each new boundary is
  an insertion beside the last. Text typed or deleted moves every run after
  it; that is not written into them at once but kept as one pending shift,
  corrected where they are looked at. In a file of 300 000 runs, refontifying
  a line went from 20 ms to 0.4 ms, a deleted character from 2.9 ms to under
  a microsecond, a typed one from 1.4 ms to the same. `text-property-any`
  and `-not-all` (jit-lock's question at every redisplay) go a run at a time,
  not a character.
* **Overlays are found by where they are** (`editor/overlay.cpp`, an index in
  order of start and of end kept beside the list). With 10 000 overlays in a
  buffer, `overlays-at` and `get-char-property` are 50 times faster and
  `next-overlay-change` 140 times; all three are asked at every redisplay.
* **A string searched for as written** (`search-forward`) is found by
  skipping (Horspool), not tried as a regexp wherever its first character is.

`bench/suite.sh` times the rest of the language as packages use it (23
benchmarks: strings, regexps, buffers, lists and tables, text properties,
non-local exits, cl-lib, structs and generics, JSON, the byte-compiled
library) beside GNU Emacs byte-compiled and native-compiled.
`bench/sweep.sh` times 84 single primitives on big data (a buffer of
100 000 lines, 10 000 overlays and markers, a megabyte of string) and lists
what is slower than Emacs, the worst first: it is how the three items above
were found. Where elispp is still behind: an error signalled from inside a
primitive that keeps C++ state (a file not found, a failed search) and caught
by `condition-case` is still a C++ exception (about 3 µs; Emacs's `longjmp`
is under 1 µs); moving the gap across a large buffer moves four bytes a character
(Emacs moves UTF-8); and against *native-compiled* Emacs, struct accessors
and plain function calls (Emacs inlines the first and calls machine code
for the second).

### Startup

`elispp -Q --batch --eval 1` takes about **35 ms** (GNU Emacs: ~40 ms). Like
Emacs's pdumper, elispp saves the heap after loading the ~117 preloaded files
and maps it into place on later starts (`src/dump/pdump.cpp`). The first run builds
the snapshot (~170 ms). It is stored in
`$XDG_CACHE_HOME/elispp/loadup-HASH.dump` (default `~/.cache/elispp/`) and
rebuilt automatically when the binary, the load path, any preloaded file, or
an environment variable loadup read changes. Variables that loadup never
touched (`process-environment`, `exec-path`, user names ...) keep each
process's own values.

An embedder's own Lisp goes in the same snapshot: `Options::preload` runs
after Emacs's files, and only when there is no snapshot to restore
(`Options::preload_key` names it).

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

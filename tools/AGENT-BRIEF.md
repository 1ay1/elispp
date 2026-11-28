# Brief for elispp worker agents

elispp is a GNU Emacs Lisp engine written in C++26 (clang). The goal is 100%
behavioral compatibility with GNU Emacs 31.1, which is installed as `emacs`.
GNU Emacs's own test suite is at ~/Projects/neomacs/test (src/*-tests.el and
lisp/**/*-tests.el, with resources next to them). Never edit that tree.

## Worktree, build, run
Work ONLY in your assigned worktree, `/home/ayush/Projects/elispp-wt/NAME`
(branch r2/NAME).
Build (non-LTO, about 15 s cold, seconds incremental):

    CXX=clang++ cmake -S . -B build -G Ninja -DELISPP_LTO=OFF -DELISPP_BUILD_EXAMPLES=OFF >/dev/null
    timeout 280 ninja -C build

CMake globs src/**/*.cpp, so re-run cmake after adding a file.

## Tests
- Regression. It must stay all-PASS before every commit:
  `ELISPP=build/elispp timeout 200 tests/run.sh`
  It diffs each form of tests/lisp/*.el against `emacs -Q --batch`. Add
  differential forms for what you fix (one form per line) to the relevant
  tests/lisp/*.el, or to a new file there.
- ERT differential:
  `ELISPP=build/elispp ERT_OUT=/tmp/ert-NAME timeout 280 tools/ert-suite.sh -t 90 FILE...`
  It prints "file emacs-passed elispp-passed". /tmp/ert-NAME/X.missing lists
  the tests that pass in Emacs but not in elispp; X.elispp holds the full log.
- Run one test:
  `cd DIR && timeout 60 /home/ayush/Projects/elispp-wt/NAME/build/elispp --bootstrap -L ~/Projects/neomacs/test/lisp -l ert -l X-tests.el --eval '(ert-run-tests-batch-and-exit "REGEXP")'`
- Compare a form directly:
  `timeout 20 emacs -Q --batch --eval '(prin1 FORM)'` against
  `timeout 20 build/elispp --bootstrap --eval '(prin1 FORM)'`
- Debugging:
  - Env vars: ELISPP_BACKTRACE=1, ELISPP_TRACE_LOAD=1.
  - `build/elispp --bootstrap --eval '(setq probe-file "/abs/f.el")' -l tools/probe-load.el`
    reports the first failing top-level form of a file.
  - `build/elispp --bootstrap -l tools/gap.el` lists the GNU Emacs C primitives
    elispp lacks.
- Performance: hot paths (eval, funcall, specbind, arithmetic, cons, hash,
  reader, printer, regex, buffer insert) must not get slower. Check with
  `perf stat -x, -e instructions ./build/elispp -l bench/bench.el --eval '(bench-run "x")'`
  before and after (wall-clock timings are noisy on this machine).

## Reference sources
The GNU Emacs C sources are not on disk. Fetch them with
`timeout 30 curl -sfo /tmp/F.c https://raw.githubusercontent.com/emacs-mirror/emacs/master/src/F.c`
(some may already be cached in /tmp/*.c) and read only the parts you need with
grep/sed. The Lisp sources are in /usr/share/emacs/31.1/lisp (*.el.gz; use
zcat). Mirror Emacs semantics exactly: error symbols, error data, messages,
return values, edge cases.

## Code conventions
- Primitives are typed C++ lambdas inside `EL_INIT(init_xxx) { ... }`:
  `DEFUN("name", (Ref<String> s, Opt<Value> x, Rest r) -> Value { ... });`
  See src/prims/defun.hpp: Opt<T> is &optional, Rest is &rest, and the return
  types Value/bool/int64_t/double convert automatically.
- Symbols: `Q<"sym-name">`. Signals: xsignal1/2/3(sym, ...), error("fmt", ...),
  wrong_type(pred, x), args_out_of_range(a, b).
- `defvar_lisp("var", v)`. `funcall_lisp(Q<"fn">, {a, b})`. Use `GcRoot keep(v);`
  for any fresh heap value held across an allocation.
- Native object types: NativeObj subclass + PVec tag + make_native (see
  src/host/process.cpp, src/libs/libobj.hpp).
- Keep translation units small: put substantial new code in NEW .cpp files.

## Rules
- Wrap EVERY shell command in `timeout N` (≤280 s) and set on_timeout=kill.
- Never use sleep. Never touch the GUI/Wayland session.
- Kill only processes you started, by PID.
- Commit to your branch often, as author Ayush Bhat:
  `git -c user.name='Ayush Bhat' -c user.email=tfeayush@gmail.com commit ...`
- Never commit build dirs, and never commit with tests/run.sh failing.
- Other agents work in parallel on other areas. Keep edits to shared files
  (symbols.def, runtime.hpp, eval.cpp, value.hpp, print.cpp, CMakeLists.txt)
  minimal and localized, to ease merging.
- Budget: you have a limited number of turns. Commit working progress early
  and often (a commit every few fixes), so nothing is lost if you run out.
  Fix root causes, prioritizing whatever unblocks the most tests.

## Final report (concise)
- Before/after counts per test file.
- Commits.
- Remaining failures, each with a one-line reason.
- Shared files you touched.

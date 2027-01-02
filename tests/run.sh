#!/bin/sh
# Differential test: run each tests/lisp/*.el through GNU Emacs and elispp,
# compare printed results line by line.
# Usage: tests/run.sh [files...]   (env: ELISPP=path/to/elispp)
cd "$(dirname "$0")/.." || exit 1
ELISPP=${ELISPP:-./build/elispp}
[ $# -eq 0 ] && set -- tests/lisp/*.el
pass=0; fail=0
tmp=$(mktemp -d)
# The bytecode suite runs functions compiled by GNU Emacs on both engines.
bc="$tmp/bc-corpus.el"
cp tests/bytecode/bc-corpus.el "$bc"
timeout 120 emacs -Q --batch --eval "(byte-compile-file \"$bc\")" >/dev/null 2>&1
export ELISPP_BC_CORPUS="${bc}c"
for f in "$@"; do
  name=$(basename "$f" .el)
  pre=""
  [ "$name" = bytecode ] && pre="-l ${bc}c"
  ELTEST="$f" timeout 30 emacs -Q --batch $pre -l tests/driver.el >"$tmp/$name.emacs" 2>/dev/null
  ELTEST="$f" timeout "${ELISPP_TIMEOUT:-30}" "$ELISPP" --bootstrap $pre -l tests/driver.el >"$tmp/$name.elispp" 2>"$tmp/$name.err"
  rc=$?
  if cmp -s "$tmp/$name.emacs" "$tmp/$name.elispp"; then
    n=$(wc -l <"$tmp/$name.emacs")
    echo "PASS $name ($n forms)"
    pass=$((pass + 1))
  else
    echo "FAIL $name (rc=$rc)"
    # Show each differing form: line N of output = form N of the test file.
    diff "$tmp/$name.emacs" "$tmp/$name.elispp" | head -60 | sed 's/^/  /'
    el=$(wc -l <"$tmp/$name.emacs"); ol=$(wc -l <"$tmp/$name.elispp")
    [ "$el" != "$ol" ] && echo "  line count: emacs=$el elispp=$ol" && head -5 "$tmp/$name.err"
    fail=$((fail + 1))
  fi
done
rm -rf "$tmp"
echo "passed $pass, failed $fail"
[ $fail -eq 0 ]

#!/bin/sh
# Compare elispp against GNU Emacs: interpreted, byte-compiled, native-compiled.
cd "$(dirname "$0")/.." || exit 1
ELISPP=${ELISPP:-./build/elispp}
B=bench/bench.el
tmp=$(mktemp -d)
cp $B "$tmp/bench.el"

echo "### elispp"
timeout 300 "$ELISPP" -l $B --eval '(bench-run "elispp")'

echo "### GNU Emacs, interpreted"
timeout 300 emacs -Q --batch -l $B --eval '(bench-run "emacs-eval")'

echo "### GNU Emacs, byte-compiled"
timeout 300 emacs -Q --batch --eval "(byte-compile-file \"$tmp/bench.el\")" >/dev/null 2>&1
timeout 300 emacs -Q --batch -l "$tmp/bench.elc" --eval '(bench-run "emacs-bytecode")'

echo "### GNU Emacs, native-compiled (-O2)"
timeout 300 emacs -Q --batch --eval "(progn (setq native-comp-speed 2) (load (native-compile \"$tmp/bench.el\")))" \
  --eval '(bench-run "emacs-native")' 2>/dev/null
rm -rf "$tmp"

#!/bin/sh
# exits.sh: bench/exits.el on elispp (from source, and byte-compiled by Emacs) beside GNU Emacs byte-compiled:
# microseconds for one signal or throw caught, by how it is raised.
cd "$(dirname "$0")/.." || exit 1
ELISPP=${ELISPP:-./build/elispp}
tmp=$(mktemp -d)
cp bench/exits.el "$tmp/exits.el"
timeout 120 emacs -Q --batch --eval "(byte-compile-file \"$tmp/exits.el\")" >/dev/null 2>&1
timeout 120 "$ELISPP" --bootstrap -l bench/exits.el --eval '(exits-run "source")' > "$tmp/s.txt" 2>/dev/null
timeout 120 "$ELISPP" --bootstrap -l "$tmp/exits.elc" --eval '(exits-run "bytecode")' > "$tmp/b.txt" 2>/dev/null
timeout 120 emacs -Q --batch -l "$tmp/exits.elc" --eval '(exits-run "emacs")' > "$tmp/e.txt" 2>/dev/null
awk 'FNR==1{f++} f==1{s[$2]=$3; o[++k]=$2} f==2{b[$2]=$3} f==3{e[$2]=$3}
     END{printf "%-10s %9s %9s %9s\n","","source","bytecode","emacs"; for(i=1;i<=k;i++) printf "%-10s %9.3f %9.3f %9.3f\n",o[i],s[o[i]],b[o[i]],e[o[i]]}' \
    "$tmp/s.txt" "$tmp/b.txt" "$tmp/e.txt"
rm -rf "$tmp"

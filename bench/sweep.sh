#!/bin/sh
# sweep.sh: bench/sweep.el (one primitive at a time, on big data) on elispp and on GNU Emacs byte-compiled;
# prints every line with how many times slower elispp is, the slowest first, and marks those over 2.
cd "$(dirname "$0")/.." || exit 1
ELISPP=${ELISPP:-./build/elispp}
tmp=$(mktemp -d)
cp bench/sweep.el "$tmp/sweep.el"
timeout 300 "$ELISPP" --bootstrap -l bench/sweep.el --eval '(sweep-run "elispp")' > "$tmp/e.txt" 2>"$tmp/e.err"
timeout 120 emacs -Q --batch --eval "(byte-compile-file \"$tmp/sweep.el\")" >/dev/null 2>&1
timeout 300 emacs -Q --batch -l "$tmp/sweep.elc" --eval '(sweep-run "emacs")' > "$tmp/b.txt" 2>/dev/null
head -3 "$tmp/e.err"
awk 'FNR==1{f++} /^==/{next} {t=$1; $1=""; n=substr($0,2)} f==1{e[n]=t; o[++k]=n} f==2{b[n]=t}
     END{for(i=1;i<=k;i++){x=o[i]; r=(b[x]>0.0005? e[x]/b[x] : 0); printf "%7.2f %10.3f %10.3f  %s%s\n", r, e[x], b[x], x, (r>2?"   <<<":"")}}' \
    "$tmp/e.txt" "$tmp/b.txt" | sort -rn | { echo "  slower  elispp ms   emacs ms"; cat; }
rm -rf "$tmp"

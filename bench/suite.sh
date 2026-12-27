#!/bin/sh
# suite.sh [NAME...]: bench/suite.el on elispp (from source) beside GNU Emacs byte-compiled and native-compiled,
# with how many times faster elispp is than the better of the two (under 1: slower).
cd "$(dirname "$0")/.." || exit 1
ELISPP=${ELISPP:-./build/elispp}
only=""; [ $# -gt 0 ] && only="'($*)"
tmp=$(mktemp -d)
cp bench/suite.el "$tmp/suite.el"
timeout 600 "$ELISPP" --bootstrap -l bench/suite.el --eval "(suite-run \"elispp\" $only)" > "$tmp/e.txt" 2>"$tmp/e.err" &
(timeout 120 emacs -Q --batch --eval "(byte-compile-file \"$tmp/suite.el\")" >/dev/null 2>&1
 timeout 600 emacs -Q --batch -l "$tmp/suite.elc" --eval "(suite-run \"bytecode\" $only)" > "$tmp/b.txt" 2>/dev/null) &
(mkdir "$tmp/n"; cp bench/suite.el "$tmp/n/suite.el"
 timeout 600 emacs -Q --batch --eval "(progn (setq native-comp-speed 2) (load (native-compile \"$tmp/n/suite.el\")))" \
   --eval "(suite-run \"native\" $only)" > "$tmp/n.txt" 2>/dev/null) &
wait
grep -v '^==' "$tmp/e.err" | head -5
awk 'FNR==1{f++} /^==/{next} f==1{e[$1]=$2; o[++k]=$1; r[$1]=$3} f==2{b[$1]=$2; rb[$1]=$3} f==3{n[$1]=$2}
     END{printf "%-12s %9s %9s %9s %7s\n","","elispp","bytecode","native","x";
         for(i=1;i<=k;i++){x=o[i]; m=(n[x]!=""&&n[x]<b[x])?n[x]:b[x];
           printf "%-12s %9.4f %9.4f %9.4f %7.2f%s\n",x,e[x],b[x],n[x],(e[x]>0?m/e[x]:0),(r[x]!=rb[x]?"   RESULT DIFFERS: " r[x] " vs " rb[x]:"")}}' \
    "$tmp/e.txt" "$tmp/b.txt" "$tmp/n.txt"
rm -rf "$tmp"

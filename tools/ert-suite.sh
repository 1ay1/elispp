#!/bin/sh
# Differential ERT harness: run GNU Emacs's own test files under GNU Emacs
# and elispp, and report every test that passes in Emacs but not in elispp.
#
# Usage: tools/ert-suite.sh [-j N] [-t SECS] [FILE.el ...]
#   default files: $ERT_TESTS/src/*-tests.el  (ERT_TESTS=~/Projects/neomacs/test)
# Env: ELISPP (binary), ERT_OUT (result dir, default /tmp/elispp-ert)
#      ERT_PRELOAD (a Lisp form evaluated first in both, e.g.
#      "(setq treesit-extra-load-path '(\"/tmp/ts-grammars\"))")
# Output: one line per file "file  emacs-passed  elispp-passed  [crash]",
#         $ERT_OUT/<name>.missing lists tests to fix, TOTAL line at the end.
cd "$(dirname "$0")/.." || exit 1
root=$(pwd)
ELISPP=${ELISPP:-$root/build/elispp}
case $ELISPP in /*) ;; *) ELISPP=$root/$ELISPP ;; esac
ERT_TESTS=${ERT_TESTS:-$HOME/Projects/neomacs/test}
out=${ERT_OUT:-/tmp/elispp-ert}
preload=${ERT_PRELOAD:-nil}
[ -n "$preload" ] || preload=nil
export ERT_PRELOAD="$preload"
jobs=$(( $(nproc) / 2 )); secs=60
# Run in our own process group so cleanup can never hit the caller; the
# outer copy forwards TERM/INT (e.g. from `timeout`) to the whole group.
if [ -z "$ERT_SUITE_SESSION" ]; then
  ERT_SUITE_SESSION=1 setsid "$root/tools/ert-suite.sh" "$@" &
  inner=$!
  trap 'kill -TERM -$inner 2>/dev/null; wait $inner; exit 143' TERM INT
  wait $inner
  exit $?
fi
# Never leave emacs/elispp children behind when interrupted or timed out.
trap 'trap - TERM INT; kill 0 2>/dev/null; exit 143' TERM INT
while [ $# -gt 0 ]; do
  case $1 in
    -j) jobs=$2; shift 2 ;;
    -t) secs=$2; shift 2 ;;
    *) break ;;
  esac
done
[ $# -eq 0 ] && set -- "$ERT_TESTS"/src/*-tests.el
mkdir -p "$out"

run_one() {   # $1 = test file (absolute)
  f=$1; name=$(basename "$f" .el); d=$(dirname "$f")
  # ert-x/resources resolve relative to the test file; test/lisp holds helpers.
  ( cd "$d" && timeout --foreground -k 5 "$secs" emacs -Q --batch --eval "$ERT_PRELOAD" -L "$ERT_TESTS/lisp" -L "$d" -l ert -l "$f" \
      -f ert-run-tests-batch-and-exit >"$out/$name.emacs" 2>&1 ) </dev/null
  # Emacs's run order: "   passed  3/61  some-test (...)" -> some-test
  grep -aE '^ +(passed|FAILED|skipped) +[0-9]+/[0-9]+ ' "$out/$name.emacs" | awk '{print $3}' >"$out/$name.order"
  # A test that hangs (or kills elispp) would hide every later result: on a
  # timeout, skip the test after the last reported one and run the rest again.
  : >"$out/$name.elispp"; : >"$out/$name.hung"
  skip=""; tries=0
  while :; do
    sel=t
    [ -n "$skip" ] && sel="(not (member $skip))"
    ( cd "$d" && timeout --foreground -k 5 "$secs" "$ELISPP" --bootstrap --eval "$ERT_PRELOAD" -L "$ERT_TESTS/lisp" -L "$d" -l ert -l "$f" \
        --eval "(ert-run-tests-batch-and-exit '$sel)" >"$out/$name.part" 2>&1 ) </dev/null; rc=$?
    cat "$out/$name.part" >>"$out/$name.elispp"
    grep -aq '^Ran [0-9]* test' "$out/$name.part" && break
    tries=$((tries + 1)); [ $tries -ge 6 ] && break
    done_list=$(grep -aE '^ +(passed|FAILED|skipped) +[0-9]+/[0-9]+ ' "$out/$name.elispp" | awk '{print $3}' | tr '\n' ' ')
    # First test in Emacs order that elispp has not reported yet.
    hung=$(for t in $(cat "$out/$name.order"); do
             case " $skip $done_list " in *" $t "*) ;; *) echo "$t"; break ;; esac
           done)
    [ -z "$hung" ] && break
    echo "$hung (rc=$rc)" >>"$out/$name.hung"
    skip="$skip $hung $done_list"
  done
  grep -aE '^ +passed +[0-9]+/[0-9]+ ' "$out/$name.emacs" | awk '{print $3}' | sort -u >"$out/$name.ep"
  grep -aE '^ +passed +[0-9]+/[0-9]+ ' "$out/$name.elispp" | awk '{print $3}' | sort -u >"$out/$name.lp"
  comm -23 "$out/$name.ep" "$out/$name.lp" >"$out/$name.missing"
  ran=$(grep -acE '^ +(passed|FAILED|skipped) +[0-9]+/' "$out/$name.elispp")
  note=""
  [ -s "$out/$name.hung" ] && note="  hung: $(awk '{print $1}' "$out/$name.hung" | tr '\n' ' ')"
  [ "$ran" -eq 0 ] && note="  crash(rc=$rc): $(grep -avE '^(Running|Loading|$)' "$out/$name.elispp" | tail -1 | cut -c1-100)"
  printf '%-28s %4d %4d%s\n' "$name" "$(wc -l <"$out/$name.ep")" "$(wc -l <"$out/$name.lp")" "$note" >"$out/$name.line"
}

export -f run_one 2>/dev/null
export ELISPP ERT_TESTS out secs
for f in "$@"; do
  case $f in /*) echo "$f" ;; *) echo "$root/$f" ;; esac
done | xargs -P "$jobs" -I{} sh -c "$(sed -n '/^run_one()/,/^}/p' "$0"); run_one {}"

te=0; tl=0
for f in "$@"; do
  name=$(basename "$f" .el)
  cat "$out/$name.line"
  te=$((te + $(wc -l <"$out/$name.ep"))); tl=$((tl + $(wc -l <"$out/$name.lp")))
done
echo "TOTAL emacs-passed=$te elispp-passed=$tl  (details: $out/*.missing, *.elispp)"

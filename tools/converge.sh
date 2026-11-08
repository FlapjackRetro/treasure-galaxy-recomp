#!/bin/sh
# Re-lift -> build -> run until the runtime stops finding new dispatch targets.
# usage: tools/converge.sh [game dir] [rounds]   (env: PCRECOMP_HOME, TGX_KEYSEQ, TGX_RAWSEQ, TGX_MOUSESEQ, TGX_SECONDS)
cd "$(dirname "$0")/.."
DIR=${1:-..}; N=${2:-8}
export PCRECOMP_HOME=${PCRECOMP_HOME:-$PWD/.pcrecomp}
cnt() { sort -u work/tgx_misses.txt 2>/dev/null | wc -l; }
merge() { [ -f work/tgx_misses_new.txt ] && sort -u work/tgx_misses.txt work/tgx_misses_new.txt -o work/tgx_misses.txt && rm -f work/tgx_misses_new.txt; }   # development only: review what a crash recorded
for i in $(seq 1 "$N"); do
  before=$(cnt)
  python3 tools/lift_full.py "$DIR/TGX.EXE" | grep -E "feedback|^lifted"
  cmake --build build 2>&1 | grep -E "error|undefined"
  TGX_SECONDS=${TGX_SECONDS:-10} ./build/tgx "$DIR" >/dev/null 2>&1
  merge
  after=$(cnt)
  echo "round $i: misses $before -> $after"
  [ "$before" = "$after" ] && break
done

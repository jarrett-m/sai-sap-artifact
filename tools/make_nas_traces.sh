#!/usr/bin/env bash
#
# make_nas_traces.sh — generate ChampSim traces for the NAS Parallel Benchmarks
# (serial, class B) with the in-tree Pin tracer, matching the SPEC trace format.
#
# Prereqs (kept OUTSIDE the repo, in ~/tools by default):
#   PIN_ROOT  — Intel Pin 3.3x kit          (default ~/tools/pin)
#   NPB_BIN   — NPB3.3-SER bin/ with *.B.x  (default ~/tools/NPB3.3.1/NPB3.3-SER/bin)
#     NPB build notes: RAND=randdp and FFLAGS += -std=legacy
#     -fallow-argument-mismatch -mcmodel=medium (modern gfortran).
#   Tracer:   cd ChampSim/tracer/pin && make PIN_ROOT=$PIN_ROOT
#
# Output: ChampSim/traces/nas/<bench>.B.champsimtrace.xz  (gitignored)
#
# Each trace: skip SKIP instructions (past initialization), capture LEN.
# If a program ends before SKIP+LEN (short benches), the tracer emits fewer
# records; we detect that and retry once with SKIP/5.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIN_ROOT="${PIN_ROOT:-$HOME/tools/pin}"
NPB_BIN="${NPB_BIN:-$HOME/tools/NPB3.3.1/NPB3.3-SER/bin}"
TRACER="$ROOT/ChampSim/tracer/pin/obj-intel64/champsim_tracer.so"
OUT="$ROOT/ChampSim/traces/nas"
SKIP="${SKIP:-1000000000}"      # fast-forward past init
LEN="${LEN:-100000000}"          # 100M instructions (>= 5x a 10M+10M run)
JOBS="${JOBS:-5}"
BENCHES=(${BENCHES:-bt cg ep ft is lu mg sp ua})
CLASS="${CLASS:-B}"

mkdir -p "$OUT"

trace_one() {
  local b="$1" skip="$2"
  local bin="$NPB_BIN/$b.$CLASS.x"
  local raw="$OUT/$b.$CLASS.champsimtrace"
  [ -x "$bin" ] || { echo "[$b] MISSING $bin"; return 1; }
  "$PIN_ROOT/pin" -t "$TRACER" -o "$raw" -s "$skip" -t "$LEN" -- "$bin" \
      > "$OUT/$b.$CLASS.tracer.log" 2>&1 || true
  local want=$((LEN * 64)) got
  got=$(stat -c%s "$raw" 2>/dev/null || echo 0)
  if [ "$got" -lt "$want" ] && [ "$skip" -gt 200000000 ]; then
    echo "[$b] short ($((got/64)) records) — retrying with skip=$((skip/5))"
    trace_one "$b" $((skip / 5))
    return
  fi
  [ "$got" -ge "$want" ] || { echo "[$b] FAILED: only $((got/64)) records"; return 1; }
  xz -6 -T4 -f "$raw"
  echo "[$b] OK: $(du -h "$raw.xz" | cut -f1)"
}

running=0
for b in "${BENCHES[@]}"; do
  trace_one "$b" "$SKIP" &
  running=$((running + 1))
  if [ "$running" -ge "$JOBS" ]; then wait -n; running=$((running - 1)); fi
done
wait
echo "=== NAS traces done ==="
ls -lh "$OUT"/*.xz

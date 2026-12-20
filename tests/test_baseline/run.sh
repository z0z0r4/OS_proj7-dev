#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
XV6_DIR="$ROOT_DIR/src"
LOG_DIR="$SCRIPT_DIR/logs"
TEST_ARCH="${TEST_ARCH:-riscv}"
TEST_CPUS="${TEST_CPUS:-3}"
LOG_SUFFIX=""
CASE_NAME="test_baseline"
if [ "$TEST_ARCH" != "riscv" ]; then
  LOG_SUFFIX="-$TEST_ARCH"
  CASE_NAME="${TEST_ARCH}_baseline"
fi

RAW_LOG="$LOG_DIR/usertests-quick$LOG_SUFFIX.log"
RESULT_LOG="$LOG_DIR/result$LOG_SUFFIX.log"

mkdir -p "$LOG_DIR"

if [ ! -f "$ROOT_DIR/build/$TEST_ARCH/fs.img" ]; then
  echo "[test_baseline] fs.img not found"
  echo "Use: make test_baseline"
  exit 1
fi

echo "[test_baseline] running usertests -q on $TEST_ARCH (CPUS=$TEST_CPUS)"
python3 "$ROOT_DIR/tests/runner/run_qemu_case.py" \
  --case "$CASE_NAME" \
  --xv6-dir "$XV6_DIR" \
  --commands "$SCRIPT_DIR/cmds.sh" \
  --log "$RAW_LOG" \
  --cpus "$TEST_CPUS" \
  --prompt-wait \
  --cmd-timeout 360 \
  --expect "usertests starting" \
  --expect "ALL TESTS PASSED" \
  --expect-count "BASELINE_QUICK_DONE" 2 \
  --reject "SOME TESTS FAILED" \
  --reject "FAILED" \
  --reject "NO TESTS EXECUTED" \
  --reject "panic:" \
  --reject "kerneltrap"
test_status=$?

if [ "$test_status" -eq 0 ]; then
  result="PASS"
else
  result="FAIL"
fi

{
  echo "Result: $result"
  echo "Test Status: $test_status"
  echo "Command File: $SCRIPT_DIR/cmds.sh"
  echo "Test Log: $RAW_LOG"
} > "$RESULT_LOG"

echo "[test_baseline] result: $result"
echo "[test_baseline] logs: $LOG_DIR"

if [ "$result" != "PASS" ]; then
  exit 1
fi

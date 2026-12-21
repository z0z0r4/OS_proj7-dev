#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
XV6_DIR="$ROOT_DIR/src"
LOG_DIR="$SCRIPT_DIR/logs"
TEST_ARCH="${TEST_ARCH:-riscv}"
LOG_SUFFIX=""
CASE_NAME="fsck"
if [ "$TEST_ARCH" != "riscv" ]; then
  LOG_SUFFIX="-$TEST_ARCH"
  CASE_NAME="${TEST_ARCH}_fsck"
fi
RAW_LOG="$LOG_DIR/qemu-fsck$LOG_SUFFIX.log"
RESULT_LOG="$LOG_DIR/result$LOG_SUFFIX.log"

mkdir -p "$LOG_DIR"

if [ ! -f "$ROOT_DIR/build/$TEST_ARCH/fs.img" ]; then
  echo "[fsck] fs.img not found"
  echo "Use: make fsck"
  exit 1
fi

echo "[fsck] running offline /fsck CLI and crash-leak self-healing suite"
python3 "$ROOT_DIR/tests/runner/run_qemu_case.py" \
  --case "$CASE_NAME" \
  --xv6-dir "$XV6_DIR" \
  --commands "$SCRIPT_DIR/cmds.sh" \
  --log "$RAW_LOG" \
  --prompt-wait \
  --cmd-timeout 180 \
  --expect-count "fsck: ext2 dev 2 clean (0 repaired)" 1 \
  --expect-count "fsck: fat32 dev 3 clean (0 repaired)" 1 \
  --expect-count "fsck: failed" 1 \
  --expect-count "[1/5] clean fsck == 0 and active-mount guard: OK" 1 \
  --expect-count "[2/5] ext2 crash auto-remount reclaims open-unlinked orphan: OK (explicit_repaired=0)" 1 \
  --expect-count "[3/5] ext2 recovery dirty-bit automatic fsck: OK" 1 \
  --expect-count "[4/5] fat32 crash auto-remount reclaims open-unlinked clusters: OK (explicit_repaired=0)" 1 \
  --expect-count "[5/5] fat32 recovery dirty-bit automatic fsck: OK" 1 \
  --expect-count "init: restarted ext2d" 2 \
  --expect-count "init: restarted fat32d" 2 \
  --expect-count "fscktest: ALL_OK [TOKEN:FSCK_SELF_HEAL_OK_6204]" 1 \
  --expect-count "FSCK_SUITE_DONE" 2 \
  --reject "panic:" \
  --reject "kerneltrap" \
  --reject "fscktest: FAIL" \
  --reject "crash loop detected" \
  --reject "failed to restart"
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
  echo "Raw Log: $RAW_LOG"
} > "$RESULT_LOG"

echo "[fsck] result: $result"
echo "[fsck] logs: $LOG_DIR"

if [ "$result" != "PASS" ]; then
  exit 1
fi

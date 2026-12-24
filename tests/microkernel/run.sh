#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
XV6_DIR="$ROOT_DIR/src"
LOG_DIR="$SCRIPT_DIR/logs"
TEST_ARCH="${TEST_ARCH:-riscv}"
LOG_SUFFIX=""
CASE_NAME="microkernel"
if [ "$TEST_ARCH" != "riscv" ]; then
  LOG_SUFFIX="-$TEST_ARCH"
  CASE_NAME="${TEST_ARCH}_microkernel"
fi
RAW_LOG="$LOG_DIR/qemu-microkernel$LOG_SUFFIX.log"
RESULT_LOG="$LOG_DIR/result$LOG_SUFFIX.log"

mkdir -p "$LOG_DIR"

if [ ! -f "$ROOT_DIR/build/$TEST_ARCH/fs.img" ]; then
  echo "[microkernel] fs.img not found"
  echo "Use: make microkernel"
  exit 1
fi

echo "[microkernel] running IPC, FD, console, bcache, and idempotent service-recovery tests"
python3 "$ROOT_DIR/tests/runner/run_qemu_case.py" \
  --case "$CASE_NAME" \
  --xv6-dir "$XV6_DIR" \
  --commands "$SCRIPT_DIR/cmds.sh" \
  --log "$RAW_LOG" \
  --prompt-wait \
  --cmd-timeout 180 \
  --expect "[14/15] testing IPC dependency topology tier truncation... OK" \
  --expect "[15/15] testing capability name table & fork/exec inheritance... OK" \
  --expect "[16/16] testing AsyncCall (ipc_acall/ipc_areap) & grant safety... OK" \
  --expect "=== ALL IPC TESTS PASSED! ===" \
  --expect "fdtest: ASYNC_VFS_CONCURRENCY_OK=81920" \
  --expect "ALL FDTESTS PASSED [TOKEN:FD_CENTRAL_VFSD_OK_9481]" \
  --expect "constest: ASYNC_TX_OK=6000" \
  --expect "constest: ALL_OK" \
  --expect "bcachetest: async_pipeline_and_try_read ok" \
  --expect "bcachetest: ALL_OK" \
  --expect "envtest: ALL_OK [TOKEN:ENV_PATH_7391]" \
  --expect "vfsrecovertest: ALL_OK" \
  --expect "[7b] testing skeleton plan build failure rollback..." \
  --expect "[9/9] verifying post-recovery clean state... OK" \
  --expect "vfsinflighttest: ALL_OK" \
  --expect "vfsfullwritetest: ALL_OK" \
  --expect-count "vfsd: recover fail fstype=ext2 dev=2 stage=plan_build err=-17 queued=2 fresh=1" 1 \
  --expect-count "init: restarted vfsd" 6 \
  --expect-count "init: restarted ext2d" 11 \
  --expect-count "init: restarted fat32d" 1 \
  --expect-count "init: restarted consoled" 1 \
  --expect-count "init: restarted uartd" 1 \
  --expect-count "init: restarted virtio_diskd" 2 \
  --expect-count "init: restarted xv6fsd" 1 \
  --expect-count "svcrecovertest: ALL_OK" 1 \
  --expect-count "MICROKERNEL_DONE" 2 \
  --reject "panic:" \
  --reject "kerneltrap" \
  --reject "FAIL [" \
  --reject "fdtest: FAIL" \
  --reject "constest: FAIL" \
  --reject "bcachetest: FAIL" \
  --reject "envtest: FAIL" \
  --reject "vfsrecovertest: FAIL" \
  --reject "vfsinflighttest: FAIL" \
  --reject "vfsfullwritetest: FAIL" \
  --reject "svcrecovertest: FAIL" \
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

echo "[microkernel] result: $result"
echo "[microkernel] logs: $LOG_DIR"

if [ "$result" != "PASS" ]; then
  exit 1
fi

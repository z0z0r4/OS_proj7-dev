#!/usr/bin/env python3
#
# Automated QEMU crash-recovery harness for xv6fs physical redo WAL and
# unlinked open/cwd orphan inode reclamation.
#
# Usage (from src/ or repo root):
#   python3 test-xv6.py crash
#   python3 test-xv6.py log
#   python3 test-xv6.py forphan
#   python3 test-xv6.py dorphan

import argparse
import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from subprocess import run

SRC_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.dirname(SRC_DIR)
TEST_ARCH = os.environ.get("ARCH") or os.environ.get("TEST_ARCH") or "riscv"
BUILD_DIR = os.path.join(ROOT_DIR, "build", TEST_ARCH)

BSIZE = 1024
FSMAGIC = 0x10203040
DINODE_SIZE = 64
IPB = BSIZE // DINODE_SIZE
T_DIR = 1
T_FILE = 2
LOGSTRESS_CHUNK = 2000

BASE_FS_IMG = None
CRASH_DIR = None
CRASH_FS_IMG = None
ACTIVE_QEMU = None


def copy_disk_image(src_path, dst_path):
    try:
        run(
            ["cp", "--reflink=auto", src_path, dst_path],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except (OSError, subprocess.CalledProcessError):
        shutil.copyfile(src_path, dst_path)


def _handle_sigterm(signum, _frame):
    raise SystemExit(128 + signum)


def ensure_crash_workspace():
    global BASE_FS_IMG, CRASH_DIR, CRASH_FS_IMG
    if CRASH_FS_IMG is not None:
        return

    os.makedirs(BUILD_DIR, exist_ok=True)
    env_src = os.environ.get("XV6_FSIMG_SOURCE")
    kernel_elf = os.path.join(BUILD_DIR, "kernel", "kernel")
    if env_src and os.path.isfile(env_src) and os.path.isfile(kernel_elf):
        BASE_FS_IMG = os.path.abspath(env_src)
    else:
        try:
            run(
                ["make", f"ARCH={TEST_ARCH}", "kernel/kernel", "fs.img"],
                cwd=SRC_DIR,
                check=True,
            )
        except subprocess.CalledProcessError as e:
            print(f"build failed with exit code {e.returncode}")
            sys.exit(1)
        BASE_FS_IMG = os.path.join(BUILD_DIR, "fs.img")

    if not os.path.isfile(BASE_FS_IMG):
        print(f"base fs.img not found: {BASE_FS_IMG}")
        sys.exit(1)

    CRASH_DIR = tempfile.mkdtemp(prefix=f"xv6-crash-{TEST_ARCH}-")
    CRASH_FS_IMG = os.path.join(CRASH_DIR, "fs.img")


def cleanup_crash_workspace():
    global CRASH_DIR, CRASH_FS_IMG
    if CRASH_DIR and os.path.isdir(CRASH_DIR):
        shutil.rmtree(CRASH_DIR, ignore_errors=True)
    CRASH_DIR = None
    CRASH_FS_IMG = None


def fs_img_path():
    ensure_crash_workspace()
    return CRASH_FS_IMG


class QEMU(object):

    def __init__(self, reset=False):
        global ACTIVE_QEMU
        ensure_crash_workspace()
        if reset or not os.path.exists(CRASH_FS_IMG):
            self.reset_fs()
        q = ["make", f"ARCH={TEST_ARCH}", f"FSIMG={CRASH_FS_IMG}", "qemu-prebuilt"]
        self.proc = subprocess.Popen(
            q,
            cwd=SRC_DIR,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            preexec_fn=os.setsid,
        )
        ACTIVE_QEMU = self
        self.output = ""
        self.outbytes = bytearray()
        if not self.wait_output(r"(?:^|\n)\$ ", timeout=30):
            self.error(("initial shell prompt",))
        self.check_no_fault()

    def reset_fs(self):
        try:
            copy_disk_image(BASE_FS_IMG, CRASH_FS_IMG)
        except OSError as e:
            print(f"reset_fs failed: {e}")
            sys.exit(1)

    def save_output(self):
        log_path = os.path.join(BUILD_DIR, "test-xv6-crash.log")
        try:
            os.makedirs(BUILD_DIR, exist_ok=True)
            with open(log_path, "w", encoding="utf-8") as f:
                f.write(self.output)
            print(f"saved crash log: {log_path}")
        except OSError as e:
            print("Failed to save crash output:", e)

    def check_no_fault(self):
        m = re.search(r"(?:panic:|kerneltrap)", self.output)
        if m:
            self.error((f"unexpected kernel fault: {m.group(0)}",))

    def cmd(self, c):
        if isinstance(c, str):
            c = c.encode("utf-8")
        self.proc.stdin.write(c)
        self.proc.stdin.flush()

    def crash(self):
        try:
            pgid = os.getpgid(self.proc.pid)
        except ProcessLookupError:
            pgid = self.proc.pid
        ps = run(
            ["ps", "-o", "pid=,comm=", "-g", str(pgid)],
            stdout=subprocess.PIPE,
            encoding="utf8",
        )
        qemu_pids = []
        for line in ps.stdout.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2 and parts[1].startswith("qemu-system-"):
                qemu_pids.append(int(parts[0]))
        if not qemu_pids:
            ps = run(
                ["ps", "-opid", "--no-headers", "--ppid", str(self.proc.pid)],
                stdout=subprocess.PIPE,
                encoding="utf8",
            )
            qemu_pids = [int(line) for line in ps.stdout.splitlines() if line.strip()]
        if not qemu_pids:
            print("no qemu")
            self.stop()
            sys.exit(1)
        for pid in qemu_pids:
            print("kill", pid)
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

    def stop(self):
        global ACTIVE_QEMU
        try:
            os.killpg(self.proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            self.proc.wait(timeout=1.0)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=2.0)
            except Exception:
                pass
        if ACTIVE_QEMU is self:
            ACTIVE_QEMU = None

    def read(self, timeout=0.5, idle_timeout=0.05):
        fd = self.proc.stdout.fileno()
        hard_deadline = time.time() + timeout
        deadline = hard_deadline
        while True:
            rem = max(0.0, deadline - time.time())
            r, _, _ = select.select([fd], [], [], rem)
            if not r:
                break
            buf = os.read(fd, 4096)
            if not buf:
                break
            self.outbytes.extend(buf)
            self.output = self.outbytes.decode("utf-8", "replace")
            deadline = min(hard_deadline, time.time() + idle_timeout)

    def wait_output(self, pattern, timeout=30, start_pos=0):
        deadline = time.time() + timeout
        while True:
            if re.search(pattern, self.output[start_pos:], re.M):
                return True
            if self.proc.poll() is not None:
                self.read(timeout=0.1)
                return bool(re.search(pattern, self.output[start_pos:], re.M))
            rem = deadline - time.time()
            if rem <= 0:
                return False
            self.read(timeout=min(0.5, rem))

    def lines(self):
        return self.output.splitlines()

    def error(self, regexps=()):
        print("FAIL: match failed", regexps)
        tail = self.lines()[-30:]
        if tail:
            print("--- qemu output tail ---")
            for line in tail:
                print(line)
        self.save_output()
        self.stop()
        sys.exit(1)

    def match(self, *regexps, exit=True):
        lines = self.lines()
        last = -1
        for i, line in enumerate(lines):
            if any(re.match(r, line) for r in regexps):
                print(line)
                last = i
        if last == -1 and exit:
            self.error(regexps)
        l = ""
        if last >= 0:
            l = lines[last]
        return last >= 0, l


def read_superblock(f):
    f.seek(BSIZE)
    sb = f.read(32)
    if len(sb) != 32:
        raise RuntimeError("short superblock read on crash fs.img")
    magic, size, nblocks, ninodes, nlog, logstart, inodestart, bmapstart = (
        struct.unpack("<8I", sb)
    )
    if magic != FSMAGIC or logstart >= size or nlog < 2:
        raise RuntimeError(f"invalid xv6 superblock magic={magic:#x}")
    return {
        "size": size,
        "nblocks": nblocks,
        "ninodes": ninodes,
        "nlog": nlog,
        "logstart": logstart,
        "inodestart": inodestart,
        "bmapstart": bmapstart,
    }


def read_wal_pending_blocks():
    with open(fs_img_path(), "rb") as f:
        sb = read_superblock(f)
        f.seek(sb["logstart"] * BSIZE)
        hdr = f.read(4)
        if len(hdr) != 4:
            raise RuntimeError("short WAL header read on crash fs.img")
        (lh_n,) = struct.unpack("<i", hdr)
        if lh_n < 0 or lh_n >= int(sb["nlog"]):
            raise RuntimeError(f"corrupt WAL header count lh.n={lh_n}")
        return lh_n


def read_dinode(inum):
    with open(fs_img_path(), "rb") as f:
        sb = read_superblock(f)
        if inum <= 0 or inum >= int(sb["ninodes"]):
            raise RuntimeError(f"inode {inum} out of range (ninodes={sb['ninodes']})")
        blk = (inum // IPB) + int(sb["inodestart"])
        off = blk * BSIZE + (inum % IPB) * DINODE_SIZE
        f.seek(off)
        raw = f.read(DINODE_SIZE)
        if len(raw) != DINODE_SIZE:
            raise RuntimeError(f"short dinode read for inum={inum}")
        dtype, major, minor, nlink, size = struct.unpack("<4hI", raw[:12])
        return dtype, nlink, size


def run_shell_cmd(q, cmdline, timeout=20):
    pos = len(q.output)
    q.cmd(cmdline + "\n")
    if not q.wait_output(r"(?:^|\n)\$ ", timeout=timeout, start_pos=pos):
        q.error((f"prompt after: {cmdline}",))
    q.check_no_fault()
    chunk = q.output[pos:]
    lines = [ln.rstrip("\r") for ln in chunk.splitlines()]
    # Drop the echoed command line and trailing shell prompt.
    if lines and cmdline in lines[0]:
        lines = lines[1:]
    if lines and lines[-1].startswith("$ "):
        lines = lines[:-1]
    return lines


def crash_log(delay=1.5):
    q = QEMU(True)
    pos = len(q.output)
    t0 = time.time()
    q.cmd("logstress f0 f1 f2 f3 f4 f5\n")
    # Monitor stdout while waiting: on fast runners (e.g. LoongArch CI)
    # logstress can fill fs.img and exit in <1.5s, leaving an empty log if we
    # keep sleeping blindly past completion.
    finished_early = q.wait_output(
        r"(?:^|\n)\$ |write failed",
        timeout=delay,
        start_pos=pos,
    )
    elapsed = time.time() - t0
    q.crash()
    q.stop()
    return finished_early, elapsed


def recover_log():
    q = QEMU()
    ls_lines = run_shell_cmd(q, "ls", timeout=20)
    found = {}
    for ln in ls_lines:
        if "cannot open" in ln or "cannot stat" in ln:
            q.error((f"unexpected ls error after WAL recovery: {ln}",))
        m = re.match(r"^(f[0-5])\s+(\d+)\s+(\d+)\s+(\d+)$", ln.strip())
        if m:
            name, ftype, ino, size = (
                m.group(1),
                int(m.group(2)),
                int(m.group(3)),
                int(m.group(4)),
            )
            if ftype != T_FILE or ino <= 1 or (size % LOGSTRESS_CHUNK) != 0:
                q.error((f"invalid recovered metadata for {name}: {ln}",))
            found[name] = size

    if not found:
        q.error(("expected at least one recovered logstress file f0..f5",))

    names = sorted(found.keys())
    wc_lines = run_shell_cmd(q, "wc " + " ".join(names), timeout=30)
    wc_seen = {}
    for ln in wc_lines:
        if "read error" in ln or "cannot open" in ln:
            q.error((f"wc failed on recovered file: {ln}",))
        m = re.match(r"^(\d+)\s+(\d+)\s+(\d+)\s+(f[0-5])$", ln.strip())
        if m:
            lines_cnt, words_cnt, bytes_cnt, name = (
                int(m.group(1)),
                int(m.group(2)),
                int(m.group(3)),
                m.group(4),
            )
            exp_size = found.get(name, -1)
            exp_words = 1 if exp_size > 0 else 0
            if lines_cnt != 0 or words_cnt != exp_words or bytes_cnt != exp_size:
                q.error(
                    (f"torn or corrupt content in {name}: wc='{ln}' ls_size={exp_size}",)
                )
            wc_seen[name] = bytes_cnt

    if set(wc_seen.keys()) != set(names):
        q.error(
            (f"wc output missing files: expected {names}, got {sorted(wc_seen.keys())}",)
        )

    run_shell_cmd(q, "echo WAL_POST_RECOVER_OK > wal_probe")
    probe_out = run_shell_cmd(q, "cat wal_probe")
    if not any(ln.strip() == "WAL_POST_RECOVER_OK" for ln in probe_out):
        q.error(("WAL_POST_RECOVER_OK readback failed",))
    run_shell_cmd(q, "rm wal_probe")
    q.stop()

    if read_wal_pending_blocks() != 0:
        raise RuntimeError("WAL header not cleared after recovery and clean transaction")


def forphan():
    q = QEMU(True)
    pos = len(q.output)
    q.cmd("forphan\n")
    if not q.wait_output(r"^wait for kill and reclaim \d+", timeout=15, start_pos=pos):
        q.error((r"^wait for kill and reclaim \d+",))
    _, line = q.match(r"^wait for kill and reclaim \d+")
    m = re.search(r"reclaim (\d+)", line)
    if not m:
        q.error(("orphan inum parse failed",))
    orphan_ino = int(m.group(1))
    q.crash()
    q.stop()

    dtype, nlink, _ = read_dinode(orphan_ino)
    if dtype != T_FILE or nlink != 0:
        raise RuntimeError(
            f"expected on-disk orphaned file inode {orphan_ino} (type={T_FILE}, nlink=0), "
            f"got type={dtype}, nlink={nlink}"
        )
    return orphan_ino


def dorphan():
    q = QEMU(True)
    run_shell_cmd(q, "echo pre > pre_dorphan")
    ls_lines = run_shell_cmd(q, "ls pre_dorphan")
    orphan_ino = None
    for ln in ls_lines:
        m = re.match(r"^pre_dorphan\s+2\s+(\d+)\s+\d+$", ln.strip())
        if m:
            orphan_ino = int(m.group(1))
            break
    if orphan_ino is None:
        q.error(("failed to determine free inum before dorphan",))
    run_shell_cmd(q, "rm pre_dorphan")

    pos = len(q.output)
    q.cmd("dorphan\n")
    if not q.wait_output(r"^wait for kill and reclaim", timeout=15, start_pos=pos):
        q.error((r"^wait for kill and reclaim",))
    q.match(r"^wait for kill and reclaim")
    q.crash()
    q.stop()

    dtype, nlink, _ = read_dinode(orphan_ino)
    if dtype != T_DIR or nlink != 0:
        raise RuntimeError(
            f"expected on-disk orphaned dir inode {orphan_ino} (type={T_DIR}, nlink=0), "
            f"got type={dtype}, nlink={nlink}"
        )
    return orphan_ino


def recover_orphan(expected_ino, unlinked_name, token):
    q = QEMU()
    gone_lines = run_shell_cmd(q, f"ls {unlinked_name}")
    if not any(f"ls: cannot open {unlinked_name}" in ln for ln in gone_lines):
        q.error((f"orphaned entry {unlinked_name} still visible after recovery",))

    run_shell_cmd(q, f"echo {token} > reclaim_probe")
    ls_lines = run_shell_cmd(q, "ls reclaim_probe")
    reused_ino = None
    for ln in ls_lines:
        m = re.match(r"^reclaim_probe\s+2\s+(\d+)\s+\d+$", ln.strip())
        if m:
            reused_ino = int(m.group(1))
            break
    if reused_ino != expected_ino:
        q.error((f"expected reclaimed inode {expected_ino}, got {reused_ino}",))

    cat_lines = run_shell_cmd(q, "cat reclaim_probe")
    if not any(ln.strip() == token for ln in cat_lines):
        q.error((f"reclaim_probe content mismatch for {token}",))
    run_shell_cmd(q, "rm reclaim_probe")
    q.stop()

    dtype, _, _ = read_dinode(expected_ino)
    if dtype != 0:
        raise RuntimeError(
            f"expected inode {expected_ino} freed after rm reclaim_probe, got type={dtype}"
        )
    if read_wal_pending_blocks() != 0:
        raise RuntimeError("WAL header not clean after orphan reclamation probe")


def test_log():
    print("Test recovery of log")
    # Physical redo WAL spends roughly 1/3 of each commit cycle inside
    # install_trans() (between committing and clearing the log header), so
    # allow enough independent random-crash attempts and auto-calibrate the
    # crash delay if logstress finishes early on a fast host.
    base_delay = 1.5
    jitters = (0.0, 0.12, -0.10, 0.20, -0.15)
    for i in range(25):
        delay = max(0.10, base_delay * (1.0 + jitters[i % len(jitters)]))
        finished_early, elapsed = crash_log(delay)
        if finished_early:
            base_delay = max(0.10, min(base_delay * 0.6, elapsed * 0.55))
            print(
                f"log attempt {i+1}: logstress finished early in {elapsed:.2f}s, "
                f"recalibrating delay to {base_delay:.2f}s"
            )
            continue
        pending = read_wal_pending_blocks()
        if pending > 0:
            print(
                f"log attempt {i+1}: caught committed WAL header ({pending} blocks); "
                f"verifying recovery"
            )
            recover_log()
            print("OK")
            return
        print(f"log attempt {i+1} (delay={delay:.2f}s, pending WAL blocks=0)")
    print("FAIL")
    sys.exit(1)


def test_forphan():
    print("Test recovery of an orphaned file")
    orphan_ino = forphan()
    recover_orphan(orphan_ino, "file0", "FORPHAN_RECLAIMED_OK")
    print("OK")


def test_dorphan():
    print("Test recovery of an orphaned directory")
    orphan_ino = dorphan()
    recover_orphan(orphan_ino, "dd", "DORPHAN_RECLAIMED_OK")
    print("OK")


def test_crash():
    test_log()
    test_forphan()
    test_dorphan()


TESTS = (
    ("test_crash", test_crash),
    ("test_log", test_log),
    ("test_forphan", test_forphan),
    ("test_dorphan", test_dorphan),
)


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)

    parser = argparse.ArgumentParser(
        description="Run xv6fs WAL and orphan crash-recovery tests."
    )
    parser.add_argument(
        "testrex",
        help="crash test name or regex (crash, log, forphan, dorphan)",
    )
    args = parser.parse_args()

    matched = [(name, fn) for name, fn in TESTS if re.search(args.testrex, name)]
    if not matched:
        valid = ", ".join(name.removeprefix("test_") for name, _ in TESTS)
        print(f"unknown crash test '{args.testrex}' (expected one of: {valid})")
        sys.exit(1)

    # When 'crash' matches test_crash, avoid running subtests a second time if
    # a broad regex matched both test_crash and individual test_* functions.
    if any(name == "test_crash" for name, _ in matched):
        matched = [("test_crash", test_crash)]

    signal.signal(signal.SIGTERM, _handle_sigterm)

    try:
        for _, fn in matched:
            fn()
    finally:
        if ACTIVE_QEMU is not None:
            ACTIVE_QEMU.stop()
        cleanup_crash_workspace()


if __name__ == "__main__":
    main()

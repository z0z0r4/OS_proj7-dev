#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Concurrent dual-architecture QEMU test suite runner for xv6.

Builds RISC-V and LoongArch64 images once upfront, runs static repository
checks, snapshots immutable per-arch master disk images, and executes all
selected QEMU suites concurrently with isolated disk state and logs.
"""

import argparse
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass

ROOT_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
XV6_DIR = os.path.join(ROOT_DIR, "src")

# Canonical suite catalog: (base_name, loongarch_target, estimated_weight_sec)
# Canonical order matches root Makefile / tests/run_all.sh; dispatch uses
# Longest-Processing-Time-first (weight descending) to minimize makespan.
SUITE_CATALOG = [
    ("test_baseline", "loongarch_baseline", 190),
    ("public_vfs", "loongarch_public_vfs", 10),
    ("ext2", "loongarch_ext2", 30),
    ("fat32", "loongarch_fat32", 22),
    ("error", "loongarch_error", 15),
    ("semantics", "loongarch_semantics", 28),
    ("persist", "loongarch_persist", 38),
    ("smp", "loongarch_smp", 155),
    ("mount_lifecycle", "loongarch_mount_lifecycle", 26),
    ("remount_io", "loongarch_remount_io", 70),
    ("mount_storm", "loongarch_mount_storm", 19),
    ("microkernel", "loongarch_microkernel", 75),
]


@dataclass(frozen=True)
class SuiteTask:
    canonical_idx: int
    target: str
    suite_dir: str
    arch: str
    weight: int

    @property
    def run_script(self) -> str:
        return os.path.join(ROOT_DIR, "tests", self.suite_dir, "run.sh")

    @property
    def runner_log(self) -> str:
        return os.path.join(
            ROOT_DIR, "tests", self.suite_dir, "logs", f"parallel-{self.target}.log"
        )


@dataclass
class SuiteResult:
    task: SuiteTask
    passed: bool
    returncode: int
    elapsed: float
    log_path: str


def default_jobs() -> int:
    env_jobs = os.environ.get("JOBS", "").strip()
    if env_jobs:
        try:
            parsed = int(env_jobs)
            if parsed >= 1:
                return parsed
        except ValueError:
            pass
    cpus = os.cpu_count() or 4
    return min(6, max(2, cpus // 2))


def default_build_jobs() -> int:
    return max(2, os.cpu_count() or 4)


def copy_disk_image(src_path: str, dst_path: str) -> None:
    try:
        subprocess.run(
            ["cp", "--reflink=auto", src_path, dst_path],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except (OSError, subprocess.CalledProcessError):
        shutil.copyfile(src_path, dst_path)


def select_tasks(arch_filter: str, suite_filters: list[str]) -> list[SuiteTask]:
    all_tasks: list[SuiteTask] = []
    idx = 0
    for arch in ("riscv", "loongarch"):
        for base_name, la_target, weight in SUITE_CATALOG:
            target = base_name if arch == "riscv" else la_target
            all_tasks.append(
                SuiteTask(
                    canonical_idx=idx,
                    target=target,
                    suite_dir=base_name,
                    arch=arch,
                    weight=weight,
                )
            )
            idx += 1

    if arch_filter in ("riscv", "loongarch"):
        all_tasks = [t for t in all_tasks if t.arch == arch_filter]

    if not suite_filters:
        return all_tasks

    aliases = {
        "baseline": "test_baseline",
        "test_public_vfs": "public_vfs",
        "test_ext2": "ext2",
        "test_fat32": "fat32",
        "test_error_path": "error",
    }
    wanted_targets: set[str] = set()
    wanted_dirs: set[str] = set()
    known_targets = {t.target for t in all_tasks} | {
        b for b, _, _ in SUITE_CATALOG
    } | {la for _, la, _ in SUITE_CATALOG}
    known_dirs = {b for b, _, _ in SUITE_CATALOG}

    for raw in suite_filters:
        for item in raw.split(","):
            name = item.strip()
            if not name:
                continue
            mapped = aliases.get(name, name)
            if mapped.startswith("loongarch_"):
                if mapped not in known_targets:
                    raise ValueError(f"unknown suite target: {name}")
                wanted_targets.add(mapped)
            elif mapped in known_dirs:
                wanted_dirs.add(mapped)
            elif mapped in known_targets:
                wanted_targets.add(mapped)
            else:
                raise ValueError(f"unknown suite name: {name}")

    selected = [
        t
        for t in all_tasks
        if t.target in wanted_targets or t.suite_dir in wanted_dirs
    ]
    if not selected:
        raise ValueError("no suites matched the requested --arch / --suites filter")
    return selected


def build_arch(arch: str, build_jobs: int, clean: bool) -> float:
    t0 = time.monotonic()
    build_dir = os.path.join(ROOT_DIR, "build", arch)
    os.makedirs(build_dir, exist_ok=True)
    build_log = os.path.join(build_dir, "parallel-build.log")

    child_env = os.environ.copy()
    child_env.pop("MAKEFLAGS", None)
    child_env.pop("MFLAGS", None)
    child_env.pop("FSIMG", None)

    with open(build_log, "w", encoding="utf-8") as logf:
        if clean:
            rc = subprocess.call(
                ["make", "-C", XV6_DIR, f"ARCH={arch}", "clean"],
                stdout=logf,
                stderr=subprocess.STDOUT,
                env=child_env,
            )
            if rc != 0:
                _dump_log_tail(build_log, 60)
                raise RuntimeError(f"make clean failed for ARCH={arch} (rc={rc})")

        rc = subprocess.call(
            [
                "make",
                "-C",
                XV6_DIR,
                f"-j{build_jobs}",
                f"ARCH={arch}",
                "kernel/kernel",
            ],
            stdout=logf,
            stderr=subprocess.STDOUT,
            env=child_env,
        )
        if rc != 0:
            _dump_log_tail(build_log, 80)
            raise RuntimeError(f"kernel build failed for ARCH={arch} (rc={rc})")

        # Always repack fs.img/ext2.img/fat32.img from staged binaries (~0.3s)
        # so prior interactive QEMU runs cannot leak dirty disk state.
        for img_name in ("fs.img", "ext2.img", "fat32.img"):
            img_path = os.path.join(build_dir, img_name)
            try:
                os.remove(img_path)
            except FileNotFoundError:
                pass

        rc = subprocess.call(
            [
                "make",
                "-C",
                XV6_DIR,
                f"-j{build_jobs}",
                f"ARCH={arch}",
                "fs.img",
            ],
            stdout=logf,
            stderr=subprocess.STDOUT,
            env=child_env,
        )
        if rc != 0:
            _dump_log_tail(build_log, 80)
            raise RuntimeError(f"fs.img build failed for ARCH={arch} (rc={rc})")

    return time.monotonic() - t0


def run_repo_check() -> float:
    t0 = time.monotonic()
    script = os.path.join(ROOT_DIR, ".github", "scripts", "check_repo.py")
    proc = subprocess.run(
        [sys.executable, script],
        cwd=ROOT_DIR,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        raise RuntimeError(f"check_repo.py failed (rc={proc.returncode})")
    return time.monotonic() - t0


def baseline_uses_legacy_test_xv6() -> bool:
    run_sh = os.path.join(ROOT_DIR, "tests", "test_baseline", "run.sh")
    try:
        with open(run_sh, "r", encoding="utf-8") as f:
            return "test-xv6.py" in f.read()
    except OSError:
        return False


def wait_legacy_baseline_fs_ready(task: SuiteTask, proc: subprocess.Popen) -> None:
    """Wait past legacy test-xv6.py reset_fs() unlink window (~0.4s) if used."""
    build_fs = os.path.join(ROOT_DIR, "build", task.arch, "fs.img")
    deadline = time.monotonic() + 6.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return
        try:
            with open(task.runner_log, "r", encoding="utf-8", errors="replace") as f:
                content = f.read()
            if "qemu-system-" in content and os.path.isfile(build_fs):
                return
        except OSError:
            pass
        time.sleep(0.05)


def terminate_process_group(proc: subprocess.Popen) -> None:
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    except Exception:
        pass
    try:
        proc.wait(timeout=1.0)
        return
    except subprocess.TimeoutExpired:
        pass
    except Exception:
        pass
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    except Exception:
        pass
    try:
        proc.wait(timeout=2.0)
    except Exception:
        pass


def _dump_log_tail(path: str, max_lines: int = 45) -> None:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
    except OSError:
        return
    tail = lines[-max_lines:]
    print(f"--- {os.path.relpath(path, ROOT_DIR)} (last {len(tail)} lines) ---", flush=True)
    for line in tail:
        sys.stdout.write(line)
    if tail and not tail[-1].endswith("\n"):
        print()
    print("--- end log tail ---", flush=True)


def execute_parallel(
    tasks: list[SuiteTask],
    jobs: int,
    master_imgs: dict[str, str],
    fail_fast: bool,
) -> list[SuiteResult]:
    # Longest-Processing-Time-first dispatch minimizes tail stragglers;
    # interleave architectures on equal weights.
    queue = sorted(
        tasks,
        key=lambda t: (-t.weight, 0 if t.arch == "riscv" else 1, t.canonical_idx),
    )
    total = len(queue)
    legacy_baseline = baseline_uses_legacy_test_xv6()

    # Active entries: (task, proc, log_handle, start_monotonic)
    active: list[tuple[SuiteTask, subprocess.Popen, object, float]] = []
    results: list[SuiteResult] = []
    started_count = 0
    finished_count = 0
    aborted = False

    def _sigterm_handler(signum, _frame):
        raise KeyboardInterrupt(f"received signal {signum}")

    prev_sigterm = signal.signal(signal.SIGTERM, _sigterm_handler)

    try:
        while (queue and not aborted) or active:
            while queue and not aborted and len(active) < jobs:
                task = queue.pop(0)
                started_count += 1
                os.makedirs(os.path.dirname(task.runner_log), exist_ok=True)
                logf = open(task.runner_log, "w", encoding="utf-8")

                env = os.environ.copy()
                env.pop("MAKEFLAGS", None)
                env.pop("MFLAGS", None)
                env.pop("FSIMG", None)
                env["ARCH"] = task.arch
                env["TEST_ARCH"] = task.arch
                env["XV6_FSIMG_SOURCE"] = master_imgs[task.arch]

                t_start = time.monotonic()
                print(
                    f"[START {started_count:02d}/{total:02d}] "
                    f"{task.target:<26s} (arch={task.arch})",
                    flush=True,
                )
                proc = subprocess.Popen(
                    ["bash", task.run_script],
                    cwd=ROOT_DIR,
                    stdin=subprocess.DEVNULL,
                    stdout=logf,
                    stderr=subprocess.STDOUT,
                    env=env,
                    preexec_fn=os.setsid,
                )
                active.append((task, proc, logf, t_start))

                if legacy_baseline and task.suite_dir == "test_baseline":
                    wait_legacy_baseline_fs_ready(task, proc)

            if not active:
                break

            still_running = []
            made_progress = False
            for task, proc, logf, t_start in active:
                rc = proc.poll()
                if rc is None:
                    still_running.append((task, proc, logf, t_start))
                    continue

                made_progress = True
                finished_count += 1
                elapsed = time.monotonic() - t_start
                try:
                    logf.close()
                except Exception:
                    pass
                # Reap any lingering background process in the suite's group.
                terminate_process_group(proc)

                passed = rc == 0
                status = "PASS" if passed else "FAIL"
                rel_log = os.path.relpath(task.runner_log, ROOT_DIR)
                print(
                    f"[{status:<5s} {finished_count:02d}/{total:02d}] "
                    f"{task.target:<26s} {elapsed:6.1f}s  ({rel_log})",
                    flush=True,
                )
                results.append(
                    SuiteResult(
                        task=task,
                        passed=passed,
                        returncode=rc,
                        elapsed=elapsed,
                        log_path=rel_log,
                    )
                )
                if not passed and fail_fast:
                    aborted = True

            active = still_running
            if aborted and active:
                for _task, proc, logf, _t_start in active:
                    terminate_process_group(proc)
                    try:
                        logf.close()
                    except Exception:
                        pass
                active.clear()
                break

            if active and not made_progress:
                time.sleep(0.1)
    except KeyboardInterrupt:
        print("\n[parallel] interrupted; terminating active QEMU process groups...", flush=True)
        for _task, proc, logf, _t_start in active:
            terminate_process_group(proc)
            try:
                logf.close()
            except Exception:
                pass
        raise
    finally:
        signal.signal(signal.SIGTERM, prev_sigterm)

    return sorted(results, key=lambda r: r.task.canonical_idx)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build dual-arch xv6 once and run QEMU suites in parallel."
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=default_jobs(),
        help="concurrent QEMU suites (default: JOBS env or min(6, max(2, cpu_count // 2)))",
    )
    parser.add_argument(
        "--build-jobs",
        type=int,
        default=default_build_jobs(),
        help="parallel compile jobs for upfront make -C src (default: cpu_count)",
    )
    parser.add_argument(
        "--arch",
        choices=("both", "riscv", "loongarch"),
        default="both",
        help="target architecture(s) to run (default: both)",
    )
    parser.add_argument(
        "--suites",
        nargs="+",
        default=[],
        metavar="SUITE",
        help="subset of suites (e.g. microkernel ext2 or loongarch_smp); default all 12",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="run make clean per selected architecture before building",
    )
    parser.add_argument(
        "--skip-build",
        action="store_true",
        help="reuse existing build/<arch>/{kernel/kernel,fs.img} without rebuilding",
    )
    parser.add_argument(
        "--skip-check-repo",
        action="store_true",
        help="skip upfront .github/scripts/check_repo.py validation",
    )
    parser.add_argument(
        "--fail-fast",
        action="store_true",
        help="abort remaining suites immediately on the first suite failure",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.jobs < 1:
        print("ERROR: --jobs must be >= 1", file=sys.stderr)
        return 2

    try:
        tasks = select_tasks(args.arch, args.suites)
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    arches = sorted({t.arch for t in tasks}, key=lambda a: 0 if a == "riscv" else 1)
    effective_jobs = min(args.jobs, len(tasks))

    wall_start = time.monotonic()
    print(
        f"== xv6 Parallel Test Runner: {len(tasks)} suite(s), "
        f"arches={','.join(arches)}, jobs={effective_jobs} ==",
        flush=True,
    )

    if not args.skip_build:
        for arch in arches:
            try:
                dt = build_arch(arch, args.build_jobs, args.clean)
            except RuntimeError as exc:
                print(f"[build] FAIL: {exc}", file=sys.stderr, flush=True)
                return 1
            print(f"[build] ARCH={arch:<9s} kernel + fs.img ready in {dt:.1f}s", flush=True)

    if not args.skip_check_repo:
        try:
            dt = run_repo_check()
        except RuntimeError as exc:
            print(f"[check] FAIL: {exc}", file=sys.stderr, flush=True)
            return 1
        print(f"[check] check_repo.py ALL PASSED ({dt:.1f}s)", flush=True)

    master_dir = tempfile.mkdtemp(prefix="xv6-parallel-master-")
    try:
        master_imgs: dict[str, str] = {}
        for arch in arches:
            src_img = os.path.join(ROOT_DIR, "build", arch, "fs.img")
            if not os.path.isfile(src_img):
                print(f"ERROR: missing {src_img}; run without --skip-build", file=sys.stderr)
                return 1
            dst_img = os.path.join(master_dir, f"fs-{arch}.img")
            copy_disk_image(src_img, dst_img)
            master_imgs[arch] = dst_img

        print(flush=True)
        suite_phase_start = time.monotonic()
        results = execute_parallel(tasks, effective_jobs, master_imgs, args.fail_fast)
        suite_phase_wall = time.monotonic() - suite_phase_start
    except KeyboardInterrupt:
        return 130
    finally:
        shutil.rmtree(master_dir, ignore_errors=True)

    total_wall = time.monotonic() - wall_start
    cumulative_suite_time = sum(r.elapsed for r in results)
    passed_count = sum(1 for r in results if r.passed)
    failed_results = [r for r in results if not r.passed]

    print(flush=True)
    print("=" * 88)
    print(f"{'SUITE':<28s} {'ARCH':<10s} {'STATUS':<8s} {'TIME':>8s}  {'LOG'}")
    print("-" * 88)
    for r in results:
        status = "PASS" if r.passed else "FAIL"
        print(
            f"{r.task.target:<28s} {r.task.arch:<10s} {status:<8s} "
            f"{r.elapsed:7.1f}s  {r.log_path}"
        )
    print("-" * 88)
    speedup = (
        cumulative_suite_time / suite_phase_wall
        if suite_phase_wall > 0 and cumulative_suite_time > 0
        else 1.0
    )
    print(
        f"Summary: {passed_count}/{len(tasks)} PASSED | "
        f"suite sum {cumulative_suite_time:.1f}s | "
        f"QEMU wall {suite_phase_wall:.1f}s ({speedup:.2f}x) | "
        f"total wall {total_wall:.1f}s",
        flush=True,
    )
    print("=" * 88, flush=True)

    if failed_results:
        print(flush=True)
        for r in failed_results:
            print(f"[FAIL] {r.task.target} (rc={r.returncode}):", flush=True)
            _dump_log_tail(os.path.join(ROOT_DIR, r.log_path), 45)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())

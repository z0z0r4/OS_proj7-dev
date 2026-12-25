# AGENTS.md

## Commands and Tiered Verification

Run the narrowest verification tier that matches the change:

- **Tier 0 (every code edit)**: Compile both targets via `make -C src ARCH=riscv kernel/kernel && make -C src ARCH=loongarch kernel/kernel` (which builds the 8 supervised services into `init`'s embedded `services.cpio` and embeds root supervisor `init` into `kernel/kernel`; add `fs.img` when modifying disk user tools/tests), and run `python3 .github/scripts/check_repo.py` (run `bash tests/check_env.sh` if toolchain setup changed).
- **Tier 1 (subsystem or feature change)**: Run the matching focused QEMU suite on **both** architectures concurrently via `make test-parallel SUITES="<suite>"` (or `python3 tests/runner/run_parallel.py --suites <suite>`; single-suite `make <suite> && make run` / `make loongarch_<suite> && make run` also works for interactive runs; note baseline targets are `test_baseline` and `loongarch_baseline`, and other suites are `microkernel`, `public_vfs`, `ext2`, `fat32`, `error`, `semantics`, `persist`, `smp`, `mount_lifecycle`, `remount_io`, `mount_storm`, `fsck`, plus `crash` via `make test-parallel SUITES="crash"` or `python3 test-xv6.py crash` inside `src/`). Use `microkernel` for IPC, capability, FD/console, `bcache`, and service crash-recovery changes, `fsck` for `ext2`/`fat32` dirty-bit self-healing or `VFS_OP_FSCK`/`FS_OP_FSCK` changes, and `crash` for `xv6fs` WAL or orphan-inode recovery changes. For changes strictly confined to one architecture's HAL, you may iterate on that architecture first (`python3 tests/runner/run_parallel.py --arch <arch> --suites <suite>`), then verify both before finishing.
- **Tier 2 (pre-PR or milestone only)**: Full concurrent 28-target dual-architecture regression (13 QEMU suites + WAL/orphan `crash` × 2 arches) via `make verify-all` (or `make test-parallel`, configurable with `JOBS=<N>`), plus `bash tests/full_usertests.sh <arch>` when modifying slow stress paths in `usertests.c`.

If only docs or comments changed, skip Tier 1 and Tier 2 unless requested. Build outputs are isolated per architecture under `build/<arch>/` (`build/riscv/`, `build/loongarch/`), and `tests/runner/run_parallel.py` + `tests/runner/run_qemu_case.py` boot each QEMU session against an isolated temporary `fs.img` copy via `make qemu-prebuilt`. Legacy `make <suite> && make run` still shares `.last-test`/`.last-test-arch`, so use `make test-parallel` / `run_parallel.py` for concurrent suite execution.

## Repo Invariants

- **High code quality & low coupling**: Keep modules small, cohesive, and single-responsibility. Communicate across kernel/service and subsystem boundaries solely through explicit fixed-width headers and ABIs—no hidden shared global state or cross-layer backdoors.
- **Design elegance over test inertia**: Existing tests, user programs, and `param.h` limits were largely written around earlier implementation choices and are not immutable specs. Never contort architecture, invent compatibility shims or stateful hacks, or keep artificial limits merely to avoid touching tests. Prioritize clean, simple, well-reasoned design first; when a better design supersedes old test assumptions, update the tests and user tools to verify the cleaner contract (confirming with the user if intent is ambiguous).
- **Single default boot path**: Keep the kernel and core services on one default build/boot path. Put tests in user programs or host scripts, with at most one lightweight switch for fault injection; do not scatter test-only `BOOT_MODE` branches across core logic.
- **Pure kernel IPC & EP-only capabilities**: The kernel IPC layer owns transport, endpoint capability routing, and isolation mechanics only—zero filesystem, block, or console policy, opcodes, or structs. Capabilities (`ipc_cap` / `CAP_*`) strictly represent communication rights to an IPC endpoint (`CAP_R`/`CAP_W`/`CAP_N`/`CAP_GRANT_R`/`CAP_GRANT_W` + `badge`) and MUST NOT be overloaded as generic kernel object capabilities (e.g., task, VSpace, IRQ, or device capabilities); non-IPC kernel authority uses separate orthogonal kernel tables (as in `irq.c`).
- **Root-cause fixes & honest verification**: When a test script or check fails unintentionally, diagnose and fix the underlying root cause in the implementation (or a broken test/harness assumption). Never patch code to game test-script assertions, hardcode expected outputs, weaken `-Werror`, dumb down assertions to hide bugs, silently fall back to in-kernel subsystems, or inflate timeouts to mask scheduling/IRQ hangs.
- **No string-collision false positives in tests**: Never let test expectations pass by matching echoed command text, prompts, banners, help text, or built-in program strings. Use distinct runtime tokens, exact `--expect-count`, or content readback/checksum verification so assertions prove real execution.
- **Two-strike revert rule**: If two consecutive fix attempts for the same issue fail, revert the current patch back to a clean state and re-analyze the root cause from scratch—never keep stacking speculative patches on top of failed attempts.
- **Critical engineering judgment**: Never treat user prompts or existing assumptions as unquestionable truth. When a requested approach has technical flaws, hidden hardware/concurrency traps, or a simpler, safer design, push back directly with evidence and propose the better alternative; if the user explicitly confirms an override after trade-offs are clear, follow their direction.

## Git, Prompts, and Maintenance Rules

- **Working-tree & remote safety**: Never overwrite, discard, or revert pre-existing uncommitted user changes; inspect `git status` and `git diff` before staging, and stage only files relevant to the current task. Never push to any remote (`git push`) without explicit user approval.
- **Frequent `origin` sync**: Regularly run `git fetch origin` and check upstream changes before starting branches, rebasing, or opening PRs so work never drifts behind newly merged remote commits.
- **Git commit policy**: Do not create commits on your own for routine or small tasks unless the user asks. During large multi-step tasks, you may create intermediate checkpoint commits without prior approval when helpful to isolate stages or manage risk, and must append `-AI` to the commit subject (e.g., `feat(ipc): add endpoint dispatch -AI`).
- **Draft PR policy**: Open and keep every pull request in draft state (`--draft`) unless it is explicitly complete; never create a non-draft PR or mark a draft PR ready for review while work, verification, or open items remain.
- **Key AI prompt logging**: Record engineering-significant prompts (architecture trade-offs, complex root-cause debugging, milestone design shifts) in `docs/AI_prompts/<category>/YYYYMMDD-NNN-brief-description.md` following `docs/AI_prompts/README.md`—preserve verbatim prompts, skip trivial/repetitive Q&A, and strip any secrets.
- **Self-healing stale or inaccurate files**: Agents may directly update stale, outdated, or factually inaccurate documentation, comments, `AGENTS.md`, and `.agents/skills/` files when verified against the live codebase (such as outdated paths, commands, flags, or superseded claims). Confirm with the user before changing architectural invariants, security boundaries, or deleting domain rules.

## Security and Safety Boundaries

- **Credentials & prompt hygiene**: Never commit `.env*`, private keys, API keys, passwords, or tokens anywhere in the repository, including `docs/AI_prompts/` records and logs.
- **Privilege & memory boundaries**: Never bypass user/kernel permission checks, `TRAPFRAME`/`MAXVA` address bounds, DMA bus-master quiescence, or privileged RPC authorization to make a test pass.
- **Destructive commands**: Require explicit user confirmation before destructive operations (`git reset --hard`, `git push --force`, `rm -rf` on tracked or persistent state, or wiping persistent test disk images during failure investigation).
- **Protected & generated files**: Never hand-edit or commit generated build outputs (`build/`, `*.img`, `*.asm`, `*.sym`, `src/user/lib/usys.S`, `src/.arch-*`); regenerate build artifacts via `make`.

## Documentation Orientation

| File | Contains | When to Read |
| :--- | :--- | :--- |
| `docs/architecture/README.md` | Microkernel principles, service topology, IPC/capability/DMA isolation, `init` supervision & recovery contracts, and remaining evolution directions | Before changing syscalls, IPC ABI, device/DMA gates, service boundaries, or recovery semantics |
| `docs/baseline/README.md` | Historical baseline audit (`bugs.md`), dual-arch QEMU/hardware landmines, and engineering traps (`traps.md`) | Before debugging dual-arch build/runtime/hardware failures or checking historical baseline constraints |
| `docs/compliance.md` | Open-source license matrix and per-file third-party source inventory | When adding, removing, or importing source files or third-party tests |
| `docs/AI_prompts/README.md` | Format and policy for recording engineering-significant AI prompts | When logging milestone prompts or adding a new prompt category |
| `Makefile` | Top-level dual-arch test suite targets (13 suites × 2 arches), `test-parallel`, and concurrent `verify-all` pipeline | Before invoking unfamiliar QEMU suites or adding new test targets |

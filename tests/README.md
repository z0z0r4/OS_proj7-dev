# 测试与验证指南（`tests/`）

本目录包含 **xv6 双架构纯机制微内核** 的自动化验证体系，覆盖环境检查、静态仓库门禁、**13 套双架构 QEMU 功能/并发/自愈套件**，以及 `xv6fsd` WAL 崩溃恢复测试（共 **28 项双架构回归目标**）。

---

## 1. 环境自检与静态门禁

```bash
# 检查宿主工具链、e2fsprogs、双架构交叉编译器与 QEMU 版本
bash tests/check_env.sh

# 静态检查：Markdown 相对链接、禁止追踪的构建产物/敏感文件、
# 内核 IPC/ABI 纯洁性及全部 8 类内核 ELF 禁用符号
python3 .github/scripts/check_repo.py
```

---

## 2. 推荐验证方式（并发隔离运行）

`tests/runner/run_parallel.py`（顶层入口 `make test-parallel` / `make verify-all`）会先统一构建双架构镜像并执行静态检查，再为每场 QEMU 会话创建独立的临时 `fs.img` 副本并发执行，互不污染磁盘状态：

```bash
# 全量双架构回归（环境检查 + 28 项并发目标）
make verify-all

# 仅并发运行指定套件（双架构）
make test-parallel SUITES="microkernel fsck crash"

# 仅在单架构上迭代调试
python3 tests/runner/run_parallel.py --arch riscv --suites microkernel fsck

# 手动指定并发度
make test-parallel JOBS=4

# 单架构完整慢速 usertests 压测（73 项：67 quick + 6 slow）
bash tests/full_usertests.sh riscv
bash tests/full_usertests.sh loongarch
```

---

## 3. 28 项双架构测试套件矩阵

| 套件名 | RISC-V 目标 | LoongArch64 目标 | 验证范围 |
| :--- | :--- | :--- | :--- |
| **快速基线** | `test_baseline` | `loongarch_baseline` | `usertests -q` POSIX 进程/虚存/文件基线回归 |
| **公共 VFS** | `public_vfs` | `loongarch_public_vfs` | 跨文件系统 VFS 公共接口（赛题官方测例 `test1`/`test2`） |
| **ext2** | `ext2` | `loongarch_ext2` | ext2 挂载、读写、长文件名、大文件、覆盖与删除 |
| **FAT32** | `fat32` | `loongarch_fat32` | FAT32 8.3 与 VFAT LFN 创建、读写、嵌套目录与删除 |
| **错误路径** | `error` | `loongarch_error` | VFS 非法参数、I/O 错误注入与边界稳定性 |
| **挂载语义** | `semantics` | `loongarch_semantics` | 挂载父目录、跨挂载点 `..`、防误删与链接语义 |
| **持久化** | `persist` | `loongarch_persist` | 跨重启 ext2 / FAT32 数据落盘一致性 |
| **多核并发** | `smp` | `loongarch_smp` | 多核并发读写、COW 与卸载压测 |
| **挂载生命周期** | `mount_lifecycle` | `loongarch_mount_lifecycle` | 挂载 / 卸载状态机边界与引用保护 |
| **反复重挂载** | `remount_io` | `loongarch_remount_io` | 反复重挂载 I/O 与私有 `bcache` 一致性 |
| **挂载风暴** | `mount_storm` | `loongarch_mount_storm` | 高频并发挂载 / 卸载与防饥饿退避压测 |
| **微内核核心** | `microkernel` | `loongarch_microkernel` | IPC/能力、拓扑截断、FD/终端、bcache 与全部 7 服务崩溃自愈 |
| **文件系统自愈** | `fsck` | `loongarch_fsck` | 离线 `/fsck`、脏位自动修复与 ext2/FAT32 崩溃孤儿回收 |
| **WAL 崩溃恢复** | `crash` | `loongarch_crash` | `xv6fsd` WAL 日志重放与孤儿 inode/目录恢复 |

---

## 4. 传统单套件交互运行

如需单套件查看串口交互日志，可使用顶层 `Makefile` 的 `prepare + run` 流程（注意该方式共享 `.last-test` 状态文件，适合串行调试）：

```bash
# 示例：RISC-V 与 LoongArch64 分别运行 public_vfs
make public_vfs && make run
make loongarch_public_vfs && make run

# 单独运行 WAL 崩溃恢复脚本
(cd src && ARCH=riscv python3 test-xv6.py crash)
(cd src && ARCH=loongarch python3 test-xv6.py crash)
```

# 开源许可证与第三方源码合规说明

本文档依据《2026年全国大学生计算机系统能力大赛操作系统设计赛中西部与华南区域赛章程》第七章（知识产权与学术诚信）与《2026年全国大学生计算机系统能力大赛操作系统设计赛中西部与华南区域赛技术方案》第 3.2 节（关于开源的说明）编写，完整记录本项目的开源许可证体系、基线仓库锚点、第三方源码来源及逐文件合规清单。

---

## 1. 许可证总览

| 作品组成部分 | 适用开源协议 | 许可证全文位置 |
| :--- | :--- | :--- |
| 本队（`OS_proj7-dev` / `xv6-microkernel`）新增及修改代码 | **BSD-2-Clause** | [LICENSE](../LICENSE)、[BSD-2-Clause.txt](../LICENSES/BSD-2-Clause.txt) |
| 2026 北航扩展版基线（`xv6-vfs-hal` / "颜值爆表"团队）新增代码 | **BSD-2-Clause** | [LICENSE](../LICENSE)、[BSD-2-Clause.txt](../LICENSES/BSD-2-Clause.txt) |
| 上游 MIT `xv6-riscv rev5` 原始代码 | **MIT** | [src/LICENSE](../src/LICENSE)、[MIT.txt](../LICENSES/MIT.txt) |
| LoongArch 移植基础层（衍生自 `xv6-loongarch-exp`） | **MIT AND BSD-2-Clause** | [MIT.txt](../LICENSES/MIT.txt)、[BSD-2-Clause.txt](../LICENSES/BSD-2-Clause.txt) |
| 官方 VFS 评测用例（`yanjun-wen/xv6-extend-vfs`） | **GPL-3.0-only** | [GPL-3.0-only.txt](../LICENSES/GPL-3.0-only.txt)、[VFS_TESTS_PIN.txt](../tests/VFS_TESTS_PIN.txt) |
| 本队技术文档、架构设计文档、基线审计与 AI 提示词记录 | **CC-BY-SA-4.0** | [CC-BY-SA-4.0.txt](../LICENSES/CC-BY-SA-4.0.txt) |
| 赛事官方章程、技术方案与赛题文件（`docs/official/`） | 归大赛组委会所有 | 见 [docs/official/](official/赛题.md) |

> **合规与版本历史说明**：为保持与上游 `xv6-riscv rev5` 及 `xv6-vfs-hal` 基线的文件最小化差异、避免对百余个继承文件做纯注释改写污染提交历史，本项目沿用上游与基线仓库的既有文件头约定（`src/` 既有 `SPDX-License-Identifier: BSD-2-Clause` 标注完整保留），其余继承与新增源码均通过根目录 [LICENSE](../LICENSE)、[src/LICENSE](../src/LICENSE)、[NOTICE](../NOTICE)、[tests/VFS_TESTS_PIN.txt](../tests/VFS_TESTS_PIN.txt) 与本文档进行明确声明与逐文件归属映射。
>
> **GPL-3.0 隔离与兼容说明**：`yanjun-wen/xv6-extend-vfs` 下的 `src/user/tests/test1.c`、`src/user/tests/test2.c`、`src/tests/hello.c` 与 `src/tests/cmds.sh` 为独立的用户态测试程序与测试脚本，不与内核 ELF 或其他用户态服务静态链接；依据《技术方案》第 3.2 节"允许部分代码参考或使用遵循开源（GPL 等）协议的操作系统或软件模块"的规定，完整保留其 `GPL-3.0-only` 许可证全文及来源声明。

---

## 2. 上游基线与第三方来源总表

| 上游项目 / 资料 | 仓库链接 / 来源 | 锚定版本 | 许可证 | 使用方式与修改范围 |
| :--- | :--- | :--- | :--- | :--- |
| **MIT xv6-riscv rev5** | https://github.com/mit-pdos/xv6-riscv/releases/tag/xv6-riscv-rev5 | Tag `xv6-riscv-rev5` (`7d7adbb1b0acbd67c9766a20d0f9900fef2789fa`) | MIT | 核心操作系统基础源码与 `src/LICENSE`；部分文件经基线与本队重构修改 |
| **MIT xv6-riscv labs (`cow`)** | https://github.com/mit-pdos/xv6-riscv | `cowtest.c` | MIT | 借鉴 `cowtest.c` 测试逻辑并由本队适配 RISC-V / LoongArch64 双架构（`src/user/tests/cowtest.c`） |
| **2026 北航扩展版（"颜值爆表"团队 `xv6-vfs-hal`）** | https://gitlab.eduxiji.net/educg-group-48534-3136859/T2026100069911110-2748 | 赛题指定基线版本 | BSD-2-Clause（代码）/ CC-BY-SA 4.0（文档） | 本项目起点基线：VFS、ext2、FAT32、块设备抽象、双架构 HAL、测试运行器及 Web 教学控制台 |
| **xv6-loongarch-exp** | https://github.com/SKT-CPUOS/xv6-loongarch-exp | `main` | MIT / xv6 衍生 | LoongArch64 启动、异常/中断、TLB、APIC/EXTIOI 与页表移植基础，经 `xv6-vfs-hal` 与本队大量修改 |
| **xv6-extend-vfs（赛题官方 VFS 测例）** | https://github.com/yanjun-wen/xv6-extend-vfs | Commit `21a6ac6805e3f7309da5576423eb4feb0efc8566` | GPL-3.0-only | 引入独立用户态测试源码与命令脚本（`src/user/tests/test1.c`、`src/user/tests/test2.c`、`src/tests/hello.c`、`src/tests/cmds.sh`） |
| **Web 控制台 npm 依赖** | [web/package.json](../web/package.json) / [web/package-lock.json](../web/package-lock.json) | 见 `package-lock.json` | MIT / ISC / Apache-2.0 | 仅通过 npm 声明安装，未将第三方构建产物直接入库 |
| **架构与指令集参考手册** | xv6-riscv-book、RISC-V ISA Manual、LoongArch Reference Manual | — | — | 仅作规范查阅参考，未复制源码 |

---

## 3. 逐文件 / 逐目录来源与许可证清单

### 3.1 内核与构建核心（`src/`）

| 文件 / 目录 | 来源归属 | 许可证 | 声明方式 |
| :--- | :--- | :--- | :--- |
| `src/kernel/core/initramfs.c`、`src/kernel/mm/pmem.c`、`src/kernel/mm/uvm.c`、`src/kernel/dev/devmap.c`、`src/kernel/dev/early_uart.c`、`src/user/lib/ipc_loop.h`、`src/user/lib/bcache.c`、`src/user/lib/bcache.h`、`src/user/srv/uartd.c`、`src/user/srv/consoled.c`、`src/user/srv/virtio_diskd.c`、`src/user/srv/vfsd.c`、`src/user/srv/vfs_dcache.c`、`src/user/srv/vfs_fd.c`、`src/user/srv/vfs_fs.c`、`src/user/srv/vfs_mount.c`、`src/user/srv/vfs_internal.h`、`src/user/srv/fs_server.c`、`src/user/srv/fs_server.h`、`src/user/srv/xv6fsd.c`、`src/user/srv/xv6fs_log.c`、`src/user/srv/xv6fs_log.h`、`src/user/srv/ext2d.c`、`src/user/srv/fat32d.c`、`src/user/tests/constest.c`、`src/user/tests/fdtest.c`、`src/user/tests/bcachetest.c`、`src/user/tests/dvmmaptest.c`、`src/user/tests/pmemtest.c`、`src/user/tests/svcrecovertest.c`、`src/user/tests/vfsrecovertest.c`、`src/user/tests/vfsinflighttest.c`、`src/user/tests/vfsfullwritetest.c` | 本队（`OS_proj7-dev`）原创 | `BSD-2-Clause` | 文件首行 `SPDX-License-Identifier: BSD-2-Clause` + 根 [LICENSE](../LICENSE) |
| `src/abi/blk_abi.h`、`src/abi/console_abi.h`、`src/abi/exec_abi.h`、`src/abi/fs_abi.h`、`src/abi/proc_hook_abi.h`、`src/abi/uart_abi.h`、`src/abi/vfs_abi.h`、`src/include/fs_param.h`、`src/kernel/include/ipc.h`、`src/kernel/include/irq.h`、`src/kernel/include/devdrv.h`、`src/kernel/include/initramfs.h`、`src/kernel/ipc/ipc.c`、`src/kernel/dev/irq.c`、`src/mkfs/mkcpio.py`、`src/user/lib/env.c`、`src/user/tests/ipctest.c`、`src/user/tests/envtest.c` | 本队（`OS_proj7-dev`）原创 | `BSD-2-Clause` | 根 [LICENSE](../LICENSE) 与本文档统一覆盖 |
| `src/user/tests/cowtest.c` | 衍生自 MIT xv6-riscv labs (`cowtest.c`)，本队双架构适配 | `MIT` | [src/LICENSE](../src/LICENSE)、[NOTICE](../NOTICE) 与本文档统一覆盖 |
| `src/kernel/arch/riscv/hal.c`、`src/mkfs/mkfat32.c`、`src/user/bin/mount.c`、`src/user/bin/umount.c`、`src/user/tests/hello.c`、`src/user/tests/bigfile.c`、`src/user/tests/umountstress.c`、`src/user/tests/unlinkopen.c` | 2026 北航扩展版（`xv6-vfs-hal`），部分经本队重构 | `BSD-2-Clause` | 文件首行保留 `SPDX-License-Identifier: BSD-2-Clause` + 根 [LICENSE](../LICENSE) |
| `src/hello.c`、`src/kernel/arch/loongarch/hal.c`、`src/user/tests/vfsbench.c` | 2026 北航扩展版（`xv6-vfs-hal`），部分经本队调整 | `BSD-2-Clause` | 根 [LICENSE](../LICENSE)、[NOTICE](../NOTICE) 与本文档统一覆盖 |
| `src/kernel/arch/loongarch/` 其余文件（`apic.c`、`asm.h`、`entry.S`、`extioi.c`、`kernel.ld`、`kernelvec.S`、`loongarch.h`、`merror.S`、`start.c`、`swtch.S`、`tlbrefill.S`、`trap.c`、`uservec.S`、`vm.c`）及 `src/user/lib/user_loongarch.ld` | 衍生自 `xv6-loongarch-exp`，经 `xv6-vfs-hal` 与本队大量修改 | `MIT AND BSD-2-Clause` | [src/LICENSE](../src/LICENSE)、根 [LICENSE](../LICENSE)、[NOTICE](../NOTICE) 与本文档统一覆盖 |
| `src/user/tests/test1.c`、`src/user/tests/test2.c`、`src/tests/hello.c`、`src/tests/cmds.sh` | `yanjun-wen/xv6-extend-vfs` 官方测例 | `GPL-3.0-only` | [GPL-3.0-only.txt](../LICENSES/GPL-3.0-only.txt)、[VFS_TESTS_PIN.txt](../tests/VFS_TESTS_PIN.txt)、[NOTICE](../NOTICE) 与本文档明确说明（`cmds.sh` 因 xv6 [sh.c](../src/user/bin/sh.c) 不支持 `#` 注释行而保持原样） |
| 经 `xv6-vfs-hal` / 本队修改的原 `xv6-riscv rev5` 文件（`src/Makefile`、`src/test-xv6.py`、`src/include/file.h`、`src/kernel/include/defs.h`、`src/kernel/include/memlayout.h`、`src/kernel/include/param.h`、`src/kernel/include/proc.h`、`src/kernel/include/riscv.h`、`src/kernel/include/syscall.h`、`src/kernel/core/exec.c`、`src/kernel/core/main.c`、`src/kernel/core/printf.c`、`src/kernel/core/proc.c`、`src/kernel/core/spinlock.c`、`src/kernel/core/string.c`、`src/kernel/core/syscall.c`、`src/kernel/core/sysproc.c`、`src/kernel/mm/kalloc.c`、`src/kernel/arch/riscv/kernel.ld`、`src/kernel/arch/riscv/kernelvec.S`、`src/kernel/arch/riscv/plic.c`、`src/kernel/arch/riscv/start.c`、`src/kernel/arch/riscv/trap.c`、`src/kernel/arch/riscv/vm.c`、`src/mkfs/mkfs.c`、`src/user/lib/printf.c`、`src/user/lib/ulib.c`、`src/user/lib/umalloc.c`、`src/user/lib/user.h`、`src/user/lib/usys.pl`、`src/user/srv/init.c`、`src/user/bin/cat.c`、`src/user/bin/echo.c`、`src/user/bin/grep.c`、`src/user/bin/kill.c`、`src/user/bin/ln.c`、`src/user/bin/ls.c`、`src/user/bin/mkdir.c`、`src/user/bin/rm.c`、`src/user/bin/sh.c`、`src/user/bin/wc.c`、`src/user/tests/dorphan.c`、`src/user/tests/forktest.c`、`src/user/tests/forphan.c`、`src/user/tests/grind.c`、`src/user/tests/logstress.c`、`src/user/tests/stressfs.c`、`src/user/tests/usertests.c`、`src/user/tests/zombie.c`） | 源自 MIT `xv6-riscv rev5`，经 `xv6-vfs-hal` 及/或本队修改 | `MIT AND BSD-2-Clause` | 保留原 [src/LICENSE](../src/LICENSE)，增量改动由根 [LICENSE](../LICENSE) 与本文档覆盖 |
| 未改动的原 `xv6-riscv rev5` 文件（`src/LICENSE`、`src/README`、`src/include/fcntl.h`、`src/include/fs.h`、`src/include/stat.h`、`src/kernel/include/elf.h`、`src/kernel/include/spinlock.h`、`src/kernel/include/types.h`、`src/kernel/include/vm.h`、`src/kernel/arch/riscv/entry.S`、`src/kernel/arch/riscv/swtch.S`、`src/kernel/arch/riscv/trampoline.S`、`src/user/lib/user_riscv.ld`） | MIT `xv6-riscv rev5` 原版 | `MIT` | 完整保留原 [src/LICENSE](../src/LICENSE) |

### 3.2 测试框架、自动化检查与工程配置（`tests/`、`.github/`、根目录）

| 文件 / 目录 | 来源归属 | 许可证 | 说明 |
| :--- | :--- | :--- | :--- |
| `tests/VFS_TESTS_PIN.txt` | 源自 `xv6-vfs-hal` 测例版本锚定文件，本队补充恢复 | `BSD-2-Clause` | 锚定 `yanjun-wen/xv6-extend-vfs` commit `21a6ac68` |
| `tests/runner/run_parallel.py`、`tests/microkernel/run.sh`、`tests/microkernel/cmds.sh` | 本队（`OS_proj7-dev`）原创 | `BSD-2-Clause` | 双架构并发 QEMU 回归调度器（首行含 `SPDX-License-Identifier: BSD-2-Clause`）及微内核核心机制与服务崩溃自愈回归套件，由根 [LICENSE](../LICENSE) 与本文档统一覆盖 |
| `tests/check_env.sh`、`full_usertests.sh`、`run_all.sh`、`tests/runner/run_qemu_case.py`、其余 `tests/*/run.sh` 与 `tests/*/cmds.sh` | 源自 `xv6-vfs-hal`，经本队双架构改造 | `BSD-2-Clause` | 由根 [LICENSE](../LICENSE) 与本文档统一覆盖 |
| `Makefile`、`Dockerfile` | 源自 `xv6-vfs-hal`，经本队重构双架构隔离构建 | `BSD-2-Clause` | 由根 [LICENSE](../LICENSE) 与本文档统一覆盖 |
| `.github/scripts/check_repo.py`、`.github/workflows/*`、`.github/actions/*`、`AGENTS.md`、`.agents/*` | 本队（`OS_proj7-dev`）原创 | `BSD-2-Clause` / `CC-BY-SA-4.0` | 由根 [LICENSE](../LICENSE) 与本文档统一覆盖 |

### 3.3 Web 教学控制台（`web/`）

| 文件 / 目录 | 来源归属 | 许可证 | 说明 |
| :--- | :--- | :--- | :--- |
| `web/server/*`、`web/src/*`、`web/scripts/*`、`web/vite.config.js` | 源自 `xv6-vfs-hal`，经本队微调测试 | `BSD-2-Clause` | 由根 [LICENSE](../LICENSE) 与本文档统一覆盖 |
| `web/README.md`、`web/README.en.md` | 源自 `xv6-vfs-hal` | `CC-BY-SA-4.0` | 由文档协议 [CC-BY-SA-4.0.txt](../LICENSES/CC-BY-SA-4.0.txt) 覆盖 |
| `web/package.json` 直接依赖包 | 第三方 npm 开源包 | 见下表 | 运行与构建期通过 npm 拉取 |

`web/package.json` 直接依赖的第三方 npm 包许可证核查清单（依据 [web/package-lock.json](../web/package-lock.json)）：

| 包名 | 锁定版本 | 许可证 | 用途 |
| :--- | :--- | :--- | :--- |
| `@vitejs/plugin-react` | `4.7.0` | `MIT` | Vite React 编译插件（dev） |
| `@xterm/addon-fit` | `0.10.0` | `MIT` | xterm.js 自适应插件 |
| `@xterm/xterm` | `5.5.0` | `MIT` | 浏览器交互式串口终端组件 |
| `@xyflow/react` | `12.11.3` | `MIT` | 调用链可视化拓扑组件 |
| `concurrently` | `9.2.4` | `MIT` | 开发模式前后端并行启动（dev） |
| `express` | `5.2.1` | `MIT` | Node.js HTTP 服务与静态托管 |
| `lucide-react` | `0.468.0` | `ISC` | 前端矢量图标库 |
| `playwright-core` | `1.62.1` | `Apache-2.0` | 自动化端到端 QA 检查（dev） |
| `react` / `react-dom` | `19.2.8` | `MIT` | 前端 UI 运行时框架 |
| `vite` | `7.3.6` | `MIT` | 前端构建与开发服务器（dev） |
| `ws` | `8.21.3` | `MIT` | 终端实时流 WebSocket 服务端 |

---

## 4. 文档许可证说明

除 `docs/official/` 目录中由大赛组委会发布的官方章程、技术方案与赛题外，本仓库中所有由项目团队撰写或维护的文档（包含 [README.md](../README.md)、[架构设计文档](architecture/README.md)、[基线审计文档](baseline/README.md)、[AI 提示词归档](AI_prompts/README.md) 及本文档）均遵循 **Creative Commons Attribution-ShareAlike 4.0 International（CC-BY-SA 4.0）** 开源协议，协议全文见 [CC-BY-SA-4.0.txt](../LICENSES/CC-BY-SA-4.0.txt)。

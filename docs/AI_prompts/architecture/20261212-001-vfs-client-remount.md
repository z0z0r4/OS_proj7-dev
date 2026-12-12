# xv6fsd 新 VFS 客户端重新挂载

- **日期**：2026-12-12
- **作者**：suxinlan
- **工具**：Claude Code
- **模型**：deepseek-v4-flash

## 任务说明

Fix 01：在 vfsd 崩溃并被 init 以新 PID 重启后，使 xv6fsd 能在正确回收旧客户端遗留 inode 引用后，允许新 VFS 实例重新挂载根 xv6fs 卷。任务包含实施前的最小正确性审查（sender_pid 身份、旧引用回收、WAL/缓存/在途请求）、最小修改、专项恢复测试 A/B/C 以及双架构验证要求。

## Prompt

````text
# OS_proj7-dev — Fix 01：xv6fsd 新 VFS 客户端重新挂载

## 一、开发背景与工作原则

当前项目正在进行微内核化重构。

本次工作属于持续改进计划中的一个独立小任务，而不是启动一个大规模的文件系统恢复项目。

开发原则：

1. 从操作系统需要保证的功能出发。
2. 每次只修复一个边界明确、能够独立验证的缺口。
3. 优先研究已有操作系统的设计，再确定最小可行方案。
4. 不为了修复一个问题而顺手重构其他子系统。
5. 不与其他队友正在开展的工作争夺代码区域。
6. 修复完成后重新审视整个项目，决定下一个最有价值的问题。

## 二、本次具体问题

当前架构中：

- init 负责启动和监督用户态服务。
- vfsd 是用户态 VFS 服务。
- xv6fsd 是用户态 xv6 文件系统服务。
- vfsd 启动时必须先挂载根文件系统。
- xv6fsd 已经挂载过一次后，会拒绝再次挂载。
- vfsd 崩溃并被 init 重启后，新实例使用不同的进程 PID。
- 新 vfsd 无法重新挂载根卷，导致启动失败。

相关源码证据此前已在 HEAD 0f537b4 完成审查：

- src/user/vfsd.c：vfs_mount_root()、fs_mount_volume()
- src/user/xv6fsd.c：handle_mount()、handle_forget()、xv6_reclaim_inode()
- src/user/init.c：launch_vfsd()、wait_service_ping()
- src/kernel/ipc.c：sender_pid 的内核注入路径

本次目标：

**使 xv6fsd 能识别旧 VFS 实例退出后的新客户端，并在正确处理旧客户端遗留状态后，允许新 vfsd 重新挂载根文件系统。**

这不是恢复旧 VFS 的 FD、cwd 或 pipe，而是恢复根文件系统服务的可用性。

## 三、开始前的工程检查

当前预期开发环境：

- 分支：feat/vfs-exit-cleanup
- 基线：0f537b4
- 工作区：clean

首先检查：

```bash
git status --short --branch
git branch --show-current
git rev-parse HEAD
git fetch origin
git rev-parse origin/main
```

如果当前分支错误、工作区存在未确认修改，或者远程 main 已经前进，先停止并报告，不要擅自同步。

然后阅读：

- AGENTS.md
- .agents/skills/xv6-ipc-boundary/SKILL.md
- .agents/skills/xv6-fs-compatibility/SKILL.md
- docs/architecture/README.md
- docs/prompts 中已有的 AI 提示词记录格式

以当前源码为准，不得直接复用旧压缩包中的代码分析。

## 四、实施前必须完成的最小正确性审查

这次允许进入实现阶段，但不能省略关键正确性检查。

### 4.1 确认客户端身份

检查 req->sender_pid：

1. 是否由内核可靠注入？
2. 用户态能否伪造？
3. 哪些进程持有 xv6fsd 的有效 IPC capability？
4. 是否只有一个有效 VFS 客户端？
5. init 是否确保旧 vfsd 退出并被 wait 回收后才启动新实例？

只有证明不同 PID 的 MOUNT 请求可以可靠代表客户端实例切换，才能采用 PID 方案。

不要仅凭 PID 不同就假设旧客户端死亡。

如果现有 Capability 分发或服务启动顺序无法保证这一点，停止实现并报告。

### 4.2 检查旧客户端遗留引用

这是本次最重要的正确性要求。

详细检查：

- vfs_refs
- nlookup
- inode ref
- nlink
- inode cache
- handle_forget()
- xv6_reclaim_inode()
- 其他 inode 释放路径

考虑以下场景：

1. 创建文件 A。
2. 打开文件 A。
3. unlink 文件 A。
4. 保留打开引用。
5. vfsd 异常退出。
6. 新 vfsd 启动并重新挂载。

必须明确回答：

旧 VFS 的最后一个文件引用尚未通过 FORGET 释放时，新客户端建立之前如何处理？

不能简单地把引用计数设为零后 memset 整张 inode table。

必须确保：

- nlink > 0 的文件不会被误删。
- nlink == 0 且已经失去所有客户端引用的 inode 能够正确 reclaim。
- 已提交的文件系统数据不会丢失。
- 不重复执行 inode/data block 释放。
- 不留下永久占用的孤儿 inode。

优先复用已有的 inode 引用释放和 reclaim 机制。

如果现有结构无法安全完成上述处理，先停止，不得通过直接清零缓存来掩盖问题。

### 4.3 检查缓存和日志

检查：

- bcache 状态及 invalidate 语义；
- WAL 是否存在尚未完成事务；
- xv6fsd 是否为单线程请求处理；
- 新 MOUNT 到达时是否可能仍有旧客户端请求在途。

不能假设写穿缓存就意味着可以无条件清空所有状态。

如果存在未完成事务，必须先明确其完成或恢复策略。

## 五、具体实施要求

确认上述不变量成立后，实施最小修改。

建议设计：

### 5.1 客户端实例记录

在 xv6fsd 的挂载状态中记录当前 VFS 客户端 PID。

具体字段名和初始化值由现有代码风格决定。

要求：

- 首次 MOUNT：正常初始化并记录发送方 PID。
- 同一 PID 重复 MOUNT：继续拒绝，保持现有行为。
- 不同 PID 的新 MOUNT：只有在旧客户端死亡条件已被证明时才允许进入旧会话清理。
- 清理完成后重新执行正常的文件系统挂载初始化。
- 新挂载成功后记录新 PID。

不要增加不必要的 generation 系统或公共 ABI。

### 5.2 旧客户端状态清理

必须先处理旧客户端遗留的文件系统引用，再重建内存状态。

要求：

- 处理旧客户端拥有的 vnode/inode 引用。
- 正确回收已 unlink 且不再具有有效引用的 inode。
- 保留仍然链接在文件系统中的文件。
- 清理已失效的内存缓存状态。
- 保留磁盘上已经提交的数据。
- 最终确保系统处于明确的 mounted 或 unmounted 状态。

不要无条件 memset 含锁、引用计数或其他资源所有权信息的结构体。

不要为了完成重挂载而改变正常 unlink、close、FORGET 的行为。

### 5.3 失败处理

新挂载初始化失败时：

- 服务不能保留虚假的 mounted 状态。
- 新客户端不能被错误登记为已经挂载成功。
- 必须允许按照当前协议安全地重试，或者明确返回失败。
- 不允许遗留半初始化的 inode table 或缓存状态。

不修改公共 IPC ABI，不增加 syscall，不修改其他服务的协议。

## 六、测试要求

增加专门的 VFS 恢复测试。

先检查现有 svcrecovertest、findpid、kill、wait_restart 等测试工具，尽量复用现有模式。

测试至少包含：

### 测试 A：根文件系统恢复

1. 在根卷创建文件。
2. 写入确定的数据。
3. 记录旧 vfsd PID。
4. kill 旧 vfsd。
5. 在有限轮询时间内等待新 vfsd 启动。
6. 确认新 PID 不同。
7. 恢复测试进程的 console stdio。
8. 重新读取之前写入的数据。
9. 创建新文件、写入、读取、删除。
10. 输出明确的成功标识。

### 测试 B：孤儿 inode 回收

使用现有测试接口设计：

1. 创建文件 A。
2. 打开 A。
3. unlink A。
4. 保留文件引用。
5. 强制终止 vfsd。
6. 让新 VFS 重新挂载。
7. 验证 A 不会重新出现在目录中。
8. 验证其 inode 和数据块最终被正确回收。

如果现有用户态测试无法直接观测 inode 回收，研究是否存在更合适的测试方式。

不能为了通过测试而新增生产环境调试接口。

### 测试 C：重复恢复

至少重复两次 VFS 崩溃和重启，检查：

- 没有 crash loop。
- 根卷持续可访问。
- 文件内容保持正确。
- inode 资源没有持续泄漏。

新增测试必须符合项目现有测试幂等要求。

## 七、明确的修改边界

本轮只处理 xv6fsd 的根文件系统客户端实例切换。

允许修改：

- src/user/xv6fsd.c
- 新增独立的 vfsrecovertest.c（确认必要后）
- 必要的 Makefile / 测试注册文件
- 按项目规范记录关键 AI 提示词

必要时更新架构文档中关于 VFS 重启恢复能力的说明，但不能提前宣称尚未完成的 ext2/FAT32 重启恢复已经得到支持。

明确不修改：

- src/kernel/proc.c
- src/kernel/ipc.c
- src/user/vfsd.c
- src/user/init.c
- src/user/ext2d.c
- src/user/fat32d.c
- 公共 ABI 和 syscall

如果发现必须修改上述文件才能保证正确性，先停止，解释原因并等待重新审查。

## 八、验证要求

先使用项目现有构建和测试体系。

至少完成：

1. xv6fsd 对应构建。
2. 新增 VFS 恢复专项测试。
3. 现有文件系统 unlink/open、fd 相关测试。
4. 现有 svcrecovertest。
5. RISC-V 微内核专项测试。
6. LoongArch 微内核专项测试。

具体命令以仓库当前 Makefile、AGENTS.md 和测试文档为准，不要凭记忆编造目标。

测试失败时分析根因，不允许放宽断言或跳过失败用例。

## 九、完成报告

请提供：

1. 原始问题及源码证据。
2. PID 作为客户端实例身份的依据。
3. 旧客户端引用回收的具体实现。
4. 最终修改文件清单。
5. 关键 diff 和设计解释。
6. 新增测试及运行结果。
7. 双架构测试结果。
8. 尚未解决的边界。
9. 下一步是否值得继续处理 ext2d/FAT32d。

本次只实施 Fix 01。

不得顺手实现 ext2d、fat32d 的客户端纪元机制。

不得执行 git add、commit、push。

完成后停止，等待人工审查。
````

## 最终审查修正记录（2026-12-12）

Fix 01 初次实现与最终审查后的修正过程：

1. 初始实现：除在挂载状态中记录客户端 PID 外，还增加了 `xv6_client_detach()`，在检测到不同 PID 的 MOUNT 时遍历 inode cache，对 `nlink == 0` 的条目主动调用 `xv6_reclaim_inode()`，并清除所有条目的 `vfs_refs`。
2. 最终代码审查发现：每次成功挂载都会在 WAL 重放之后调用既有 `xv6_ireclaim()`，它从磁盘扫描全部 inode，回收所有 `type != 0 && nlink == 0` 的孤儿；随后正常挂载流程本就会清空 inode cache。因此 detach 完全冗余，而且它在新挂载校验和 WAL 重放之前依赖缓存中的 `nlink`，在既有事务失败路径下可能与磁盘状态不一致。
3. 最终实现：删除 `xv6_client_detach()` 及其调用。不同 PID 的 MOUNT 只重置 `mounted` 与 `client_pid`，随后进入原有挂载初始化；旧客户端引用由 bcache 重建、inode cache 清空、WAL 重放和 `xv6_ireclaim()` 磁盘扫描负责回收。
4. 以上删除与注释修正已实施；`xv6_reclaim_inode()`、`xv6_ireclaim()` 以及正常 unlink/close/FORGET 路径均未修改。

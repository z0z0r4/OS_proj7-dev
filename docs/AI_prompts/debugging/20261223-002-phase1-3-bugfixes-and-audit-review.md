# Phase 1–3 审计缺陷修复、误判客观复核与多 PR 拆分

- **日期**：2026-12-23
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini Neon（XHigh）

## 任务说明

基于审计与改造方案 `docs/audit/c9ecda5_audit_and_refactor_plan.md`，在不执行 Phase 4–6 大规模重构的前提下，对 Phase 1–3 全部缺陷与额外指出的 6 处代码点开展独立源码核查与误判辨别，修正报告中的误判及方案陷阱（如 `uvm.c:317` LoongArch 奇偶页配对 TLB 语义、`growproc()` 上游 MIT xv6 `lazy_copy` 契约、`do_ipc_send()` PR #80 自调用错误码、`hal_dev_quiesce_dma()` 禁止内核解引用动态 BAR、`xv6_ireclaim()` 运行期保护 `vfs_refs > 0`、`init`/`vfsd` 可选 FS `-1` 参数解析等），同步更新 `docs/architecture/README.md` 全部过时描述，并通过双架构回归后按模块拆分为独立原子 PR 提交。

## Prompt

~~~text
照 docs/audit/c9ecda5_audit_and_refactor_plan.md 把 Phase 1–3 的 Bug 修完，再顺手同步一下 docs/architecture/README.md 那 4 处过时描述，别做 Phase 4–6 大重构。

注意一下，该审计报告和计划并非完全正确，需要客观审视有没有误判现象，原子提交后合理提出多个PR,注意保证代码质量和记录提示词，顺手修下 uvm.c:317（& PGSIZE 只测了奇偶页）、ext2d.c:2318/2324/1091 漏网回绕、xv6fs_log.c:221 块号校验、virtio_diskd.c:636 越界、vfs_mount.c:529/537 和 consoled.c 遇到 EIPC_BUSY 直接报错这几处。绝对不要盲信报告
~~~

# 单接收者模型下 ksources_refs 代次语义与 proc_hook / exec_bind 被动过期回收

- **日期**：2026-12-17
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4 Carbon

## 任务说明

在单接收者端点模型（`CAP_R` 唯一绑定 `ep->receiver` 与 `ep->receiver_epoch`）下重构 `proc_hook`、`exec_bind` 与端点内核源计数：将原 `ext_sources` 正交纯化为仅归属当前 `receiver_epoch` 的 `ksources_refs`（使零 `CAP_W` 孤立 `CAP_R` 端点在挂载内核源后可正常阻塞监听，同时不占用 `ep->refcnt`、不混入跨代 `ep->send_refs`，并在 `CAP_R` 关闭或 `kexec()` 换代时自动清零），移除 `proc_hook` 与 `exec_loader` 的 `owner_pid` / `badge` 及 `ipc_ep_retain_send` / `ipc_ep_release_send` / `proc_clear_ipc_image` 主动解绑耦合，将注册权限从 `CAP_W` 收敛至唯一 `CAP_R`（同步移除 `init` 向 `vfsd` 额外注入的自回环 `CAP_W`，闭环 `AUD-05`），实现 `proc_hook` 与 `exec_bind` 对过期 `(ep, ep_gen)` 的 100% 被动发现与自清理。

## Prompt

````text
以及现在只有单 receiver，之前 proc_hook 的记录 pid 你觉得有改进空间吗

---

你先对刚刚的 tier 检测开 PR，然后从 main 分支再去改这些

---

分开两个提交 commit 让我看

---

刚刚增加的 proc_hook_unbind_ep proc_clear_ipc_image 都是在进程退出或者释放 CAP_R 的时候，显式去手动更新这些子系统的绑定吗，为什么要这样？不能够被动发现吗？

---

如果某服务建了一个专门只收内核 proc_hook 或 exec_bind 请求的独立端点（没有任何用户态 CAP_W），不加发送源计数会导致 ipc_recv() 立即返回 EIPC_DEAD
  无法阻塞。

你的意思是，这个提前 send_refs 就是为了维持 recv 吗？如果有办法让它已知 recv 就不需要提前添加 send_refs 然后就不需要再去通知这俩子系统，让它们在发现过期之后自行处理而不是主动通知过期？

---

我不希望你添加 kbind_refs，相反你看看还有没有更好的解决方案

---

你就不能直接改 ipc_recv 吗，允许在没有 sender 的情况下继续监听

---

你可以添加超时，也不是说要删掉 send_refs 吧，我只是说不需要提前++

---

我觉得零 CAP_W 孤立 CAP_R 端点这种情况是存在的，我认为需要考虑

---

走路径B吧，在此之前我希望你先重新构思 ext_sources 的名字和明确它的语义

---

用 ksources_refs
````

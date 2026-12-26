// System call numbers (1..44, strictly < 64 for uint64 syscall_mask)

// Base unprivileged self + IPC syscalls (1..21)
#define SYS_exit               1
#define SYS_getpid             2
#define SYS_sbrk               3
#define SYS_pause              4
#define SYS_uptime             5
#define SYS_ipc_ep_create      6
#define SYS_ipc_cap_mint       7
#define SYS_ipc_close          8
#define SYS_ipc_send           9
#define SYS_ipc_recv          10
#define SYS_ipc_call          11
#define SYS_ipc_reply         12
#define SYS_ipc_reply_recv    13
#define SYS_ipc_notify        14
#define SYS_ipc_call_grant    15
#define SYS_ipc_grant_copy    16
#define SYS_ipc_cap_set_name  17
#define SYS_ipc_cap_get_name  18
#define SYS_ipc_cap_find      19
#define SYS_ipc_acall         20
#define SYS_ipc_areap         21

// Task & VM assembly syscalls (22..31)
#define SYS_proc_create       22
#define SYS_fork_frozen       23
#define SYS_proc_resume       24
#define SYS_proc_abort        25
#define SYS_proc_kill         26
#define SYS_proc_set_tier     27
#define SYS_ipc_cap_grant     28
#define SYS_proc_vm_reset     29
#define SYS_proc_vm_alloc     30
#define SYS_proc_vm_write     31

// Exclusive PM dead-queue syscalls (32..33)
#define SYS_pm_bind           32
#define SYS_proc_reap         33

// Hardware IRQ syscalls (34..38)
#define SYS_irq_bind          34
#define SYS_irq_unbind        35
#define SYS_irq_enable        36
#define SYS_irq_disable       37
#define SYS_irq_ack           38

// Device MMIO & info syscalls (39..41)
#define SYS_dvmmap            39
#define SYS_dvmunmap          40
#define SYS_devinfo           41

// Pinned DMA syscalls (42..43)
#define SYS_pmem_alloc        42
#define SYS_pmem_free         43

// Root supervisor privilege delegation syscall (44)
#define SYS_proc_set_priv     44

// Per-process 64-bit syscall capability bitmasks
#define SYSCALL_BIT(n) (1ULL << (n))

#define SYSCALL_MASK_BASE ( \
  SYSCALL_BIT(SYS_exit) | \
  SYSCALL_BIT(SYS_getpid) | \
  SYSCALL_BIT(SYS_sbrk) | \
  SYSCALL_BIT(SYS_pause) | \
  SYSCALL_BIT(SYS_uptime) | \
  SYSCALL_BIT(SYS_ipc_ep_create) | \
  SYSCALL_BIT(SYS_ipc_cap_mint) | \
  SYSCALL_BIT(SYS_ipc_close) | \
  SYSCALL_BIT(SYS_ipc_send) | \
  SYSCALL_BIT(SYS_ipc_recv) | \
  SYSCALL_BIT(SYS_ipc_call) | \
  SYSCALL_BIT(SYS_ipc_reply) | \
  SYSCALL_BIT(SYS_ipc_reply_recv) | \
  SYSCALL_BIT(SYS_ipc_notify) | \
  SYSCALL_BIT(SYS_ipc_call_grant) | \
  SYSCALL_BIT(SYS_ipc_grant_copy) | \
  SYSCALL_BIT(SYS_ipc_cap_set_name) | \
  SYSCALL_BIT(SYS_ipc_cap_get_name) | \
  SYSCALL_BIT(SYS_ipc_cap_find) | \
  SYSCALL_BIT(SYS_ipc_acall) | \
  SYSCALL_BIT(SYS_ipc_areap))

#define SYSCALL_MASK_TASK ( \
  SYSCALL_BIT(SYS_proc_create) | \
  SYSCALL_BIT(SYS_fork_frozen) | \
  SYSCALL_BIT(SYS_proc_resume) | \
  SYSCALL_BIT(SYS_proc_abort) | \
  SYSCALL_BIT(SYS_proc_kill) | \
  SYSCALL_BIT(SYS_proc_set_tier) | \
  SYSCALL_BIT(SYS_ipc_cap_grant) | \
  SYSCALL_BIT(SYS_proc_vm_reset) | \
  SYSCALL_BIT(SYS_proc_vm_alloc) | \
  SYSCALL_BIT(SYS_proc_vm_write))

#define SYSCALL_MASK_PM ( \
  SYSCALL_BIT(SYS_pm_bind) | \
  SYSCALL_BIT(SYS_proc_reap))

#define SYSCALL_MASK_IRQ ( \
  SYSCALL_BIT(SYS_irq_bind) | \
  SYSCALL_BIT(SYS_irq_unbind) | \
  SYSCALL_BIT(SYS_irq_enable) | \
  SYSCALL_BIT(SYS_irq_disable) | \
  SYSCALL_BIT(SYS_irq_ack))

#define SYSCALL_MASK_DEV ( \
  SYSCALL_BIT(SYS_dvmmap) | \
  SYSCALL_BIT(SYS_dvmunmap) | \
  SYSCALL_BIT(SYS_devinfo))

#define SYSCALL_MASK_DMA ( \
  SYSCALL_BIT(SYS_pmem_alloc) | \
  SYSCALL_BIT(SYS_pmem_free))

#define SYSCALL_MASK_ROOT SYSCALL_BIT(SYS_proc_set_priv)

#define SYSCALL_MASK_DELEGATABLE ( \
  SYSCALL_MASK_BASE | \
  SYSCALL_MASK_TASK | \
  SYSCALL_MASK_PM | \
  SYSCALL_MASK_IRQ | \
  SYSCALL_MASK_DEV | \
  SYSCALL_MASK_DMA)

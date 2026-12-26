#ifndef _ABI_PM_ABI_H_
#define _ABI_PM_ABI_H_

// Process-local capability name inherited by user processes for procd
#define CAP_NAME_PROCD        "procd"

// Unforgeable badge stamped exclusively on init's CAP_W to procd for
// supervisor service registration (PM_OP_REGISTER_SVC / PM_OP_PUBLISH_SVC)
#define PM_BADGE_INIT         (1ULL << 62)

// Kernel notification bit bound via pm_bind() signalling exited tasks
#define PM_NOTIFY_EXIT        (1ULL << 0)

// Positive return sentinel placed in child trapframe->a0 when cloning a
// BLOCKED_REPLY caller in PM_OP_FORK (parent ipc_call* returns EIPC_OK == 0)
#define PM_FORK_CHILD_RET     1

// Wire string/buffer bounds matching kernel param.h limits
#define PM_CAP_NAME_MAX       32U
#define PM_PROC_NAME_MAX      16U
#define PM_EXEC_INLINE_MAX    512U
#define PM_EXEC_ARGS_MAX      8208U

// Process Manager IPC opcodes (client -> procd via CAP_NAME_PROCD)
#define PM_OP_PING            1
#define PM_OP_FORK            2
#define PM_OP_EXEC            3
#define PM_OP_WAIT            4
#define PM_OP_KILL            5
#define PM_OP_FINDPID         6
#define PM_OP_REGISTER_SVC    7
#define PM_OP_PUBLISH_SVC     8
#define PM_OP_PROCLIST        9

// Observable process states in struct pm_proc_info::state (PM_OP_PROCLIST)
#define PM_STATE_LIVE         1U
#define PM_STATE_WAIT         2U
#define PM_STATE_EXITING      3U
#define PM_STATE_ZOMBIE       4U

// Process role flags in struct pm_proc_info::flags (PM_OP_PROCLIST)
#define PM_INFO_SVC           (1U << 0)

// Architecture-neutral user VM mapping flags (SYS_proc_vm_alloc)
#define PROC_VM_PROT_READ     (1U << 0)
#define PROC_VM_PROT_WRITE    (1U << 1)
#define PROC_VM_PROT_EXEC     (1U << 2)
#define PROC_VM_MAP_GUARD     (1U << 8)
#define PROC_VM_VALID_FLAGS   (PROC_VM_PROT_READ | PROC_VM_PROT_WRITE | \
                               PROC_VM_PROT_EXEC | PROC_VM_MAP_GUARD)

// Pre-start capability delegation descriptor for proc_fork_cfg / PM_OP_FORK
struct pm_cap_spec {
  int    src_cap;
  uint32 rights;
  uint64 badge;
  char   name[PM_CAP_NAME_MAX];
};

// Serialized argv/envp payload header passed in grant[1] of PM_OP_EXEC,
// followed immediately by argc + envc NUL-terminated strings
struct pm_exec_hdr {
  uint32 argc;
  uint32 envc;
  uint32 total_bytes;
  uint32 reserved;
};

// Exited task record drained by procd via SYS_proc_reap
struct proc_exit_event {
  int pid;
  int exit_code;
};

// Initial execution registers committed via SYS_proc_resume
struct proc_exec_commit {
  uint64 entry;
  uint64 sp;
  uint64 argc;
  uint64 argv_sp;
  uint64 envp_sp;
};

// Process / service directory entry returned by PM_OP_PROCLIST
struct pm_proc_info {
  int    pid;
  int    ppid;
  int    tier;
  uint16 state;
  uint16 flags;
  char   name[PM_PROC_NAME_MAX];
};

// Per-process kernel privilege descriptor assigned pre-start via SYS_proc_set_priv
struct proc_priv {
  uint64 syscall_mask;
  uint64 irq_mask;
  uint32 dev_mask;
  uint32 reserved;
};

_Static_assert(sizeof(struct pm_cap_spec) == 48, "pm_cap_spec must be 48 bytes");
_Static_assert(sizeof(struct pm_exec_hdr) == 16, "pm_exec_hdr must be 16 bytes");
_Static_assert(sizeof(struct proc_exit_event) == 8, "proc_exit_event must be 8 bytes");
_Static_assert(sizeof(struct proc_exec_commit) == 40, "proc_exec_commit must be 40 bytes");
_Static_assert(sizeof(struct pm_proc_info) == 32, "pm_proc_info must be 32 bytes");
_Static_assert(sizeof(struct proc_priv) == 24, "proc_priv must be 24 bytes");

#endif // _ABI_PM_ABI_H_

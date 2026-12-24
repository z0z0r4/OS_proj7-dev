#include "param.h"

// Saved registers for kernel context switches.
struct context {
  uint64 ra;
  uint64 sp;

  // callee-saved
  uint64 s0;
  uint64 s1;
  uint64 s2;
  uint64 s3;
  uint64 s4;
  uint64 s5;
  uint64 s6;
  uint64 s7;
  uint64 s8;
#ifndef ARCH_LOONGARCH
  uint64 s9;
  uint64 s10;
  uint64 s11;
#else
  uint64 fp;
#endif
};

// Per-CPU state.
struct cpu {
  struct proc *proc;          // The process running on this cpu, or null.
  struct proc *next_proc;     // Direct local-hart RPC handoff target.
  struct context context;     // swtch() here to enter scheduler().
  int noff;                   // Depth of push_off() nesting.
  int intena;                 // Were interrupts enabled before push_off()?
  int last_idx;               // Round-robin rotor cursor into proc[].
  volatile int idle;          // Nonzero while halted in cpu_idle().
};

extern struct cpu cpus[NCPU];

// per-process data for the trap handling code in trampoline.S.
// sits in a page by itself just under the trampoline page in the
// user page table. not specially mapped in the kernel page table.
// uservec in trampoline.S saves user registers in the trapframe,
// then initializes registers from the trapframe's
// kernel_sp, kernel_hartid, kernel_satp, and jumps to kernel_trap.
// usertrapret() and userret in trampoline.S set up
// the trapframe's kernel_*, restore user registers from the
// trapframe, switch to the user page table, and enter user space.
// the trapframe includes callee-saved user registers like s0-s11 because the
// return-to-user path via usertrapret() doesn't return through
// the entire kernel call stack.
#ifdef ARCH_LOONGARCH
struct trapframe {
  /*   0 */ uint64 ra;
  /*   8 */ uint64 tp;
  /*  16 */ uint64 sp;
  /*  24 */ uint64 a0;
  /*  32 */ uint64 a1;
  /*  40 */ uint64 a2;
  /*  48 */ uint64 a3;
  /*  56 */ uint64 a4;
  /*  64 */ uint64 a5;
  /*  72 */ uint64 a6;
  /*  80 */ uint64 a7;
  /*  88 */ uint64 t0;
  /*  96 */ uint64 t1;
  /* 104 */ uint64 t2;
  /* 112 */ uint64 t3;
  /* 120 */ uint64 t4;
  /* 128 */ uint64 t5;
  /* 136 */ uint64 t6;
  /* 144 */ uint64 t7;
  /* 152 */ uint64 t8;
  /* 160 */ uint64 r21;
  /* 168 */ uint64 fp;
  /* 176 */ uint64 s0;
  /* 184 */ uint64 s1;
  /* 192 */ uint64 s2;
  /* 200 */ uint64 s3;
  /* 208 */ uint64 s4;
  /* 216 */ uint64 s5;
  /* 224 */ uint64 s6;
  /* 232 */ uint64 s7;
  /* 240 */ uint64 s8;
  /* 248 */ uint64 kernel_sp;
  /* 256 */ uint64 kernel_trap;
  /* 264 */ uint64 era;
  /* 272 */ uint64 kernel_hartid;
  /* 280 */ uint64 kernel_pgdl;
};
#else
struct trapframe {
  /*   0 */ uint64 kernel_satp;   // kernel page table
  /*   8 */ uint64 kernel_sp;     // top of process's kernel stack
  /*  16 */ uint64 kernel_trap;   // usertrap()
  /*  24 */ uint64 epc;           // saved user program counter
  /*  32 */ uint64 kernel_hartid; // saved kernel tp
  /*  40 */ uint64 ra;
  /*  48 */ uint64 sp;
  /*  56 */ uint64 gp;
  /*  64 */ uint64 tp;
  /*  72 */ uint64 t0;
  /*  80 */ uint64 t1;
  /*  88 */ uint64 t2;
  /*  96 */ uint64 s0;
  /* 104 */ uint64 s1;
  /* 112 */ uint64 a0;
  /* 120 */ uint64 a1;
  /* 128 */ uint64 a2;
  /* 136 */ uint64 a3;
  /* 144 */ uint64 a4;
  /* 152 */ uint64 a5;
  /* 160 */ uint64 a6;
  /* 168 */ uint64 a7;
  /* 176 */ uint64 s2;
  /* 184 */ uint64 s3;
  /* 192 */ uint64 s4;
  /* 200 */ uint64 s5;
  /* 208 */ uint64 s6;
  /* 216 */ uint64 s7;
  /* 224 */ uint64 s8;
  /* 232 */ uint64 s9;
  /* 240 */ uint64 s10;
  /* 248 */ uint64 s11;
  /* 256 */ uint64 t3;
  /* 264 */ uint64 t4;
  /* 272 */ uint64 t5;
  /* 280 */ uint64 t6;
};
#endif

#include "ipc.h"

enum procstate {
  UNUSED,
  USED,
  SLEEPING,
  RUNNABLE,
  RUNNING,
  ZOMBIE,
  BLOCKED_SEND,
  BLOCKED_RECV,
  BLOCKED_REPLY
};

#define PFLAG_SERVICE (1 << 0)  // resident microkernel service slot

struct devmap {
  uint64 va;      // page-aligned base user VA in [DEV_MMIO_BASE, DEV_MMIO_TOP)
  uint64 pa;      // page-aligned base device PA
  uint64 npages;  // number of mapped pages
  uint64 off;     // sub-page offset (original pa - pa)
  uint64 size;    // original requested byte size
  int    valid;   // 1 if slot is active
};

// Tracks one user-space pinned physical memory mapping in [DEV_DMA_BASE, DEV_DMA_TOP).
// Mapped pages are virtually contiguous and individually page-aligned,
// but are NOT guaranteed to be physically contiguous across pages.
struct pmem_map {
  uint64 va;      // page-aligned base user VA in [DEV_DMA_BASE, DEV_DMA_TOP)
  uint64 npages;  // number of mapped pages (physically non-contiguous across pages)
  int    valid;   // 1 if slot is active
};

// Per-process state
struct proc {
  struct spinlock lock;

  // p->lock must be held when using these:
  enum procstate state;        // Process state
  void *chan;                  // If non-zero, sleeping on chan
  int killed;                  // If non-zero, have been killed
  int xstate;                  // Exit status to be returned to parent's wait
  int pid;                     // Process ID
  int flags;                   // Process role flags (e.g., PFLAG_SERVICE)

  // wait_lock must be held when using this:
  struct proc *parent;         // Parent process

  // Per-process address-space lock serializing live user pagetable, sz,
  // devmaps[], and pmem_maps[] mutations/faults against cross-process copies.
  // Lock ordering: ep->lock -> p->lock -> p->mm_lock -> pmem_q_lock / kmem.lock
  // (when locking two processes' mm_lock, always lock lower proc address first).
  struct spinlock mm_lock;

  // these are private to the process, so p->lock need not be held.
  int slot;                    // Fixed index in proc[NPROC] (ASID = slot + 1)
  uint64 kstack;               // Virtual address of kernel stack
  uint64 sz;                   // Size of process memory (bytes)
  uint64 mm_gen;               // Monotonic address-space generation for ASID TLB sync
  pagetable_t pagetable;       // User page table
  struct trapframe *trapframe; // data page for trampoline.S
  struct context context;      // swtch() here to run process
  char name[NPROCNAME];        // Process name (debugging)

  // Microkernel IPC state
  int topo_tier;                      // Write-once process dependency topology tier (0 = untiered)
  struct ipc_cap ipc_caps[NOIPC];     // Endpoint capability table
  struct ipc_request_msg ipc_buf;             // Kernel staging request/notify message slot
  struct ipc_reply_msg ipc_reply_buf; // Kernel staging reply message slot
  int ipc_ret;                        // Wakeup status code (0 or EIPC_*)
  int ipc_need_reply;                 // 1 if blocked via ipc_call
  struct proc *ipc_qnext;             // Intrusive ep->sendq link
  struct ipc_endpoint *ipc_wait_ep;   // Endpoint currently blocked on
  uint64 ipc_wait_gen;                // Target receiver_epoch for queued ipc_kcall (0 for user send)
  uint64 ipc_reply_gen;               // Monotonic server generation for rcvid minting
  struct proc *ipc_replier;           // Server we are waiting on in BLOCKED_REPLY
  uint64 ipc_caller_gen;              // Minted rcvid generation for our active ipc_call
  int ipc_nonintr;                    // 1 during non-interruptible kernel lifecycle RPCs
  struct ipc_grant ipc_grants[NIPC_GRANTS]; // Call-scoped memory grants
  int ipc_ngrants;                    // Number of active grant slots (0..NIPC_GRANTS)
  int ipc_kgrant;                     // 1 if ipc_grants[0].va is a kernel buffer (ipc_kcall_grant)
  int ipc_grant_in_use;               // Active cross-space copies pinning pagetable
  int ipc_cap_grant_rem;              // Remaining capability grants caller opted into for active call
  int ipc_inverted_wait;              // 1 if promoted to tier > 0 while BLOCKED_REPLY on parent
  int ipc_inverted_waiters;           // Atomic count of tiered children in BLOCKED_REPLY on us

  // User-space device MMIO mappings (above p->sz, below TRAPFRAME)
  struct devmap devmaps[NDEVMAP];

  // User-space pinned physical memory mappings (above p->sz, below DEV_MMIO_BASE;
  // virtually contiguous per region, NOT physically contiguous across pages)
  struct pmem_map pmem_maps[NPMEM];
};

extern struct proc proc[NPROC];

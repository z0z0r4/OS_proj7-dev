#ifndef _KERNEL_PARAM_H_
#define _KERNEL_PARAM_H_

// Process, CPU, and user execution limits
#define NPROC_SVC       8                  // reserved process slots for microkernel services
#define NPROC_USER     64                  // maximum number of ordinary user processes
#define NPROC          (NPROC_SVC + NPROC_USER) // total process table slots
#define NPROCNAME      16                  // max process name length (including NUL)
#define NCPU            8                  // maximum number of CPUs
#define MAXARG         32                  // max exec arguments
#define MAXENV         32                  // max execve environment variables
#define MAXPATH       512                  // maximum program/argument path length
#define USERSTACK       2                  // user stack pages (8 KiB)
#define PROC_TIER_FREE      0              // untiered process (init & ordinary user apps)
#define PROC_TIER_USER_MAX 99              // max topology tier assignable by non-init processes
#define PROC_TIER_SVC_MIN 100              // min topology tier reserved for init-supervised services
#define PROC_TIER_MAX     255              // maximum process dependency topology tier

// fork_frozen() creation flags
#define FORK_SVC        (1 << 0)           // init-only: allocate from reserved service pool
#define FORK_CLEAN_CAPS (1 << 1)           // start child with empty IPC capability table

// Microkernel IPC, IRQ, device-mapping, and boot-archive limits
#define NOIPC          16                  // max IPC capabilities per process
#define NCAPNAME       32                  // max IPC capability name length (including NUL)
#define NIPC_EP        64                  // max active IPC endpoints system-wide
#define NIPC_ASYNC     128                 // max system-wide static AsyncCall slots
#define NIPC_ASYNC_PER_PROC 16             // max concurrent AsyncCall slots per process
#define NIRQ           64                  // system-wide IRQ routing table slots
#define NDEVMAP         8                  // max concurrent user-space MMIO mappings per process
#define NPMEM           8                  // max concurrent pinned physical memory mappings per process
#define PMEM_MAX_PAGES 64                  // max total pinned physical pages per process (256 KiB)
#define NINITRAMFS_MAX 16                  // max /boot/* entries in embedded initramfs archive

#endif // _KERNEL_PARAM_H_

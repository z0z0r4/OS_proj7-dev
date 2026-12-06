#ifndef _KERNEL_PROC_HOOK_ABI_H_
#define _KERNEL_PROC_HOOK_ABI_H_

// Generic kernel process-lifecycle hook opcodes (kernel -> subscribed services,
// stamped with sender_pid == 0 and the subscriber's own capability badge).
#define PROC_HOOK_FORK 100
#define PROC_HOOK_EXIT 101

#endif // _KERNEL_PROC_HOOK_ABI_H_

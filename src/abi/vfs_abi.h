#ifndef _ABI_VFS_ABI_H_
#define _ABI_VFS_ABI_H_

// Well-known capability slot inherited by user processes for central vfsd
#define CAP_VFSD              15

// Max filesystem type name buffer size (including NUL) for VFS_OP_MOUNT
#define VFS_MAX_FSTYPE        16U

// POSIX FD & namespace opcodes (client -> vfsd via CAP_VFSD)
#define VFS_OP_OPEN           1
#define VFS_OP_READ           2
#define VFS_OP_WRITE          3
#define VFS_OP_CLOSE          4
#define VFS_OP_DUP            5
#define VFS_OP_FSTAT          6
#define VFS_OP_PIPE           7
#define VFS_OP_PING           8
#define VFS_OP_CHDIR          9
#define VFS_OP_MKDIR          10
#define VFS_OP_MKNOD          11
#define VFS_OP_UNLINK         12
#define VFS_OP_LINK           13
#define VFS_OP_MOUNT          14
#define VFS_OP_UMOUNT         15
#define VFS_OP_GETDENTS       16
#define VFS_OP_STAT           17

// Transient open backoff status when a mount is draining active readers for umount
// (distinct from EIPC_* [-1..-6] so transport errors never masquerade as retryable)
#define VFS_EAGAIN            (-200)

// Async notification bit sent by consoled -> vfsd when console input arrives
#define VFS_NOTIFY_CONSOLE_RX (1ULL << 0)

#endif // _ABI_VFS_ABI_H_

#ifndef _KERNEL_VFS_ABI_H_
#define _KERNEL_VFS_ABI_H_

// Well-known capability slot inherited by user processes for central vfsd
#define CAP_VFSD              15

// POSIX FD opcodes (client -> vfsd via CAP_VFSD)
#define VFS_OP_OPEN           1
#define VFS_OP_READ           2
#define VFS_OP_WRITE          3
#define VFS_OP_CLOSE          4
#define VFS_OP_DUP            5
#define VFS_OP_FSTAT          6
#define VFS_OP_PIPE           7
#define VFS_OP_PING           8

// Async notification bit sent by consoled -> vfsd when console input arrives
#define VFS_NOTIFY_CONSOLE_RX (1ULL << 0)

#endif // _KERNEL_VFS_ABI_H_

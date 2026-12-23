#ifndef _ABI_VFS_ABI_H_
#define _ABI_VFS_ABI_H_

// Process-local capability name inherited by user processes for central vfsd
#define CAP_NAME_VFSD         "vfsd"

// Max filesystem type name buffer size (including NUL) for VFS_OP_MOUNT / VFS_OP_FSCK
#define VFS_MAX_FSTYPE        16U

// POSIX FD & namespace opcodes (client -> vfsd via CAP_NAME_VFSD)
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
#define VFS_OP_FSCK           18

// Async notification bits delivered to vfsd via CAP_N
#define VFS_NOTIFY_CONSOLE_RX   (1ULL << 0)
#define VFS_NOTIFY_ROOT_RESTART (1ULL << 1)
#define VFS_NOTIFY_ROOT_DOWN    (1ULL << 2)
#define VFS_NOTIFY_EXT2_DOWN    (1ULL << 3)
#define VFS_NOTIFY_FAT32_DOWN   (1ULL << 4)
#define VFS_NOTIFY_EXT2_RESTART (1ULL << 5)
#define VFS_NOTIFY_FAT32_RESTART (1ULL << 6)
#define VFS_NOTIFY_CONSOLE_TX   (1ULL << 7)

#endif // _ABI_VFS_ABI_H_

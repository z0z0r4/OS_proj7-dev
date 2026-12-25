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

// Unforgeable badge stamped exclusively on procd's CAP_W to vfsd.
// Required for VFS_OP_PM_* lifecycle and ELF streaming operations, and
// rejected on ordinary client FD/namespace operations.
#define VFS_BADGE_PM          (1ULL << 62)

// Process-manager lifecycle & ELF byte-stream opcodes (procd -> vfsd,
// authenticated strictly via req.badge == VFS_BADGE_PM):
//   VFS_OP_PM_FORK       : req.data[0] = ppid, data[1] = cpid; resp.status = 0 / -1
//   VFS_OP_PM_EXIT       : req.data[0] = pid; resp.status = 0
//   VFS_OP_PM_EXEC_OPEN  : req.data[0] = pid, grant[0] (R) = path;
//                          resp.status = slot (>= 0) or -1,
//                          resp.data[0] = gen, resp.data[1] = file_size
//   VFS_OP_PM_EXEC_READ  : req.data[0] = slot, data[1] = gen,
//                          data[2] = byte offset, data[3] = byte length,
//                          grant[0] (W) = dst buffer; resp.status = bytes read / -1
//   VFS_OP_PM_EXEC_CLOSE : req.data[0] = slot, data[1] = gen; resp.status = 0 / -1
#define VFS_OP_PM_FORK        100
#define VFS_OP_PM_EXIT        101
#define VFS_OP_PM_EXEC_OPEN   200
#define VFS_OP_PM_EXEC_READ   201
#define VFS_OP_PM_EXEC_CLOSE  202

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

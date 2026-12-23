#ifndef _ABI_FS_ABI_H_
#define _ABI_FS_ABI_H_

#include "kernel/include/types.h"

// Process-local capability names for filesystem backend endpoints
#define CAP_NAME_XV6FSD   "xv6fsd"
#define CAP_NAME_EXT2D    "ext2d"
#define CAP_NAME_FAT32D   "fat32d"

// Maximum single path-component name length accepted over FS IPC (bytes).
// Covers xv6fs (DIRSIZ=14), ext2 (255), and FAT32 backends uniformly.
#define FS_MAXNAME        255U

// Backend-neutral variable-length directory entry wire format returned by
// FS_OP_READDIR and VFS_OP_GETDENTS. Records are packed consecutively and
// each record is padded to an 8-byte boundary (reclen = FS_DIRENT_RECLEN(namelen)).
struct fs_dirent {
  uint64 ino;       // Full 64-bit backend inode/node identifier
  uint16 reclen;    // Total record length in bytes (8-byte aligned, >= 16)
  uint8  type;      // T_DIR / T_FILE / T_DEVICE, or 0 if unknown
  uint8  namelen;   // Byte length of name[] excluding trailing NUL (1..FS_MAXNAME)
  uint32 reserved;  // Zero padding for 8-byte alignment
  char   name[];    // NUL-terminated entry name bytes
};

#define FS_DIRENT_HDR_SIZE  16U
#define FS_DIRENT_RECLEN(n) (((FS_DIRENT_HDR_SIZE + (uint)(n) + 1U) + 7U) & ~7U)

_Static_assert(sizeof(struct fs_dirent) == FS_DIRENT_HDR_SIZE,
               "fs_dirent header must be 16 bytes");

// Filesystem backend IPC opcodes (vfsd -> xv6fsd / ext2d / fat32d).
//
// Reference-counting & session-epoch contract:
//   - init mints each vfsd incarnation's CAP_W capabilities to xv6fsd, ext2d,
//     and fat32d with a strictly monotonic non-zero 64-bit badge (client_badge;
//     init's own ping capability uses badge == 0).
//   - A mounted backend rejects non-PING requests whose req.badge does not
//     match its active client_badge, rejects duplicate FS_OP_MOUNT from the
//     same badge, and treats FS_OP_MOUNT with req.badge > client_badge as a
//     replacement vfsd session (reclaiming any unlinked nlink == 0 orphans left
//     pinned by the dead session before rebuilding mount state).
//   - FS_OP_MOUNT (for root_inum), FS_OP_LOOKUP, FS_OP_CREATE, and
//     FS_OP_MKNOD increment the backend's in-memory pin count (vfs_refs++)
//     by 1 whenever they return status == 0.
//   - vfsd sends FS_OP_FORGET(inum, nlookup) when the corresponding vnode is
//     evicted (or if vfsd fails to attach the returned inum).
//   - While vfs_refs > 0, an unlinked node (nlink == 0) remains readable and
//     writable until vfs_refs drops to 0, at which point the backend reclaims
//     its on-disk storage.
//
// Message layouts:
//   FS_OP_PING    : verify service readiness; resp.status = 0
//   FS_OP_MOUNT   : req.data[0] = logical dev id
//                   resp.status = 0 on success (<0 on error)
//                   resp.data[0..3] = root_inum, type, major, minor
//   FS_OP_UNMOUNT : flush/invalidate volume when unreferenced; resp.status = 0/<0
//   FS_OP_LOOKUP  : req.data[0] = dir_inum
//                   grant[0] (R): component name bytes (len = grant_len[0])
//                   resp.status = 0/<0; resp.data[0..3] = inum, type, major, minor
//   FS_OP_CREATE  : req.data[0] = dir_inum, data[1] = type, data[2] = open_existing
//                   grant[0] (R): component name bytes
//                   resp.status = 0/<0; resp.data[0..3] = inum, type, major, minor
//   FS_OP_MKNOD   : req.data[0] = dir_inum, data[1] = major, data[2] = minor
//                   grant[0] (R): component name bytes
//                   resp.status = 0/<0; resp.data[0..3] = inum, type, major, minor
//   FS_OP_UNLINK  : req.data[0] = dir_inum
//                   grant[0] (R): component name bytes
//                   resp.status = 0/<0
//   FS_OP_LINK    : req.data[0] = target_inum, data[1] = dir_inum
//                   grant[0] (R): component name bytes
//                   resp.status = 0/<0
//   FS_OP_READ    : req.data[0] = inum, data[1] = off, data[2] = n
//                   grant[0] (W): dst buffer (>= n bytes when n > 0)
//                   resp.status = bytes read (>= 0) or <0 on error
//   FS_OP_READDIR : req.data[0] = inum, data[1] = off, data[2] = n
//                   grant[0] (W): dst fs_dirent buffer (>= n bytes when n > 0)
//                   resp.status = bytes read (>= 0) or <0 on error
//                   resp.data[0] = updated directory offset
//   FS_OP_WRITE   : req.data[0] = inum, data[1] = off, data[2] = n
//                   grant[0] (R): src buffer (>= n bytes when n > 0)
//                   resp.status = bytes written (>= 0) or <0 on error
//   FS_OP_STAT    : req.data[0] = inum
//                   resp.status = 0/<0; resp.data[0..2] = type, nlink, size
//   FS_OP_TRUNC   : req.data[0] = inum; resp.status = 0/<0
//   FS_OP_FORGET  : req.data[0] = inum, data[1] = nlookup; resp.status = 0
//   FS_OP_FSCK    : req.data[0] = logical dev id (volume must be unmounted)
//                   resp.status = repaired inconsistency count (>= 0) or <0 on error
#define FS_OP_PING        1
#define FS_OP_MOUNT       2
#define FS_OP_UNMOUNT     3
#define FS_OP_LOOKUP      4
#define FS_OP_CREATE      5
#define FS_OP_MKNOD       6
#define FS_OP_UNLINK      7
#define FS_OP_LINK        8
#define FS_OP_READ        9
#define FS_OP_READDIR     10
#define FS_OP_WRITE       11
#define FS_OP_STAT        12
#define FS_OP_TRUNC       13
#define FS_OP_FORGET      14
#define FS_OP_FSCK        15

// Structured filesystem backend error codes (distinct from EIPC_* [-8..-1]).
// Positive / zero status carries success or byte counts; negative values
// identify concrete storage, lookup, capacity, or lifecycle failures.
#define FS_OK              0
#define FS_ERR_IO         (-10)  // Underlying block/storage I/O failure
#define FS_ERR_NOENT      (-11)  // Directory entry or node does not exist
#define FS_ERR_EXIST      (-12)  // Target entry already exists
#define FS_ERR_NOTDIR     (-13)  // Expected a directory node
#define FS_ERR_ISDIR      (-14)  // Unexpected directory node
#define FS_ERR_INVAL      (-15)  // Invalid argument, name, offset, or range
#define FS_ERR_NOSPC      (-16)  // Out of disk blocks, inodes, or clusters
#define FS_ERR_NOMEM      (-17)  // Backend in-memory node/cache table full
#define FS_ERR_BUSY       (-18)  // Volume busy (pinned nodes or duplicate mount)
#define FS_ERR_NOTEMPTY   (-19)  // Directory is not empty
// Backend reply status when a volume operation arrives before FS_OP_MOUNT
// (e.g., after the filesystem daemon crashed and was restarted by init).
// Allows vfsd to distinguish an unmounted restarted root daemon from ordinary
// ENOENT/EINVAL without extra steady-state ping RPCs.
#define FS_ERR_UNMOUNTED  (-20)
#define FS_ERR_BADF       (-21)  // Unknown or unpinned backend node handle
#define FS_ERR_NOSYS      (-22)  // Operation unsupported by this backend
#define FS_ERR_ROFS       (-23)  // Volume faulted/read-only after I/O error

#endif // _ABI_FS_ABI_H_

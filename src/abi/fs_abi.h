#ifndef _ABI_FS_ABI_H_
#define _ABI_FS_ABI_H_

// Maximum single path-component name length accepted over FS IPC (bytes).
// Covers xv6fs (DIRSIZ=14), ext2 (255), and FAT32 backends uniformly.
#define FS_MAXNAME        255U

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
//                   grant[0] (W): dst dirent buffer (>= n bytes when n > 0)
//                   resp.status = bytes read (>= 0) or <0 on error
//                   resp.data[0] = updated directory offset
//   FS_OP_WRITE   : req.data[0] = inum, data[1] = off, data[2] = n
//                   grant[0] (R): src buffer (>= n bytes when n > 0)
//                   resp.status = bytes written (>= 0) or <0 on error
//   FS_OP_STAT    : req.data[0] = inum
//                   resp.status = 0/<0; resp.data[0..2] = type, nlink, size
//   FS_OP_TRUNC   : req.data[0] = inum; resp.status = 0/<0
//   FS_OP_FORGET  : req.data[0] = inum, data[1] = nlookup; resp.status = 0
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

// Backend reply status when a volume operation arrives before FS_OP_MOUNT
// (e.g., after the filesystem daemon crashed and was restarted by init).
// Allows vfsd to distinguish an unmounted restarted root daemon from ordinary
// ENOENT/EINVAL (-1) without extra steady-state ping RPCs.
#define FS_ERR_UNMOUNTED  (-20)

#endif // _ABI_FS_ABI_H_

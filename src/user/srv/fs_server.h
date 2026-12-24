// SPDX-License-Identifier: BSD-2-Clause
//
// Shared user-space filesystem daemon IPC server framework (fs_server).
//
// Centralizes the protocol boilerplate common to xv6fsd, ext2d, and fat32d:
//   - ipc_loop_next / ipc_loop_reply dispatch over FS_OP_* (src/abi/fs_abi.h)
//   - Monotonic VFS session badge gating and replacement-session teardown
//   - BLK_OP_INFO volume geometry & partition badge verification
//   - Component name grant decoding and ".", ".." validation
//   - Uniform FS_ERR_* / node / stat / read-offset reply marshaling
//

#ifndef _USER_FS_SERVER_H_
#define _USER_FS_SERVER_H_

#include "kernel/include/types.h"
#include "abi/fs_abi.h"
#include "user/lib/ipc_loop.h"
#include "user/lib/bcache.h"

// Internal non-blocking return code from read/lookup callbacks (never sent on wire).
#define FS_ERR_AGAIN     (-24)
#define FS_MAX_WAITERS   32
#define FS_MAX_DEFERRED  32

// Pack one backend-neutral directory record into dst (caller guarantees at least
// FS_DIRENT_RECLEN(namelen) bytes of space). Returns the 8-byte aligned reclen.
uint fs_dirent_pack(void *dst, uint64 ino, uint8 type,
                    const char *name, uint namelen);

struct fs_node_info {
  uint64 inum;
  short  type;
  short  major;
  short  minor;
};

struct fs_stat_info {
  short  type;
  short  nlink;
  uint64 size;
};

// Backend-specific filesystem callbacks. Optional callbacks (teardown, unmount,
// fsck, mknod, link) may be NULL; unsupported ops reply FS_ERR_NOSYS.
struct fs_ops {
  // Called before re-mounting or offline fsck when a newer vfsd session
  // (req.badge > client_badge) replaces a crashed previous session.
  void (*teardown)(void *ctx);

  // Mount the volume after fs_server has verified BLK_OP_INFO.
  // Returns FS_OK and fills *root_out on success, or negative FS_ERR_*.
  int  (*mount)(void *ctx, uint dev, uint64 vol_blocks,
                struct fs_node_info *root_out);

  // Unmount the volume when unreferenced. Optional (NULL => FS_ERR_NOSYS).
  int  (*unmount)(void *ctx);

  // Offline consistency check and repair on an unmounted volume after fs_server
  // has verified session state and BLK_OP_INFO. Returns repaired inconsistency
  // count (>= 0) on success, or negative FS_ERR_*. Optional (NULL => FS_ERR_NOSYS).
  int  (*fsck)(void *ctx, uint dev, uint64 vol_blocks);

  int  (*lookup)(void *ctx, uint64 dir_inum, const char *name, uint nlen,
                 struct fs_node_info *out);
  int  (*create)(void *ctx, uint64 dir_inum, const char *name, uint nlen,
                 short type, int open_existing, struct fs_node_info *out);
  int  (*mknod)(void *ctx, uint64 dir_inum, const char *name, uint nlen,
                short major, short minor, struct fs_node_info *out);
  int  (*unlink)(void *ctx, uint64 dir_inum, const char *name, uint nlen);
  int  (*link)(void *ctx, uint64 target_inum, uint64 dir_inum,
               const char *name, uint nlen);

  // Read / readdir write payload directly to caller grant slot 0 via rcvid
  // (readdir packs backend-neutral struct fs_dirent records).
  // read may return FS_ERR_AGAIN after issuing async bcache reads, updating
  // *off_io and *tot_io so fs_server can resume it on completion.
  // Return byte count (>= 0) and update *off_io on success, or FS_ERR_*.
  int  (*read)(void *ctx, uint64 rcvid, uint64 inum, uint *off_io, uint *tot_io, uint n);
  int  (*readdir)(void *ctx, uint64 rcvid, uint64 inum, uint *off_io, uint n);

  // Write reads payload from caller grant slot 0 via rcvid.
  // Return bytes written (>= 0) on success, or FS_ERR_*.
  int  (*write)(void *ctx, uint64 rcvid, uint64 inum, uint off, uint n);

  int  (*stat)(void *ctx, uint64 inum, struct fs_stat_info *out);
  int  (*trunc)(void *ctx, uint64 inum);
  void (*forget)(void *ctx, uint64 inum, uint64 nlookup);
};

struct fs_waiter {
  int    active;
  uint64 rcvid;
  uint64 tag;
  uint64 badge;
  uint64 inum;
  uint   off;
  uint   tot;
  uint   n;
  uint   name_len;
  char   name[FS_MAXNAME + 1];
};

struct fs_server {
  int                 recv_cap;
  int                 blk_cap;
  int                 pipe_cap;
  int                 mounted;
  uint64              client_badge;
  const struct fs_ops *ops;
  void               *ctx;
  struct bcache      *bc;
  struct ipc_loop     loop;
  struct fs_waiter    waiters[FS_MAX_WAITERS];
  int                 nwaiters;
  struct ipc_request_msg deferred[FS_MAX_DEFERRED];
  uint                def_head;
  uint                def_cnt;
  // Kept inside server struct (static BSS) rather than on the user stack.
  char                name_buf[FS_MAXNAME + 1];
};

// Initialize a filesystem daemon server instance. Returns 0 on success, -1 on error.
int fs_server_init(struct fs_server *srv, int recv_cap, int blk_cap,
                   const struct fs_ops *ops, void *ctx);

// Attach the daemon's bcache instance to fs_server's async event & write pipeline.
void fs_server_attach_bcache(struct fs_server *srv, struct bcache *bc);

// Query virtio_diskd via BLK_OP_INFO, verifying BLK_BSIZE and expected logical
// volume id (req.data[0]). Returns FS_OK and sets *vol_blocks_out on success.
int fs_server_query_blk(int blk_cap, uint64 expected_dev, uint64 *vol_blocks_out);

// Run the single-threaded FS_OP_* IPC service loop until the endpoint closes.
void fs_server_run(struct fs_server *srv);

#endif // _USER_FS_SERVER_H_

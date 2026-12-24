// SPDX-License-Identifier: BSD-2-Clause
//
// Internal data structures and cross-module interfaces for vfsd.
//

#ifndef _USER_VFS_INTERNAL_H_
#define _USER_VFS_INTERNAL_H_

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "include/file.h"
#include "kernel/include/ipc.h"
#include "abi/console_abi.h"
#include "abi/proc_hook_abi.h"
#include "abi/fs_abi.h"
#include "abi/vfs_abi.h"
#include "abi/exec_abi.h"
#include "user/lib/user.h"
#include "user/lib/ipc_loop.h"

#define STAGE_SZ               16384
#define VFS_DEFERRED           (-0x40000000)

#define DFLAGS_UNBACKED        0x01
#define DFLAGS_ROOT            0x02

_Static_assert(MAXPATH >= FS_MAXNAME + 2, "MAXPATH must accommodate '/' + FS_MAXNAME");
_Static_assert(VFS_OP_GETDENTS < PROC_HOOK_FORK,
               "VFS_OP_* must not overlap PROC_HOOK_*");
_Static_assert(PROC_HOOK_EXIT < EXEC_OP_OPEN,
               "PROC_HOOK_* must not overlap EXEC_OP_*");

enum fs_type {
  FS_NONE  = 0,
  FS_XV6   = 1,
  FS_EXT2  = 2,
  FS_FAT32 = 3,
  FS_MAX   = 4
};

enum mount_state {
  MOUNT_FREE = 0,
  MOUNTING,
  MOUNTED,
  MOUNT_UNMOUNTING
};

struct mount;
struct dentry;

struct vnode {
  uint          dev;
  uint64        inum;
  int           ref;
  int           valid;
  int           io_inflight;
  int           write_busy;
  uint64        nlookup;
  uint64        mnt_gen;
  struct mount *mnt;
  short         type;
  short         major;
  short         minor;
};

struct dentry {
  uint8          d_valid;
  uint8          d_namelen;
  uint8          d_flags;
  int            d_ref;

  struct mount  *d_mnt;
  uint64         d_mnt_gen;
  struct vnode  *d_vnode;
  struct mount  *d_mounted;

  struct dentry  *d_parent;
  struct dentry  *d_children;
  struct dentry  *d_sib_next;
  struct dentry **d_sib_pprev;

  struct dentry  *d_lru_prev;
  struct dentry  *d_lru_next;

  char           d_name[FS_MAXNAME + 1];
};

struct mount {
  enum mount_state state;
  enum fs_type     fstype;
  uint             dev;
  uint64           gen;
  int              dead;
  int              dcache_lru_cnt;
  struct mount    *parent_mnt;
  struct dentry   *mountpoint;
  struct dentry   *root;
};

enum vf_type {
  VF_NONE = 0,
  VF_INODE,
  VF_CONSOLE,
  VF_PIPE
};

struct vfs_file {
  enum vf_type  type;
  int           refcnt;
  int           io_busy;
  char          readable;
  char          writable;
  short         pipe_id;
  struct vnode *vp;
  uint64        mnt_gen;
  uint          off;
  uint          dev;
  uint64        ino;
};

struct vfs_proc {
  int            used;
  int            pid;
  short          ofile[NOFILE];
  struct dentry *cwd;
};

struct vfs_pipe {
  int  used;
  int  readopen;
  int  writeopen;
  uint nread;
  uint nwrite;
  char data[PIPESIZE];
};

enum wait_kind {
  WAIT_NONE = 0,
  WAIT_CONSOLE_READ,
  WAIT_CONSOLE_WRITE,
  WAIT_PIPE_READ,
  WAIT_PIPE_WRITE
};

struct io_waiter {
  enum wait_kind kind;
  int            pid;
  int            pipe_id;
  uint64         rcvid;
  uint32         len;
  uint32         off;
  uint64         seq;
};

struct exec_handle {
  int           used;
  uint64        gen;
  struct vnode *vp;
};

// Shared daemon state (single-threaded vfsd)
extern int                vfs_recv_cap;
extern int                vfs_console_cap;
extern int                vfs_fs_caps[FS_MAX];
extern struct ipc_loop    vfs_srv_loop;
extern uchar              vfs_stage[STAGE_SZ];

extern struct mount       mtable[NMOUNT];
extern struct vnode       vtable[NVNODE];
extern struct dentry      dtable[NDENTRY];
extern struct vfs_proc    procs[NPROC];
extern struct vfs_file    vfiles[NFILE];
extern struct vfs_pipe    pipes[NPIPE];
extern struct io_waiter   waiters[NPROC];
extern struct exec_handle exec_slots[NEXEC_SLOT];

static inline int
vfs_strncmp(const char *p, const char *q, uint n)
{
  while(n > 0 && *p && *p == *q){
    n--;
    p++;
    q++;
  }
  if(n == 0)
    return 0;
  return (uchar)*p - (uchar)*q;
}

static inline int
namecmp(const char *s, const char *t)
{
  return vfs_strncmp(s, t, FS_MAXNAME + 1);
}

static inline uint32
fs_namelen(const char *name)
{
  if(name == 0)
    return 0;
  uint32 n = 0;
  while(n < FS_MAXNAME + 1 && name[n] != '\0')
    n++;
  return n;
}

// vfs_fs.c: Vnode cache & backend FS RPC client
int           fs_cap_for(enum fs_type fstype);
int           vp_is_live(const struct vnode *vp);
struct vnode *vget(struct mount *mnt, uint64 inum);
struct vnode *fs_attach(struct mount *mnt, uint64 inum, short type,
                        short major, short minor);
struct vnode *vdup(struct vnode *vp);
void          vput(struct vnode *vp);
void          vput_ext(struct vnode *vp, int send_forget);
int           vfs_mount_busy(struct mount *mnt);
int           vfs_mount_busy_live(struct mount *mnt);
int           vfs_mount_has_extra_refs(struct mount *mnt);

int           fs_read(struct vnode *vp, void *dst, uint off, uint n);
int           fs_readdir(struct vnode *vp, void *dst, uint *off, uint n);
int           fs_write(struct vnode *vp, const void *src, uint off, uint n);
int           fs_stat(struct vnode *vp, struct stat *st);
int           fs_trunc(struct vnode *vp);
struct vnode *fs_lookup(struct vnode *dp, const char *name);
struct vnode *fs_lookup_ex(struct vnode *dp, const char *name,
                           int allow_shrink, int *status);
struct vnode *fs_create(struct vnode *dp, const char *name, short type,
                        short major, short minor, int open_existing);
int           fs_unlink(struct vnode *dp, const char *name);
int           fs_link(struct vnode *ip, struct vnode *dp, const char *name);
int           fs_mount_rpc(struct mount *mnt, struct ipc_reply_msg *rep);
int           fs_mount_volume(struct mount *mnt);
int           fs_unmount_volume(struct mount *mnt);
int           fs_fsck_volume(enum fs_type fstype, uint dev);

// vfs_dcache.c: Tree-based directory entry cache (dcache)
void           dcache_init(void);
struct dentry *d_alloc_root(struct mount *mnt, struct vnode *root_vp);
struct dentry *d_lookup_child(struct dentry *parent, const char *name, uint len);
struct dentry *d_find_vnode_child(struct dentry *parent, const struct vnode *vp);
struct dentry *d_add(struct dentry *parent, const char *name, uint len,
                     struct vnode *vp);
struct dentry *dget(struct dentry *d);
void           dput(struct dentry *d);
void           dput_ext(struct dentry *d, int send_forget);
void           d_drop(struct dentry *d);
void           d_drop_ext(struct dentry *d, int send_forget);
void           d_reparent(struct dentry *child, struct dentry *new_parent);
int            d_shrink_mount(struct mount *mnt, int send_forget);
int            d_evict_one_lru(struct mount *skip_mnt);
int            d_subtree_has_mount(const struct dentry *root);

// vfs_mount.c: Mount table & pathname resolution
uint64         vfs_eff_gen(const struct mount *mnt);
int            vfs_gen_live(const struct mount *mnt, uint64 gen);
struct mount  *vfs_recover_skip_mnt(void);
void           vfs_mark_mount_dead(struct mount *mnt);
void           vfs_notify_fs_down(enum fs_type fstype);
int            vfs_recover_mount(enum fs_type fstype);
int            vfs_remount_root(void);
int            vfs_mount_root(void);
struct dentry *vfs_root_dentry(void);
struct dentry *namex_dentry(int pid, char *path, int nameiparent, char *name,
                            int allow_dead_final, int *last_is_dot_out);
struct dentry *vfs_namei_dentry(int pid, char *path);
struct dentry *vfs_nameiparent_dentry(int pid, char *path, char *name);
struct vnode  *vfs_namei(int pid, char *path);
struct vnode *vfs_create_path(int pid, char *path, short type,
                              short major, short minor, int open_existing);
int           vfs_unlink_path(int pid, char *path);
int           vfs_link_path(int pid, char *oldpath, char *newpath);
int           vfs_do_mount(int pid, char *fstype_str, char *path, int dev);
int           vfs_do_umount(int pid, char *path);
int           vfs_do_fsck(char *fstype_str, int dev);
int           vfs_mount_begin(int pid, char *fstype_str, char *path, int dev,
                              struct mount **mnt_out);
void          vfs_mount_abort(struct mount *mnt);
int           vfs_mount_finish(struct mount *mnt, int ipc_ret,
                               const struct ipc_reply_msg *rep, int aborted);
int           vfs_umount_prepare(int pid, char *path, struct mount **mnt_out);
void          vfs_umount_detach(struct mount *mnt);
int           vfs_fsck_validate(char *fstype_str, int dev, enum fs_type *type_out);

// vfsd.c: top-level request dispatcher (shared with vfs_async pending pump)
void          vfs_dispatch_request(const struct ipc_request_msg *req);

// vfs_async.c: Non-blocking AsyncCall backend I/O, mount/umount, and fsck engine
int           vfs_async_active_count(void);
int           vfs_async_fsck_busy(enum fs_type fstype);
int           vfs_async_aborted_vf_refs(int vf_idx);
int           vfs_async_mount_busy_live(const struct mount *mnt);
int           vfs_async_mount_has_aborted(const struct mount *mnt);
int           vfs_async_park_req(const struct ipc_request_msg *req);
int           vfs_async_start_read(const struct ipc_request_msg *req, int vf_idx, uint32 n);
int           vfs_async_start_write(const struct ipc_request_msg *req, int vf_idx, uint32 n);
int           vfs_async_start_getdents(const struct ipc_request_msg *req, int vf_idx, uint32 n);
int           vfs_async_start_exec_read(const struct ipc_request_msg *req,
                                        struct vnode *vp, uint off, uint32 n);
int           vfs_async_start_fstat(const struct ipc_request_msg *req, int vf_idx);
int           vfs_async_start_mount(const struct ipc_request_msg *req,
                                    char *fstype_str, char *path, int dev);
int           vfs_async_start_umount(const struct ipc_request_msg *req, char *path);
int           vfs_async_start_fsck(const struct ipc_request_msg *req,
                                   char *fstype_str, int dev);
void          vfs_async_pump_completions(void);
void          vfs_async_pump_pending(void);
void          vfs_async_on_proc_exit(int pid);

// vfs_fd.c: Process / FD / Pipe / Console pumps & lifecycle hooks
void             vfs_reply_status(uint64 rcvid, int status, uint64 d0);
struct vfs_proc *find_proc(int pid);
struct vfs_proc *find_or_alloc_proc(int pid);
int              alloc_fd(struct vfs_proc *vp, int vf_idx);
int              alloc_vfile(void);
int              alloc_pipe_slot(void);
int              park_waiter(enum wait_kind kind, int pid, int pipe_id,
                             uint64 rcvid, uint32 len, uint32 off);
int              has_console_waiters(void);
struct io_waiter *oldest_waiter(enum wait_kind kind, int pipe_id);
void             vfile_close(int vf_idx);
int              pipe_step_read(struct vfs_pipe *pi, uint64 rcvid, uint32 n);
int              pipe_step_write(struct vfs_pipe *pi, uint64 rcvid, uint32 n, uint32 *io_off);
void             pump_pipe(int pipe_id);
int              console_step_read(uint64 rcvid, uint32 len);
void             pump_console_waiters(void);
int              console_step_write(uint64 rcvid, uint32 len, uint32 *io_off);
void             pump_console_write_waiters(void);
int              handle_hook_fork(const struct ipc_request_msg *req);
int              handle_hook_exit(const struct ipc_request_msg *req);

#endif // _USER_VFS_INTERNAL_H_

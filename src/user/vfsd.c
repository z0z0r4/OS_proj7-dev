// SPDX-License-Identifier: BSD-2-Clause
//
// Centralized user-space Virtual File System daemon (vfsd).
//
// Owns all VFS policy and namespace state outside the microkernel:
//   - Per-process FD tables (ofile[NOFILE]) and current working directory (cwd)
//   - Open file table (vfiles[NFILE]) with shared offsets and refcounts
//   - Mount table (mtable[NMOUNT]), cross-mount ".." traversal, busy checks,
//     and mountpoint unlink protection (zero reverse callbacks from FS daemons)
//   - Unified vnode cache (vtable[NVNODE]) with exact FUSE-style nlookup
//     reference tracking over kernel/fs_abi.h to xv6fsd, ext2d, and fat32d
//   - User-space in-memory pipes and non-blocking console I/O delegation
//   - Kernel ELF loader byte-stream service (EXEC_OP_OPEN/READ/CLOSE,
//     restricted strictly to kernel-originated RPCs with sender_pid == 0)
//

#include "kernel/types.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "include/fs.h"
#include "include/file.h"
#include "kernel/ipc.h"
#include "abi/console_abi.h"
#include "abi/proc_hook_abi.h"
#include "abi/fs_abi.h"
#include "abi/vfs_abi.h"
#include "abi/exec_abi.h"
#include "user/user.h"
#include "user/ipc_loop.h"

#define STAGE_SZ    4096

_Static_assert(CAP_VFSD < NOIPC, "CAP_VFSD must fit in NOIPC");
_Static_assert(MAXPATH <= FS_MAXNAME + 1, "MAXPATH component must fit in FS_MAXNAME");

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

struct vnode {
  uint          dev;
  uint          inum;
  int           ref;
  int           unhashed;
  int           valid;
  uint64        nlookup;
  uint64        mnt_gen;
  struct mount *mnt;
  short         type;
  short         major;
  short         minor;
};

struct mount {
  enum mount_state state;
  enum fs_type     fstype;
  uint             dev;
  uint64           gen;
  struct vnode    *mountpoint;
  struct vnode    *parent;
  struct vnode    *root;
  char             mp_name[MAXPATH];
  char             mp_subpath[MAXPATH];
  uint64           close_gen;
  uint64           last_drain_gen;
  int              drain_armed;
  int              drain_budget;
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
  char          readable;
  char          writable;
  short         pipe_id;
  struct vnode *vp;
  uint64        mnt_gen;
  uint          off;
};

struct vfs_proc {
  int           used;
  int           pid;
  short         ofile[NOFILE];
  struct vnode *cwd;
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

static int recv_cap;
static int console_cap;
static int fs_caps[FS_MAX];

static struct mount       mtable[NMOUNT];
static struct vnode       vtable[NVNODE];
static struct vfs_proc    procs[NPROC];
static struct vfs_file    vfiles[NFILE];
static struct vfs_pipe    pipes[NPIPE];
static struct io_waiter   waiters[NPROC];
static struct exec_handle exec_slots[NEXEC_SLOT];

static uint64 wait_seq_gen;
static uint64 exec_gen_seq;
static uint64 mount_gen_seq;
static uchar  fs_stage[STAGE_SZ];
static struct dirent legacy_dirent_stage[64];

static void pump_pipe(int pipe_id);
static struct vnode *vfs_root(void);
static void vfs_mark_root_stale(void);
static int vfs_remount_root(void);
static void vput(struct vnode *vp);

static int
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

static int
namecmp(const char *s, const char *t)
{
  return vfs_strncmp(s, t, MAXPATH);
}

static uint32
fs_namelen(const char *name)
{
  if(name == 0)
    return 0;
  uint32 n = 0;
  while(n < MAXPATH - 1 && name[n] != '\0')
    n++;
  return n;
}

static struct ipc_loop srv_loop;

static void
reply_status(uint64 rcvid, int status, uint64 d0)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  rep.data[0] = d0;
  ipc_loop_reply(&srv_loop, rcvid, &rep);
}

// ---- Backend FS IPC client helpers (vfsd -> xv6fsd / ext2d / fat32d) ----

static int
fs_cap_for(enum fs_type fstype)
{
  if(fstype <= FS_NONE || fstype >= FS_MAX)
    return -1;
  return fs_caps[fstype];
}

static int
vp_is_live(const struct vnode *vp)
{
  return vp != 0 && vp->mnt != 0 &&
         vp->mnt->state != MOUNT_FREE &&
         vp->mnt_gen != 0 &&
         vp->mnt_gen == vp->mnt->gen;
}

static void
fs_forget_raw(enum fs_type fstype, uint inum, uint64 nlookup)
{
  int cap = fs_cap_for(fstype);
  if(cap < 0 || nlookup == 0)
    return;
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_FORGET;
  req.data[0] = (uint64)inum;
  req.data[1] = nlookup;
  if(ipc_call(cap, &req, &rep) == EIPC_DEAD && fstype == FS_XV6)
    vfs_mark_root_stale();
}

// ---- Vnode cache & lifecycle ----

static struct vnode *
vget(struct mount *mnt, uint inum)
{
  if(mnt == 0 || mnt->gen == 0)
    return 0;

  struct vnode *empty = 0;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if(vp->ref > 0 && !vp->unhashed &&
       vp->mnt == mnt && vp->mnt_gen == mnt->gen &&
       vp->dev == mnt->dev && vp->inum == inum){
      vp->ref++;
      return vp;
    }
    if(empty == 0 && vp->ref == 0)
      empty = vp;
  }

  if(empty == 0)
    return 0;

  memset(empty, 0, sizeof(*empty));
  empty->dev = mnt->dev;
  empty->inum = inum;
  empty->ref = 1;
  empty->mnt = mnt;
  empty->mnt_gen = mnt->gen;
  return empty;
}

static struct vnode *
vdup(struct vnode *vp)
{
  if(vp == 0)
    return 0;
  if(vp->ref < 1)
    exit(1);
  vp->ref++;
  return vp;
}

static void
vput(struct vnode *vp)
{
  if(vp == 0)
    return;
  if(vp->ref < 1)
    exit(1);

  if(vp->ref == 1){
    uint64 nlookup = vp->nlookup;
    int live = vp_is_live(vp);
    enum fs_type fstype = vp->mnt ? vp->mnt->fstype : FS_NONE;
    uint inum = vp->inum;

    vp->unhashed = 1;
    vp->valid = 0;
    vp->nlookup = 0;

    if(live && nlookup > 0 && fstype != FS_NONE)
      fs_forget_raw(fstype, inum, nlookup);

    vp->mnt = 0;
    vp->mnt_gen = 0;
    vp->dev = 0;
    vp->inum = 0;
    vp->type = 0;
    vp->major = 0;
    vp->minor = 0;
    vp->unhashed = 0;
  }

  vp->ref--;
}

static struct vnode *
fs_attach(struct mount *mnt, uint inum, short type, short major, short minor)
{
  struct vnode *vp = vget(mnt, inum);
  if(vp == 0){
    fs_forget_raw(mnt->fstype, inum, 1);
    return 0;
  }

  if(vp->valid){
    vp->nlookup++;
    return vp;
  }

  vp->type = type;
  vp->major = major;
  vp->minor = minor;
  vp->nlookup = 1;
  vp->valid = 1;
  return vp;
}

static int
vfs_mount_busy(struct mount *mnt)
{
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if(vp->ref == 0 || vp->mnt != mnt)
      continue;
    int refs = vp->ref - (vp == mnt->root);
    if(refs > 0)
      return 1;
  }
  return 0;
}

// ---- Backend FS RPC wrappers ----

static int
fs_dispatch(struct vnode *vp, const struct ipc_request_msg *req,
            struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  if(vp != 0 && vp == mtable[0].root && mtable[0].state != MOUNTED){
    if(vfs_remount_root() < 0)
      return -1;
  }
  if(!vp_is_live(vp))
    return -1;
  int cap = fs_cap_for(vp->mnt->fstype);
  if(cap < 0)
    return -1;

  int is_root_mnt = (vp->mnt == &mtable[0]);
  int rc = (ngrants > 0)
    ? ipc_call_grant(cap, req, rep, g, ngrants)
    : ipc_call(cap, req, rep);

  if(rc != EIPC_OK){
    if(rc == EIPC_DEAD && is_root_mnt)
      vfs_mark_root_stale();
    return -1;
  }

  if(rep->status == FS_ERR_UNMOUNTED){
    if(is_root_mnt)
      vfs_remount_root();
    return FS_ERR_UNMOUNTED;
  }

  if(rep->status < 0)
    return -1;
  return rep->status;
}

static int
fs_call_vnode(struct vnode *vp, const struct ipc_request_msg *req,
              struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  int st = fs_dispatch(vp, req, rep, g, ngrants);
  return (st < 0) ? -1 : st;
}

static int
fs_call_root_retry(struct vnode *vp, struct ipc_request_msg *req,
                   struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  int st = fs_dispatch(vp, req, rep, g, ngrants);
  if(st == FS_ERR_UNMOUNTED && vp == mtable[0].root &&
     mtable[0].state == MOUNTED){
    memset(rep, 0, sizeof(*rep));
    st = fs_dispatch(vp, req, rep, g, ngrants);
  }
  return (st < 0) ? -1 : st;
}

static int
fs_read(struct vnode *vp, void *dst, uint off, uint n)
{
  if(n == 0)
    return 0;
  if(vp == 0 || vp->mnt == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_READ;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)off;
  req.data[2] = (uint64)n;
  g.va = (uint64)dst;
  g.len = n;
  g.flags = IPC_GRANT_W;

  return fs_call_vnode(vp, &req, &rep, &g, 1);
}

static int
fs_readdir(struct vnode *vp, void *dst, uint *off, uint n, uint max_entries)
{
  if(off == 0)
    return -1;
  if(n == 0)
    return 0;
  if(vp == 0 || vp->mnt == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_READDIR;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)*off;
  req.data[2] = (uint64)n;
  req.data[3] = (uint64)max_entries;
  g.va = (uint64)dst;
  g.len = n;
  g.flags = IPC_GRANT_W;

  int st = (*off == 0)
    ? fs_call_root_retry(vp, &req, &rep, &g, 1)
    : fs_call_vnode(vp, &req, &rep, &g, 1);
  if(st >= 0)
    *off = (uint)rep.data[0];
  return st;
}

static int
fs_write(struct vnode *vp, const void *src, uint off, uint n)
{
  if(n == 0)
    return 0;
  if(vp == 0 || vp->mnt == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_WRITE;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)off;
  req.data[2] = (uint64)n;
  g.va = (uint64)src;
  g.len = n;
  g.flags = IPC_GRANT_R;

  return fs_call_vnode(vp, &req, &rep, &g, 1);
}

static int
fs_stat(struct vnode *vp, struct stat *st)
{
  if(st == 0 || vp == 0 || vp->mnt == 0)
    return -1;
  memset(st, 0, sizeof(*st));
  st->dev = vp->dev;
  st->ino = vp->inum;
  st->type = vp->type;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_STAT;
  req.data[0] = (uint64)vp->inum;
  if(fs_call_root_retry(vp, &req, &rep, 0, 0) != 0)
    return -1;

  st->type = (short)rep.data[0];
  st->nlink = (short)rep.data[1];
  st->size = rep.data[2];
  return 0;
}

static int
fs_trunc(struct vnode *vp)
{
  if(vp == 0 || vp->mnt == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_TRUNC;
  req.data[0] = (uint64)vp->inum;
  return (fs_call_vnode(vp, &req, &rep, 0, 0) == 0) ? 0 : -1;
}

static struct vnode *
fs_lookup(struct vnode *dp, const char *name)
{
  uint32 nlen = fs_namelen(name);
  if(dp == 0 || dp->mnt == 0 || nlen == 0)
    return 0;
  struct mount *mnt = dp->mnt;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_LOOKUP;
  req.data[0] = (uint64)dp->inum;
  g.va = (uint64)name;
  g.len = nlen;
  g.flags = IPC_GRANT_R;

  if(fs_call_root_retry(dp, &req, &rep, &g, 1) != 0)
    return 0;

  return fs_attach(mnt, (uint)rep.data[0],
                   (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

static struct vnode *
fs_create(struct vnode *dp, const char *name, short type,
          short major, short minor, int open_existing)
{
  uint32 nlen = fs_namelen(name);
  if(dp == 0 || dp->mnt == 0 || nlen == 0)
    return 0;
  struct mount *mnt = dp->mnt;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  if(type == T_DEVICE){
    req.tag = FS_OP_MKNOD;
    req.data[0] = (uint64)dp->inum;
    req.data[1] = (uint64)(ushort)major;
    req.data[2] = (uint64)(ushort)minor;
  } else {
    req.tag = FS_OP_CREATE;
    req.data[0] = (uint64)dp->inum;
    req.data[1] = (uint64)(ushort)type;
    req.data[2] = (uint64)(open_existing ? 1 : 0);
  }
  g.va = (uint64)name;
  g.len = nlen;
  g.flags = IPC_GRANT_R;

  if(fs_call_root_retry(dp, &req, &rep, &g, 1) != 0)
    return 0;

  return fs_attach(mnt, (uint)rep.data[0],
                   (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

static int
fs_unlink(struct vnode *dp, const char *name)
{
  uint32 nlen = fs_namelen(name);
  if(dp == 0 || dp->mnt == 0 || nlen == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_UNLINK;
  req.data[0] = (uint64)dp->inum;
  g.va = (uint64)name;
  g.len = nlen;
  g.flags = IPC_GRANT_R;

  return (fs_call_root_retry(dp, &req, &rep, &g, 1) == 0) ? 0 : -1;
}

static int
fs_link(struct vnode *ip, struct vnode *dp, const char *name)
{
  uint32 nlen = fs_namelen(name);
  if(!vp_is_live(ip) || !vp_is_live(dp) ||
     ip->mnt != dp->mnt || ip->mnt_gen != dp->mnt_gen || nlen == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_LINK;
  req.data[0] = (uint64)ip->inum;
  req.data[1] = (uint64)dp->inum;
  g.va = (uint64)name;
  g.len = nlen;
  g.flags = IPC_GRANT_R;

  return (fs_call_vnode(dp, &req, &rep, &g, 1) == 0) ? 0 : -1;
}

static int fs_unmount_volume(struct mount *mnt);

static int
fs_mount_volume(struct mount *mnt)
{
  int cap = fs_cap_for(mnt->fstype);
  if(cap < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_MOUNT;
  req.data[0] = (uint64)mnt->dev;

  if(ipc_call(cap, &req, &rep) != EIPC_OK || rep.status != 0)
    return -1;

  if(mnt->root != 0){
    struct vnode *rvp = mnt->root;
    rvp->inum = (uint)rep.data[0];
    rvp->type = (short)rep.data[1];
    rvp->major = (short)rep.data[2];
    rvp->minor = (short)rep.data[3];
    rvp->mnt_gen = mnt->gen;
    rvp->nlookup = 1;
    rvp->valid = 1;
    return 0;
  }

  mnt->root = fs_attach(mnt, (uint)rep.data[0],
                        (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
  if(mnt->root == 0){
    (void)fs_unmount_volume(mnt);
    return -1;
  }
  return 0;
}

static int
fs_unmount_volume(struct mount *mnt)
{
  int cap = fs_cap_for(mnt->fstype);
  if(cap < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_UNMOUNT;
  int rc = ipc_call(cap, &req, &rep);
  if(rc == EIPC_DEAD)
    return 0;
  if(rc != EIPC_OK)
    return -1;
  return (rep.status == 0 || rep.status == FS_ERR_UNMOUNTED) ? 0 : -1;
}

// ---- Process / FD / Pipe / Waiter management ----

static struct vfs_proc *
find_proc(int pid)
{
  if(pid <= 0)
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].pid == pid)
      return &procs[i];
  }
  return 0;
}

static struct vfs_proc *
find_or_alloc_proc(int pid)
{
  struct vfs_proc *vp = find_proc(pid);
  if(vp != 0){
    if(vp->cwd == 0)
      vp->cwd = vfs_root();
    return vp;
  }
  if(pid <= 0)
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(!procs[i].used){
      procs[i].used = 1;
      procs[i].pid = pid;
      for(int fd = 0; fd < NOFILE; fd++)
        procs[i].ofile[fd] = -1;
      procs[i].cwd = vfs_root();
      return &procs[i];
    }
  }
  return 0;
}

static int
alloc_fd(struct vfs_proc *vp, int vf_idx)
{
  for(int fd = 0; fd < NOFILE; fd++){
    if(vp->ofile[fd] < 0){
      vp->ofile[fd] = (short)vf_idx;
      return fd;
    }
  }
  return -1;
}

static int
alloc_vfile(void)
{
  for(int i = 0; i < NFILE; i++){
    if(vfiles[i].refcnt == 0 && vfiles[i].type == VF_NONE){
      memset(&vfiles[i], 0, sizeof(vfiles[i]));
      vfiles[i].refcnt = 1;
      vfiles[i].pipe_id = -1;
      vfiles[i].vp = 0;
      return i;
    }
  }
  return -1;
}

static int
alloc_pipe_slot(void)
{
  for(int i = 0; i < NPIPE; i++){
    if(!pipes[i].used){
      memset(&pipes[i], 0, sizeof(pipes[i]));
      pipes[i].used = 1;
      pipes[i].readopen = 1;
      pipes[i].writeopen = 1;
      return i;
    }
  }
  return -1;
}

static int
park_waiter(enum wait_kind kind, int pid, int pipe_id,
            uint64 rcvid, uint32 len, uint32 off)
{
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind == WAIT_NONE){
      waiters[i].kind = kind;
      waiters[i].pid = pid;
      waiters[i].pipe_id = pipe_id;
      waiters[i].rcvid = rcvid;
      waiters[i].len = len;
      waiters[i].off = off;
      waiters[i].seq = ++wait_seq_gen;
      return 0;
    }
  }
  return -1;
}

static int
has_console_waiters(void)
{
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind == WAIT_CONSOLE_READ)
      return 1;
  }
  return 0;
}

static struct io_waiter *
oldest_waiter(enum wait_kind kind, int pipe_id)
{
  struct io_waiter *best = 0;
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind != kind)
      continue;
    if(kind != WAIT_CONSOLE_READ && waiters[i].pipe_id != pipe_id)
      continue;
    if(best == 0 || waiters[i].seq < best->seq)
      best = &waiters[i];
  }
  return best;
}

static void
pipe_close_end(int pipe_id, int writable)
{
  if(pipe_id < 0 || pipe_id >= NPIPE || !pipes[pipe_id].used)
    return;

  struct vfs_pipe *pi = &pipes[pipe_id];
  if(writable)
    pi->writeopen = 0;
  else
    pi->readopen = 0;

  pump_pipe(pipe_id);

  if(!pi->readopen && !pi->writeopen)
    memset(pi, 0, sizeof(*pi));
}

static void
vfile_close(int vf_idx)
{
  if(vf_idx < 0 || vf_idx >= NFILE)
    return;
  struct vfs_file *vf = &vfiles[vf_idx];
  if(vf->refcnt <= 0)
    return;
  if(--vf->refcnt > 0)
    return;

  struct vfs_file copy = *vf;
  memset(vf, 0, sizeof(*vf));
  vf->pipe_id = -1;
  vf->vp = 0;

  if(copy.type == VF_PIPE){
    pipe_close_end(copy.pipe_id, copy.writable);
  } else if(copy.type == VF_INODE || copy.type == VF_CONSOLE){
    if(copy.vp != 0){
      if(copy.vp->mnt != 0)
        copy.vp->mnt->close_gen++;
      vput(copy.vp);
    }
  }
}

// ---- VFS mount table & pathname resolution ----

static enum fs_type
vfs_parse_fstype(const char *fstype)
{
  if(vfs_strncmp(fstype, "xv6", 4) == 0)
    return FS_XV6;
  if(vfs_strncmp(fstype, "ext2", 5) == 0)
    return FS_EXT2;
  if(vfs_strncmp(fstype, "fat32", 6) == 0)
    return FS_FAT32;
  return FS_NONE;
}

static void
vfs_mark_root_stale(void)
{
  struct mount *root = &mtable[0];
  if(root->state == MOUNT_FREE)
    return;
  root->state = MOUNT_FREE;
  root->gen = ++mount_gen_seq;
}

static int
vfs_remount_root(void)
{
  struct mount *root = &mtable[0];
  root->state = MOUNTING;
  root->fstype = FS_XV6;
  root->dev = ROOTDEV;
  root->gen = ++mount_gen_seq;

  if(fs_mount_volume(root) < 0 || root->root == 0){
    root->state = MOUNT_FREE;
    return -1;
  }

  root->state = MOUNTED;
  return 0;
}

static int
vfs_mount_root(void)
{
  if(mtable[0].state != MOUNT_FREE || mtable[0].root != 0)
    return -1;
  return vfs_remount_root();
}

static struct vnode *
vfs_root(void)
{
  if(mtable[0].state != MOUNTED){
    if(vfs_remount_root() < 0)
      return 0;
  }
  return vdup(mtable[0].root);
}

static struct mount *
vfs_mountpoint(struct vnode *vp)
{
  if(vp == 0)
    return 0;
  for(int i = 1; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state != MOUNT_FREE &&
       mnt->mountpoint != 0 &&
       mnt->mountpoint->dev == vp->dev &&
       mnt->mountpoint->inum == vp->inum)
      return mnt;
  }
  return 0;
}

static struct vnode *
vfs_mounted_root(struct vnode *vp)
{
  if(vp == 0)
    return 0;
  for(int i = 1; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state == MOUNTED &&
       mnt->mountpoint != 0 &&
       mnt->mountpoint->dev == vp->dev &&
       mnt->mountpoint->inum == vp->inum &&
       mnt->root != 0)
      return vdup(mnt->root);
  }
  return 0;
}

static struct vnode *
vfs_lookup(struct vnode *dp, const char *name)
{
  if(dp == 0)
    return 0;

  if(namecmp(name, "..") == 0){
    for(int i = 1; i < NMOUNT; i++){
      struct mount *mnt = &mtable[i];
      if((mnt->state == MOUNTED || mnt->state == MOUNT_UNMOUNTING) &&
         mnt->root == dp && mnt->parent != 0)
        return vdup(mnt->parent);
    }
  }

  return fs_lookup(dp, name);
}

static char *
skipelem(char *path, char *name)
{
  while(*path == '/')
    path++;
  if(*path == 0)
    return 0;
  char *s = path;
  while(*path != '/' && *path != 0)
    path++;
  int len = (int)(path - s);
  if(len >= MAXPATH)
    len = MAXPATH - 1;
  memmove(name, s, len);
  name[len] = '\0';
  while(*path == '/')
    path++;
  return path;
}

static int
pid_holds_fd_on_mount(int pid, const struct mount *mnt)
{
  struct vfs_proc *pr = find_proc(pid);
  if(pr == 0 || mnt == 0)
    return 0;
  for(int fd = 0; fd < NOFILE; fd++){
    int vf_idx = pr->ofile[fd];
    if(vf_idx >= 0 && vfiles[vf_idx].vp != 0 && vfiles[vf_idx].vp->mnt == mnt)
      return 1;
  }
  return 0;
}

static int
mount_only_other_fds_busy(const struct mount *mnt, int caller_pid)
{
  if(mnt == 0 || pid_holds_fd_on_mount(caller_pid, mnt))
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].cwd != 0 && procs[i].cwd->mnt == mnt)
      return 0;
  }
  for(int i = 0; i < NEXEC_SLOT; i++){
    if(exec_slots[i].used && exec_slots[i].vp != 0 && exec_slots[i].vp->mnt == mnt)
      return 0;
  }
  return 1;
}

static struct vnode *
namex_ext(int pid, char *path, int nameiparent, char *name,
          int open_gate, int *eagain_out)
{
  struct vnode *vp;

  if(*path == '/'){
    vp = vfs_root();
  } else {
    struct vfs_proc *pr = find_or_alloc_proc(pid);
    vp = (pr != 0 && pr->cwd != 0) ? vdup(pr->cwd) : vfs_root();
  }
  if(vp == 0)
    return 0;

  while((path = skipelem(path, name)) != 0){
    if(vp->type != T_DIR){
      vput(vp);
      return 0;
    }
    if(nameiparent && *path == '\0')
      return vp;
    struct vnode *next = vfs_lookup(vp, name);
    if(next == 0){
      vput(vp);
      return 0;
    }
    vput(vp);
    struct vnode *mroot = vfs_mounted_root(next);
    if(mroot != 0){
      if(open_gate && mroot->mnt != 0 && mroot->mnt->drain_budget > 0 &&
         !pid_holds_fd_on_mount(pid, mroot->mnt)){
        mroot->mnt->drain_budget--;
        if(eagain_out)
          *eagain_out = 1;
        vput(mroot);
        vput(next);
        return 0;
      }
      vput(next);
      next = mroot;
    }
    vp = next;
  }

  if(nameiparent){
    vput(vp);
    return 0;
  }
  if(vp == mtable[0].root && mtable[0].state != MOUNTED){
    if(vfs_remount_root() < 0){
      vput(vp);
      return 0;
    }
  }
  if(!vp_is_live(vp)){
    vput(vp);
    return 0;
  }
  return vp;
}

static struct vnode *
namex(int pid, char *path, int nameiparent, char *name)
{
  return namex_ext(pid, path, nameiparent, name, 0, 0);
}

static struct vnode *
vfs_namei(int pid, char *path)
{
  char name[MAXPATH];
  return namex(pid, path, 0, name);
}

static struct vnode *
vfs_nameiparent(int pid, char *path, char *name)
{
  return namex(pid, path, 1, name);
}

static struct vnode *
vfs_create_path_ext(int pid, char *path, short type,
                    short major, short minor, int open_existing,
                    int open_gate, int *eagain_out)
{
  char name[MAXPATH];
  struct vnode *dp = namex_ext(pid, path, 1, name, open_gate, eagain_out);
  if(dp == 0)
    return 0;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0 || dp->type != T_DIR){
    vput(dp);
    return 0;
  }
  struct vnode *vp = fs_create(dp, name, type, major, minor, open_existing);
  vput(dp);
  return vp;
}

static struct vnode *
vfs_create_path(int pid, char *path, short type,
                short major, short minor, int open_existing)
{
  return vfs_create_path_ext(pid, path, type, major, minor, open_existing, 0, 0);
}

static int
vfs_unlink_path(int pid, char *path)
{
  char name[MAXPATH];
  struct vnode *dp = vfs_nameiparent(pid, path, name);
  if(dp == 0)
    return -1;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0 || dp->type != T_DIR){
    vput(dp);
    return -1;
  }

  // Enforce mountpoint unlink rejection strictly inside single-threaded vfsd
  // (zero reverse callbacks from filesystem daemons and zero TOCTOU window).
  struct vnode *target = vfs_lookup(dp, name);
  if(target == 0){
    vput(dp);
    return -1;
  }
  if(vfs_mountpoint(target) != 0){
    vput(target);
    vput(dp);
    return -1;
  }
  vput(target);

  int r = fs_unlink(dp, name);
  vput(dp);
  return r;
}

static int
vfs_link_path(int pid, char *oldpath, char *newpath)
{
  char name[MAXPATH];
  struct vnode *ip = vfs_namei(pid, oldpath);
  if(ip == 0)
    return -1;
  struct vnode *dp = vfs_nameiparent(pid, newpath, name);
  if(dp == 0){
    vput(ip);
    return -1;
  }
  int r = -1;
  if(ip->mnt == dp->mnt)
    r = fs_link(ip, dp, name);
  vput(dp);
  vput(ip);
  return r;
}

static int
vfs_valid_mount_dev(int dev)
{
  return dev == EXT2DEV || dev == FAT32DEV;
}

static int
vfs_has_child_mount(struct mount *mnt)
{
  for(int i = 1; i < NMOUNT; i++){
    struct mount *child = &mtable[i];
    if(child == mnt || child->state == MOUNT_FREE)
      continue;
    if((child->mountpoint != 0 && child->mountpoint->mnt == mnt) ||
       (child->parent != 0 && child->parent->mnt == mnt))
      return 1;
  }
  return 0;
}

static int
subpath_apply(char *subpath, const char *name)
{
  if(name[0] == '.' && name[1] == '\0')
    return 0;
  if(name[0] == '.' && name[1] == '.' && name[2] == '\0'){
    if(subpath[0] == '\0')
      return -1;
    int last_slash = -1;
    for(int i = 0; subpath[i] != '\0'; i++){
      if(subpath[i] == '/')
        last_slash = i;
    }
    if(last_slash < 0)
      subpath[0] = '\0';
    else
      subpath[last_slash] = '\0';
    return 0;
  }

  int slen = 0;
  while(subpath[slen] != '\0')
    slen++;
  int nlen = 0;
  while(nlen < MAXPATH - 1 && name[nlen] != '\0')
    nlen++;
  if(nlen == 0 || slen + (slen > 0 ? 1 : 0) + nlen + 1 > MAXPATH)
    return -1;
  if(slen > 0)
    subpath[slen++] = '/';
  memmove(subpath + slen, name, (uint)nlen);
  subpath[slen + nlen] = '\0';
  return 0;
}

// Compute the mount-relative subpath (e.g. "sub" or "a/sub") inside the
// enclosing mount where `path` terminates. When `allow_dead_tail` is set and
// lookup fails inside a non-root mount (e.g. because that parent FS daemon
// crashed/restarted), normalizes the remaining components so vfs_do_umount()
// can still locate a nested child mount beneath the dead parent FS.
static int
vfs_resolve_subpath(int pid, char *path, int allow_dead_tail,
                    struct mount **mnt_out, char *subpath_out)
{
  *mnt_out = 0;
  subpath_out[0] = '\0';

  struct vnode *vp;
  if(*path == '/'){
    vp = vfs_root();
  } else {
    struct vfs_proc *pr = find_or_alloc_proc(pid);
    vp = (pr != 0 && pr->cwd != 0) ? vdup(pr->cwd) : vfs_root();
  }
  if(vp == 0)
    return -1;

  int valid = (vp->mnt != 0 && vp == vp->mnt->root);
  struct mount *base_mnt = valid ? vp->mnt : 0;
  char elem[MAXPATH];

  while((path = skipelem(path, elem)) != 0){
    if(vp->type != T_DIR){
      vput(vp);
      return -1;
    }
    struct vnode *next = vfs_lookup(vp, elem);
    if(next == 0){
      if(!allow_dead_tail || !valid || base_mnt == 0 || base_mnt == &mtable[0]){
        vput(vp);
        return -1;
      }
      if(subpath_apply(subpath_out, elem) < 0){
        vput(vp);
        return -1;
      }
      while((path = skipelem(path, elem)) != 0){
        if(subpath_apply(subpath_out, elem) < 0){
          vput(vp);
          return -1;
        }
      }
      vput(vp);
      if(subpath_out[0] == '\0')
        return -1;
      *mnt_out = base_mnt;
      return 0;
    }

    if(namecmp(elem, "..") == 0 && vp->mnt != 0 && vp == vp->mnt->root){
      valid = (next->mnt != 0 && next == next->mnt->root);
      base_mnt = valid ? next->mnt : 0;
      subpath_out[0] = '\0';
    } else if(valid){
      if(subpath_apply(subpath_out, elem) < 0)
        valid = 0;
    }

    vput(vp);
    if(*path != '\0'){
      struct vnode *mroot = vfs_mounted_root(next);
      if(mroot != 0){
        vput(next);
        next = mroot;
        valid = 1;
        base_mnt = next->mnt;
        subpath_out[0] = '\0';
      }
    }
    vp = next;
  }

  vput(vp);
  if(!valid || base_mnt == 0 || subpath_out[0] == '\0')
    return -1;
  *mnt_out = base_mnt;
  return 0;
}

static int
vfs_do_mount(int pid, char *fstype_str, char *path, int dev)
{
  if(fstype_str == 0 || path == 0 || !vfs_valid_mount_dev(dev))
    return -1;

  enum fs_type type = vfs_parse_fstype(fstype_str);
  if(type == FS_NONE || type == FS_XV6 || fs_cap_for(type) < 0)
    return -1;

  if(path[0] == '/' && path[1] == '\0')
    return -1;

  char name[MAXPATH];
  struct vnode *parent = vfs_nameiparent(pid, path, name);
  if(parent == 0)
    return -1;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
    vput(parent);
    return -1;
  }

  struct vnode *mp = vfs_lookup(parent, name);
  if(mp == 0){
    vput(parent);
    return -1;
  }

  struct stat st;
  if(fs_stat(mp, &st) < 0 ||
     (mp->dev == ROOTDEV && mp->inum == ROOTINO) ||
     mp->type != T_DIR || st.nlink < 1){
    vput(mp);
    vput(parent);
    return -1;
  }

  int free_idx = -1;
  for(int i = 1; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state == MOUNT_FREE){
      if(free_idx < 0)
        free_idx = i;
      continue;
    }
    if(mnt->fstype == type ||
       mnt->dev == (uint)dev ||
       (mnt->mountpoint != 0 &&
        mnt->mountpoint->dev == mp->dev &&
        mnt->mountpoint->inum == mp->inum) ||
       (mnt->state == MOUNTED && mnt->root != 0 &&
        mnt->root->dev == mp->dev &&
        mnt->root->inum == mp->inum)){
      free_idx = -1;
      break;
    }
  }

  if(free_idx < 0){
    vput(mp);
    vput(parent);
    return -1;
  }

  struct mount *mnt = &mtable[free_idx];
  memset(mnt, 0, sizeof(*mnt));
  mnt->fstype = type;
  mnt->dev = (uint)dev;
  mnt->gen = ++mount_gen_seq;
  mnt->mountpoint = mp;
  mnt->parent = parent;
  memmove(mnt->mp_name, name, fs_namelen(name) + 1);
  {
    struct mount *sub_mnt = 0;
    char subpath[MAXPATH];
    if(vfs_resolve_subpath(pid, path, 0, &sub_mnt, subpath) == 0 &&
       sub_mnt == parent->mnt)
      memmove(mnt->mp_subpath, subpath, MAXPATH);
  }
  mnt->state = MOUNTING;

  if(fs_mount_volume(mnt) < 0 || mnt->root == 0){
    memset(mnt, 0, sizeof(*mnt));
    vput(mp);
    vput(parent);
    return -1;
  }

  mnt->state = MOUNTED;
  return 0;
}

static int
vfs_do_umount(int pid, char *path)
{
  if(path == 0 || (path[0] == '/' && path[1] == '\0'))
    return -1;

  char name[MAXPATH];
  struct vnode *parent = vfs_nameiparent(pid, path, name);
  struct vnode *mp = 0;
  struct mount *mnt = 0;

  if(parent != 0){
    if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
      vput(parent);
      return -1;
    }

    mp = vfs_lookup(parent, name);
    if(mp != 0){
      for(int i = 1; i < NMOUNT; i++){
        if(mtable[i].state == MOUNTED &&
           mtable[i].mountpoint != 0 &&
           mtable[i].mountpoint->dev == mp->dev &&
           mtable[i].mountpoint->inum == mp->inum){
          mnt = &mtable[i];
          break;
        }
      }
    } else {
      for(int i = 1; i < NMOUNT; i++){
        if(mtable[i].state == MOUNTED &&
           mtable[i].parent == parent &&
           namecmp(mtable[i].mp_name, name) == 0){
          mnt = &mtable[i];
          break;
        }
      }
    }
  } else {
    struct mount *dead_mnt = 0;
    char subpath[MAXPATH];
    if(vfs_resolve_subpath(pid, path, 1, &dead_mnt, subpath) == 0){
      for(int i = 1; i < NMOUNT; i++){
        if(mtable[i].state == MOUNTED &&
           mtable[i].parent != 0 &&
           mtable[i].parent->mnt == dead_mnt &&
           mtable[i].mp_subpath[0] != '\0' &&
           vfs_strncmp(mtable[i].mp_subpath, subpath, MAXPATH) == 0){
          mnt = &mtable[i];
          break;
        }
      }
    }
  }

  if(mnt == 0 || mnt->root == 0 || vfs_has_child_mount(mnt)){
    if(mp != 0)
      vput(mp);
    if(parent != 0)
      vput(parent);
    return -1;
  }

  mnt->state = MOUNT_UNMOUNTING;
  if(vfs_mount_busy(mnt)){
    mnt->state = MOUNTED;
    if(mnt->drain_budget == 0 &&
       (!mnt->drain_armed || mnt->close_gen != mnt->last_drain_gen) &&
       mount_only_other_fds_busy(mnt, pid)){
      mnt->drain_budget = UMOUNT_DRAIN_BUDGET;
      mnt->last_drain_gen = mnt->close_gen;
      mnt->drain_armed = 1;
    }
    if(mp != 0)
      vput(mp);
    if(parent != 0)
      vput(parent);
    return -1;
  }

  struct vnode *root = mnt->root;
  struct vnode *mountpoint = mnt->mountpoint;
  struct vnode *mntparent = mnt->parent;
  mnt->root = 0;
  mnt->parent = 0;

  vput(root);
  int um_rc = fs_unmount_volume(mnt);
  memset(mnt, 0, sizeof(*mnt));

  if(mp != 0)
    vput(mp);
  vput(mountpoint);
  if(parent != 0)
    vput(parent);
  vput(mntparent);
  return (um_rc == 0) ? 0 : -1;
}

// ---- Pipe & Console non-blocking pumps ----

static int
pipe_step_read(struct vfs_pipe *pi, uint64 rcvid, uint32 n)
{
  if(n == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }
  if(pi->nread == pi->nwrite){
    if(!pi->writeopen){
      reply_status(rcvid, 0, 0);
      return 1;
    }
    return 0;
  }

  uint32 avail = pi->nwrite - pi->nread;
  uint32 m = (n < avail) ? n : avail;
  char stage[PIPESIZE];
  for(uint32 i = 0; i < m; i++)
    stage[i] = pi->data[(pi->nread + i) % PIPESIZE];

  int rc = ipc_grant_write(rcvid, 0, 0, stage, m);
  if(rc == EIPC_DEAD)
    return 1;
  if(rc != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }

  pi->nread += m;
  reply_status(rcvid, (int)m, 0);
  return 1;
}

static int
pipe_step_write(struct vfs_pipe *pi, uint64 rcvid, uint32 n, uint32 *io_off)
{
  if(!pi->readopen){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  if(n == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }

  char stage[PIPESIZE];
  uint32 off = *io_off;

  while(off < n && (pi->nwrite - pi->nread) < PIPESIZE){
    if(!pi->readopen){
      *io_off = off;
      reply_status(rcvid, -1, 0);
      return 1;
    }
    uint32 space = PIPESIZE - (pi->nwrite - pi->nread);
    uint32 chunk = n - off;
    if(chunk > space)
      chunk = space;

    int rc = ipc_grant_read(rcvid, 0, stage, off, chunk);
    if(rc == EIPC_DEAD){
      *io_off = off;
      return 1;
    }
    if(rc != EIPC_OK){
      *io_off = off;
      reply_status(rcvid, (off > 0) ? (int)off : -1, 0);
      return 1;
    }

    for(uint32 i = 0; i < chunk; i++)
      pi->data[(pi->nwrite + i) % PIPESIZE] = stage[i];
    pi->nwrite += chunk;
    off += chunk;
  }

  *io_off = off;
  if(off >= n){
    reply_status(rcvid, (int)n, 0);
    return 1;
  }
  if(!pi->readopen){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  return 0;
}

static void
pump_pipe(int pipe_id)
{
  if(pipe_id < 0 || pipe_id >= NPIPE || !pipes[pipe_id].used)
    return;
  struct vfs_pipe *pi = &pipes[pipe_id];

  for(;;){
    int progressed = 0;

    while(pi->nread != pi->nwrite || !pi->writeopen){
      struct io_waiter *w = oldest_waiter(WAIT_PIPE_READ, pipe_id);
      if(w == 0)
        break;
      struct io_waiter cur = *w;
      memset(w, 0, sizeof(*w));
      if(pipe_step_read(pi, cur.rcvid, cur.len))
        progressed = 1;
    }

    while((pi->nwrite - pi->nread) < PIPESIZE || !pi->readopen){
      struct io_waiter *w = oldest_waiter(WAIT_PIPE_WRITE, pipe_id);
      if(w == 0)
        break;
      uint32 off = w->off;
      if(pipe_step_write(pi, w->rcvid, w->len, &off)){
        memset(w, 0, sizeof(*w));
        progressed = 1;
      } else {
        if(off != w->off)
          progressed = 1;
        w->off = off;
        break;
      }
    }

    if(!progressed)
      break;
  }
}

static int
console_step_read(uint64 rcvid, uint32 len)
{
  if(len == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }

  // Probe caller liveness before polling consoled so a killed waiter never drops input.
  int probe = ipc_grant_write(rcvid, 0, 0, fs_stage, 0);
  if(probe == EIPC_DEAD)
    return 1;
  if(probe != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }

  uint32 ask = len < STAGE_SZ ? len : STAGE_SZ;
  struct ipc_request_msg creq;
  struct ipc_reply_msg cresp;
  struct ipc_grant cgrant;

  memset(&creq, 0, sizeof(creq));
  memset(&cresp, 0, sizeof(cresp));
  creq.tag = CONSOLE_OP_READ_POLL;
  creq.data[0] = 1; // peek first; consume only after caller copy succeeds
  cgrant.va = (uint64)fs_stage;
  cgrant.len = ask;
  cgrant.flags = IPC_GRANT_W;

  if(ipc_call_grant(console_cap, &creq, &cresp, &cgrant, 1) != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  if(cresp.status == CONSOLE_AGAIN)
    return 0;
  if(cresp.status < 0){
    reply_status(rcvid, -1, 0);
    return 1;
  }

  uint32 got = (uint32)cresp.status;
  uint64 raw_consumed = cresp.data[0];
  if(got > 0){
    int rc = ipc_grant_write(rcvid, 0, 0, fs_stage, got);
    if(rc == EIPC_DEAD)
      return 1;
    if(rc != EIPC_OK){
      reply_status(rcvid, -1, 0);
      return 1;
    }
  }

  if(raw_consumed > 0){
    struct ipc_request_msg ack_req;
    struct ipc_reply_msg ack_rep;
    memset(&ack_req, 0, sizeof(ack_req));
    memset(&ack_rep, 0, sizeof(ack_rep));
    ack_req.tag = CONSOLE_OP_READ_CONSUME;
    ack_req.data[0] = raw_consumed;
    (void)ipc_call(console_cap, &ack_req, &ack_rep);
  }

  reply_status(rcvid, (int)got, 0);
  return 1;
}

static void
pump_console_waiters(void)
{
  for(;;){
    struct io_waiter *w = oldest_waiter(WAIT_CONSOLE_READ, -1);
    if(w == 0)
      break;
    if(console_step_read(w->rcvid, w->len)){
      memset(w, 0, sizeof(*w));
    } else {
      break;
    }
  }
}

static int
read_grant_cstr_slot(uint64 rcvid, int gslot, char *dst, uint32 max_len)
{
  if(max_len == 0)
    return -1;
  if(ipc_grant_read(rcvid, gslot, dst, 0, max_len) == EIPC_OK){
    for(uint32 i = 0; i < max_len; i++){
      if(dst[i] == '\0')
        return 0;
    }
    return -1;
  }

  for(uint32 i = 0; i < max_len; i++){
    if(ipc_grant_read(rcvid, gslot, &dst[i], i, 1) != EIPC_OK)
      return -1;
    if(dst[i] == '\0')
      return 0;
  }
  return -1;
}

static int
extract_path_grant(const struct ipc_request_msg *req, int gslot,
                   char *dst, uint32 cap_len)
{
  if((req->grant_flags[gslot] & IPC_GRANT_R) == 0 || req->grant_len[gslot] == 0)
    return -1;
  uint32 lim = req->grant_len[gslot] < cap_len ? req->grant_len[gslot] : cap_len;
  return read_grant_cstr_slot(req->rcvid, gslot, dst, lim);
}

// ---- VFS request handlers ----

#define VFS_DEFERRED (-0x40000000)

static int
vfile_inode_ok(struct vfs_file *vf)
{
  if(vf == 0 || vf->vp == 0)
    return 0;
  if(vf->mnt_gen != vf->vp->mnt_gen){
    if(vf->vp == mtable[0].root && vf->off == 0 && vp_is_live(vf->vp))
      vf->mnt_gen = vf->vp->mnt_gen;
    else
      return 0;
  }
  return 1;
}

static int
handle_open(const struct ipc_request_msg *req)
{
  int pid = req->sender_pid;
  int omode = (int)req->data[0];

  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vfs_proc *vp = find_or_alloc_proc(pid);
  if(vp == 0)
    return -1;

  int vf_idx = alloc_vfile();
  if(vf_idx < 0)
    return -1;

  int fd = alloc_fd(vp, vf_idx);
  if(fd < 0){
    vfiles[vf_idx].refcnt = 0;
    return -1;
  }

  struct vnode *vn = 0;
  int eagain = 0;
  if(omode & O_CREATE){
    vn = vfs_create_path_ext(pid, path, T_FILE, 0, 0, 1, 1, &eagain);
  } else {
    char lname[MAXPATH];
    vn = namex_ext(pid, path, 0, lname, 1, &eagain);
    if(vn != 0 && vn->type == T_DIR && omode != O_RDONLY){
      vput(vn);
      vn = 0;
    }
  }

  if(vn == 0){
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    return eagain ? VFS_EAGAIN : -1;
  }

  if(vn->type == T_DEVICE &&
     (vn->major < 0 || vn->major >= NDEV || vn->major != CONSOLE)){
    vput(vn);
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    return -1;
  }

  if((omode & O_TRUNC) && vn->type == T_FILE){
    if(fs_trunc(vn) < 0){
      vput(vn);
      vp->ofile[fd] = -1;
      vfiles[vf_idx].refcnt = 0;
      return -1;
    }
  }

  struct vfs_file *vf = &vfiles[vf_idx];
  vf->type = (vn->type == T_DEVICE) ? VF_CONSOLE : VF_INODE;
  vf->vp = vn;
  vf->mnt_gen = vn->mnt_gen;
  vf->off = 0;
  vf->readable = !(omode & O_WRONLY);
  vf->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  return fd;
}

// Legacy compatibility shim confined strictly to vfsd: adapts backend-neutral
// struct fs_dirent records from FS_OP_READDIR into 16-byte xv6 struct dirent
// entries for legacy callers (such as inherited usertests) calling read(dirfd).
static int
vfs_read_legacy_dirents(struct vfs_file *vf, uint64 rcvid, uint32 n)
{
  uint32 max_total = n / (uint32)sizeof(struct dirent);
  if(max_total == 0)
    return 0;

  uint32 emitted_total = 0;
  uint32 bytes_written = 0;
  const uint32 stage_cap = (uint32)(sizeof(legacy_dirent_stage) / sizeof(legacy_dirent_stage[0]));

  while(emitted_total < max_total){
    uint32 want = max_total - emitted_total;
    if(want > stage_cap)
      want = stage_cap;

    uint next_off = vf->off;
    int r = fs_readdir(vf->vp, fs_stage, &next_off, STAGE_SZ, want);
    if(r < 0 || !vfile_inode_ok(vf))
      return (bytes_written > 0) ? (int)bytes_written : -1;
    if(r == 0){
      vf->off = next_off;
      break;
    }

    uint32 pos = 0;
    uint32 cnt = 0;
    while(pos + FS_DIRENT_HDR_SIZE <= (uint32)r && cnt < want){
      const struct fs_dirent *fde = (const struct fs_dirent *)(fs_stage + pos);
      if(fde->reclen < FS_DIRENT_HDR_SIZE || pos + fde->reclen > (uint32)r)
        break;
      struct dirent *lde = &legacy_dirent_stage[cnt++];
      memset(lde, 0, sizeof(*lde));
      lde->inum = (ushort)fde->ino;
      if(lde->inum == 0)
        lde->inum = 1;
      uint32 copy_len = fde->namelen < DIRSIZ ? fde->namelen : DIRSIZ;
      if(FS_DIRENT_HDR_SIZE + copy_len > fde->reclen)
        copy_len = fde->reclen - FS_DIRENT_HDR_SIZE;
      memmove(lde->name, fde->name, copy_len);
      pos += fde->reclen;
    }
    if(cnt == 0)
      break;

    uint32 out_bytes = cnt * (uint32)sizeof(struct dirent);
    if(ipc_grant_write(rcvid, 0, bytes_written, legacy_dirent_stage, out_bytes) != EIPC_OK)
      return (bytes_written > 0) ? (int)bytes_written : -1;
    vf->off = next_off;
    emitted_total += cnt;
    bytes_written += out_bytes;
  }
  return (int)bytes_written;
}

static int
handle_getdents(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->readable || vf->type != VF_INODE || vf->vp == 0 || vf->vp->type != T_DIR)
    return -1;
  if(!vfile_inode_ok(vf))
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  uint32 total = 0;
  while(total < (uint32)n){
    uint32 chunk = (uint32)n - total;
    if(chunk > STAGE_SZ)
      chunk = STAGE_SZ;
    if(chunk <= FS_DIRENT_HDR_SIZE)
      break;

    uint next_off = vf->off;
    int r = fs_readdir(vf->vp, fs_stage, &next_off, chunk, 0);
    if(r < 0 || !vfile_inode_ok(vf))
      return (total > 0) ? (int)total : -1;
    if(r == 0){
      vf->off = next_off;
      break;
    }

    if(ipc_grant_write(req->rcvid, 0, total, fs_stage, (uint32)r) != EIPC_OK)
      return (total > 0) ? (int)total : -1;
    vf->off = next_off;
    total += (uint32)r;
  }
  return (int)total;
}

static int
handle_read(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->readable)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  if(vf->type == VF_PIPE){
    struct vfs_pipe *pi = &pipes[vf->pipe_id];
    if(oldest_waiter(WAIT_PIPE_READ, vf->pipe_id) == 0 &&
       pipe_step_read(pi, req->rcvid, (uint32)n)){
      pump_pipe(vf->pipe_id);
      return VFS_DEFERRED;
    }
    if(park_waiter(WAIT_PIPE_READ, req->sender_pid, vf->pipe_id,
                   req->rcvid, (uint32)n, 0) < 0)
      return -1;
    pump_pipe(vf->pipe_id);
    return VFS_DEFERRED;
  }

  if(vf->type == VF_CONSOLE){
    if(!has_console_waiters() && console_step_read(req->rcvid, (uint32)n))
      return VFS_DEFERRED;
    if(park_waiter(WAIT_CONSOLE_READ, req->sender_pid, -1,
                   req->rcvid, (uint32)n, 0) < 0)
      return -1;
    return VFS_DEFERRED;
  }

  if(vf->type == VF_INODE && vf->vp != 0){
    if(!vfile_inode_ok(vf))
      return -1;
    if(vf->vp->type == T_DIR)
      return vfs_read_legacy_dirents(vf, req->rcvid, (uint32)n);

    uint32 total = 0;
    while(total < (uint32)n){
      uint32 chunk = (uint32)n - total;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;

      int r = fs_read(vf->vp, fs_stage, vf->off, chunk);
      if(r < 0 || !vfile_inode_ok(vf))
        return (total > 0) ? (int)total : -1;
      if(r == 0)
        break;

      if(ipc_grant_write(req->rcvid, 0, total, fs_stage, (uint32)r) != EIPC_OK)
        return (total > 0) ? (int)total : -1;
      vf->off += (uint)r;
      total += (uint32)r;
      if((uint32)r < chunk)
        break;
    }
    return (int)total;
  }

  return -1;
}

static int
handle_write(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->writable)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  if(vf->type == VF_PIPE){
    int pid_slot = vf->pipe_id;
    struct vfs_pipe *pi = &pipes[pid_slot];
    uint32 off = 0;
    if(oldest_waiter(WAIT_PIPE_WRITE, pid_slot) == 0){
      for(;;){
        if(pipe_step_write(pi, req->rcvid, (uint32)n, &off)){
          pump_pipe(pid_slot);
          return VFS_DEFERRED;
        }
        uint32 used_before = pi->nwrite - pi->nread;
        int ropen_before = pi->readopen;
        pump_pipe(pid_slot);
        if((pi->nwrite - pi->nread) >= used_before &&
           pi->readopen == ropen_before)
          break;
      }
    }
    if(park_waiter(WAIT_PIPE_WRITE, req->sender_pid, pid_slot,
                   req->rcvid, (uint32)n, off) < 0)
      return (off > 0) ? (int)off : -1;
    pump_pipe(pid_slot);
    return VFS_DEFERRED;
  }

  if(vf->type == VF_CONSOLE){
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, fs_stage, done, chunk) != EIPC_OK)
        return (done > 0) ? (int)done : -1;

      struct ipc_request_msg creq;
      struct ipc_reply_msg cresp;
      struct ipc_grant cgrant;
      memset(&creq, 0, sizeof(creq));
      memset(&cresp, 0, sizeof(cresp));
      creq.tag = CONSOLE_OP_WRITE;
      cgrant.va = (uint64)fs_stage;
      cgrant.len = chunk;
      cgrant.flags = IPC_GRANT_R;

      if(ipc_call_grant(console_cap, &creq, &cresp, &cgrant, 1) != EIPC_OK ||
         cresp.status < 0)
        return (done > 0) ? (int)done : -1;
      done += (uint32)cresp.status;
      if((uint32)cresp.status < chunk)
        break;
    }
    return (int)done;
  }

  if(vf->type == VF_INODE && vf->vp != 0){
    if(!vfile_inode_ok(vf))
      return -1;
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, fs_stage, done, chunk) != EIPC_OK)
        return (done > 0) ? (int)done : -1;
      int w = fs_write(vf->vp, fs_stage, vf->off, chunk);
      if(w > 0){
        vf->off += (uint)w;
        done += (uint32)w;
      }
      if(w != (int)chunk)
        return (done > 0) ? (int)done : -1;
    }
    return (int)done;
  }

  return -1;
}

static int
handle_close(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  int vf_idx = vp->ofile[fd];
  vp->ofile[fd] = -1;
  vfile_close(vf_idx);
  return 0;
}

static int
handle_dup(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  int vf_idx = vp->ofile[fd];
  int new_fd = alloc_fd(vp, vf_idx);
  if(new_fd < 0)
    return -1;

  vfiles[vf_idx].refcnt++;
  return new_fd;
}

static int
handle_fstat(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < sizeof(struct stat))
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if((vf->type != VF_INODE && vf->type != VF_CONSOLE) || vf->vp == 0)
    return -1;
  if(vf->type == VF_INODE && !vfile_inode_ok(vf))
    return -1;

  struct stat st;
  if(fs_stat(vf->vp, &st) < 0){
    if(vf->type != VF_CONSOLE || vp_is_live(vf->vp))
      return -1;
    if(vf->vp->mnt == &mtable[0]){
      struct vnode *r = vfs_root();
      if(r != 0)
        vput(r);
    }
    memset(&st, 0, sizeof(st));
    st.dev = vf->vp->dev;
    st.ino = vf->vp->inum;
    st.type = T_DEVICE;
    st.nlink = 1;
    st.size = 0;
  } else if(vf->type == VF_INODE && !vfile_inode_ok(vf)){
    return -1;
  }
  if(ipc_grant_write(req->rcvid, 0, 0, &st, sizeof(st)) != EIPC_OK)
    return -1;
  return 0;
}

static int
handle_pipe(const struct ipc_request_msg *req)
{
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < 2 * sizeof(int))
    return -1;

  struct vfs_proc *vp = find_or_alloc_proc(req->sender_pid);
  if(vp == 0)
    return -1;

  int pid_slot = alloc_pipe_slot();
  if(pid_slot < 0)
    return -1;

  int rf_idx = alloc_vfile();
  int wf_idx = (rf_idx >= 0) ? alloc_vfile() : -1;
  if(rf_idx < 0 || wf_idx < 0){
    if(rf_idx >= 0) vfiles[rf_idx].refcnt = 0;
    pipes[pid_slot].used = 0;
    return -1;
  }

  vfiles[rf_idx].type = VF_PIPE;
  vfiles[rf_idx].readable = 1;
  vfiles[rf_idx].writable = 0;
  vfiles[rf_idx].pipe_id = (short)pid_slot;

  vfiles[wf_idx].type = VF_PIPE;
  vfiles[wf_idx].readable = 0;
  vfiles[wf_idx].writable = 1;
  vfiles[wf_idx].pipe_id = (short)pid_slot;

  int fd0 = alloc_fd(vp, rf_idx);
  int fd1 = (fd0 >= 0) ? alloc_fd(vp, wf_idx) : -1;
  if(fd0 < 0 || fd1 < 0){
    if(fd0 >= 0) vp->ofile[fd0] = -1;
    vfile_close(rf_idx);
    vfile_close(wf_idx);
    return -1;
  }

  int fds[2] = { fd0, fd1 };
  if(ipc_grant_write(req->rcvid, 0, 0, fds, sizeof(fds)) != EIPC_OK){
    vp->ofile[fd0] = -1;
    vp->ofile[fd1] = -1;
    vfile_close(rf_idx);
    vfile_close(wf_idx);
    return -1;
  }

  return 0;
}

static int
handle_chdir(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vfs_proc *pr = find_or_alloc_proc(req->sender_pid);
  if(pr == 0)
    return -1;

  struct vnode *vn = vfs_namei(req->sender_pid, path);
  if(vn == 0)
    return -1;
  if(vn->type != T_DIR){
    vput(vn);
    return -1;
  }

  if(pr->cwd != 0)
    vput(pr->cwd);
  pr->cwd = vn;
  return 0;
}

static int
handle_mkdir(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vnode *vn = vfs_create_path(req->sender_pid, path, T_DIR, 0, 0, 0);
  if(vn == 0)
    return -1;
  vput(vn);
  return 0;
}

static int
handle_mknod(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  short major = (short)req->data[0];
  short minor = (short)req->data[1];
  struct vnode *vn = vfs_create_path(req->sender_pid, path, T_DEVICE, major, minor, 0);
  if(vn == 0)
    return -1;
  vput(vn);
  return 0;
}

static int
handle_unlink(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;
  return vfs_unlink_path(req->sender_pid, path);
}

static int
handle_link(const struct ipc_request_msg *req)
{
  char oldpath[MAXPATH], newpath[MAXPATH];
  if(extract_path_grant(req, 0, oldpath, MAXPATH) < 0 ||
     extract_path_grant(req, 1, newpath, MAXPATH) < 0)
    return -1;
  return vfs_link_path(req->sender_pid, oldpath, newpath);
}

static int
handle_mount(const struct ipc_request_msg *req)
{
  char fstype[VFS_MAX_FSTYPE], path[MAXPATH];
  if(extract_path_grant(req, 0, fstype, sizeof(fstype)) < 0 ||
     extract_path_grant(req, 1, path, MAXPATH) < 0)
    return -1;
  return vfs_do_mount(req->sender_pid, fstype, path, (int)req->data[0]);
}

static int
handle_umount(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;
  return vfs_do_umount(req->sender_pid, path);
}

// ---- Kernel-only ELF loader handlers (sender_pid == 0 strictly enforced) ----

static int
handle_exec_open(const struct ipc_request_msg *req, uint64 *d0_out)
{
  if(req->sender_pid != 0)
    return -1;

  int pid = (int)req->data[0];
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  int slot = -1;
  for(int i = 0; i < NEXEC_SLOT; i++){
    if(!exec_slots[i].used){
      slot = i;
      break;
    }
  }
  if(slot < 0)
    return -1;

  struct vnode *vn = vfs_namei(pid, path);
  if(vn == 0 || vn->type != T_FILE){
    if(vn != 0)
      vput(vn);
    return -1;
  }

  uint64 gen = ++exec_gen_seq;
  exec_slots[slot].used = 1;
  exec_slots[slot].gen = gen;
  exec_slots[slot].vp = vn;
  *d0_out = gen;
  return slot;
}

static int
handle_exec_read(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int slot = (int)req->data[0];
  uint64 gen = req->data[1];
  uint64 off = req->data[2];
  uint64 n = req->data[3];

  if(slot < 0 || slot >= NEXEC_SLOT ||
     !exec_slots[slot].used || exec_slots[slot].gen != gen ||
     off > 0xffffffffULL || n > STAGE_SZ || off + n < off)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  int r = fs_read(exec_slots[slot].vp, fs_stage, (uint)off, (uint)n);
  if(r < 0)
    return -1;
  if(r > 0 && ipc_grant_write(req->rcvid, 0, 0, fs_stage, (uint32)r) != EIPC_OK)
    return -1;
  return r;
}

static int
handle_exec_close(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int slot = (int)req->data[0];
  uint64 gen = req->data[1];
  if(slot < 0 || slot >= NEXEC_SLOT ||
     !exec_slots[slot].used || exec_slots[slot].gen != gen)
    return -1;

  struct vnode *vn = exec_slots[slot].vp;
  memset(&exec_slots[slot], 0, sizeof(exec_slots[slot]));
  if(vn != 0)
    vput(vn);
  return 0;
}

// ---- Process lifecycle hooks (sender_pid == 0 strictly enforced) ----

static int
handle_hook_fork(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int ppid = (int)req->data[0];
  int cpid = (int)req->data[1];

  struct vfs_proc *child = find_or_alloc_proc(cpid);
  if(child == 0)
    return -1;

  struct vfs_proc *parent = find_proc(ppid);
  if(parent != 0){
    for(int fd = 0; fd < NOFILE; fd++){
      short vf_idx = parent->ofile[fd];
      child->ofile[fd] = vf_idx;
      if(vf_idx >= 0)
        vfiles[vf_idx].refcnt++;
    }
    if(parent->cwd != 0){
      if(child->cwd != 0)
        vput(child->cwd);
      child->cwd = vdup(parent->cwd);
    }
  } else {
    for(int fd = 0; fd < NOFILE; fd++)
      child->ofile[fd] = -1;
    if(child->cwd == 0)
      child->cwd = vfs_root();
  }

  return 0;
}

static int
handle_hook_exit(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int pid = (int)req->data[0];

  int had_console_waiter = 0;
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind != WAIT_NONE && waiters[i].pid == pid){
      if(waiters[i].kind == WAIT_CONSOLE_READ)
        had_console_waiter = 1;
      memset(&waiters[i], 0, sizeof(waiters[i]));
    }
  }

  struct vfs_proc *vp = find_proc(pid);
  if(vp != 0){
    for(int fd = 0; fd < NOFILE; fd++){
      if(vp->ofile[fd] >= 0){
        int vf_idx = vp->ofile[fd];
        vp->ofile[fd] = -1;
        vfile_close(vf_idx);
      }
    }
    if(vp->cwd != 0){
      vput(vp->cwd);
      vp->cwd = 0;
    }
    vp->used = 0;
    vp->pid = 0;
  }

  if(had_console_waiter)
    pump_console_waiters();

  return 0;
}

int
main(int argc, char *argv[])
{
  if(argc < 6)
    exit(1);

  recv_cap = atoi(argv[1]);
  console_cap = atoi(argv[2]);
  fs_caps[FS_NONE] = -1;
  fs_caps[FS_XV6] = atoi(argv[3]);
  fs_caps[FS_EXT2] = atoi(argv[4]);
  fs_caps[FS_FAT32] = atoi(argv[5]);

  // Mount root xv6fs volume (triggers WAL replay and orphan reclamation in xv6fsd)
  // and seed PID 1 (init) working directory at "/".
  if(vfs_mount_root() < 0)
    exit(1);
  if(find_or_alloc_proc(1) == 0)
    exit(1);

  if(proc_hook_register(recv_cap) < 0)
    exit(1);
  if(exec_bind(recv_cap) < 0)
    exit(1);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & VFS_NOTIFY_CONSOLE_RX)
        pump_console_waiters();
      continue;
    }

    int status;
    uint64 d0 = 0;
    switch(req.tag){
    case VFS_OP_PING:
      status = 0;
      break;
    case VFS_OP_OPEN:
      status = handle_open(&req);
      break;
    case VFS_OP_READ:
      status = handle_read(&req);
      break;
    case VFS_OP_WRITE:
      status = handle_write(&req);
      break;
    case VFS_OP_CLOSE:
      status = handle_close(&req);
      break;
    case VFS_OP_DUP:
      status = handle_dup(&req);
      break;
    case VFS_OP_FSTAT:
      status = handle_fstat(&req);
      break;
    case VFS_OP_PIPE:
      status = handle_pipe(&req);
      break;
    case VFS_OP_CHDIR:
      status = handle_chdir(&req);
      break;
    case VFS_OP_MKDIR:
      status = handle_mkdir(&req);
      break;
    case VFS_OP_MKNOD:
      status = handle_mknod(&req);
      break;
    case VFS_OP_UNLINK:
      status = handle_unlink(&req);
      break;
    case VFS_OP_LINK:
      status = handle_link(&req);
      break;
    case VFS_OP_MOUNT:
      status = handle_mount(&req);
      break;
    case VFS_OP_UMOUNT:
      status = handle_umount(&req);
      break;
    case VFS_OP_GETDENTS:
      status = handle_getdents(&req);
      break;
    case EXEC_OP_OPEN:
      status = handle_exec_open(&req, &d0);
      break;
    case EXEC_OP_READ:
      status = handle_exec_read(&req);
      break;
    case EXEC_OP_CLOSE:
      status = handle_exec_close(&req);
      break;
    case PROC_HOOK_FORK:
      status = handle_hook_fork(&req);
      break;
    case PROC_HOOK_EXIT:
      status = handle_hook_exit(&req);
      break;
    default:
      status = EIPC_INVAL;
      break;
    }
    if(status != VFS_DEFERRED)
      reply_status(req.rcvid, status, d0);
  }

  proc_hook_unregister();
  exit(0);
}

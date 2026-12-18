// SPDX-License-Identifier: BSD-2-Clause
//
// VFS vnode cache and backend filesystem RPC client (vfsd -> xv6fsd/ext2d/fat32d).
//

#include "user/vfs_internal.h"

struct vnode vtable[NVNODE];
static uint64 vnode_lru_clock;

int
fs_cap_for(enum fs_type fstype)
{
  if(fstype <= FS_NONE || fstype >= FS_MAX)
    return -1;
  return vfs_fs_caps[fstype];
}

int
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

static void
vnode_evict_inactive(struct vnode *vp, int send_forget)
{
  if(vp == 0 || vp->ref != 0)
    return;

  uint64 nlookup = vp->nlookup;
  int live = send_forget && vp_is_live(vp);
  enum fs_type fstype = vp->mnt ? vp->mnt->fstype : FS_NONE;
  uint inum = vp->inum;

  vp->unhashed = 1;
  vp->valid = 0;
  vp->nocache = 0;
  vp->nlookup = 0;

  if(live && nlookup > 0 && fstype != FS_NONE)
    fs_forget_raw(fstype, inum, nlookup);

  memset(vp, 0, sizeof(*vp));
}

void
vnode_purge_inactive_mount(struct mount *mnt, int send_forget)
{
  if(mnt == 0)
    return;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if(vp->ref == 0 && vp->valid && vp->mnt == mnt)
      vnode_evict_inactive(vp, send_forget);
  }
}

struct vnode *
vget(struct mount *mnt, uint inum)
{
  if(mnt == 0 || mnt->gen == 0)
    return 0;

  struct vnode *empty = 0;
  struct vnode *oldest = 0;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if((vp->ref > 0 || vp->valid) && !vp->unhashed &&
       vp->mnt == mnt && vp->mnt_gen == mnt->gen &&
       vp->dev == mnt->dev && vp->inum == inum){
      vp->ref++;
      return vp;
    }
    if(vp->ref == 0){
      if(!vp->valid){
        if(empty == 0)
          empty = vp;
      } else if(oldest == 0 || vp->lru_seq < oldest->lru_seq){
        oldest = vp;
      }
    }
  }

  if(empty == 0 && oldest != 0){
    vnode_evict_inactive(oldest, 1);
    empty = oldest;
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

struct vnode *
vdup(struct vnode *vp)
{
  if(vp == 0)
    return 0;
  if(vp->ref < 1)
    exit(1);
  vp->ref++;
  return vp;
}

void
vput(struct vnode *vp)
{
  if(vp == 0)
    return;
  if(vp->ref < 1)
    exit(1);

  vp->ref--;
  if(vp->ref > 0)
    return;

  if(!vp->valid || vp->nocache || !vp_is_live(vp)){
    vnode_evict_inactive(vp, 1);
    return;
  }

  vp->lru_seq = ++vnode_lru_clock;

  struct mount *mnt = vp->mnt;
  int inactive_cnt = 0;
  struct vnode *oldest = 0;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *cand = &vtable[i];
    if(cand->ref == 0 && cand->valid && cand->mnt == mnt){
      inactive_cnt++;
      if(oldest == 0 || cand->lru_seq < oldest->lru_seq)
        oldest = cand;
    }
  }
  if(inactive_cnt > VNODE_INACTIVE_PER_MNT && oldest != 0)
    vnode_evict_inactive(oldest, 1);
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

int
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
    if(rc == EIPC_DEAD){
      vnode_purge_inactive_mount(vp->mnt, 0);
      if(is_root_mnt)
        vfs_mark_root_stale();
    }
    return -1;
  }

  if(rep->status == FS_ERR_UNMOUNTED){
    vnode_purge_inactive_mount(vp->mnt, 0);
    if(is_root_mnt)
      vfs_remount_root();
    return FS_ERR_UNMOUNTED;
  }

  if(rep->status < 0)
    return rep->status;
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
fs_call_root_retry_raw(struct vnode *vp, struct ipc_request_msg *req,
                       struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  int st = fs_dispatch(vp, req, rep, g, ngrants);
  if(st == FS_ERR_UNMOUNTED && vp == mtable[0].root &&
     mtable[0].state == MOUNTED){
    memset(rep, 0, sizeof(*rep));
    st = fs_dispatch(vp, req, rep, g, ngrants);
  }
  return st;
}

static int
fs_call_root_retry(struct vnode *vp, struct ipc_request_msg *req,
                   struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  int st = fs_call_root_retry_raw(vp, req, rep, g, ngrants);
  return (st < 0) ? -1 : st;
}

int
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

int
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

int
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

int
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

int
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

struct vnode *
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

  int st = fs_call_root_retry_raw(dp, &req, &rep, &g, 1);
  if(st == FS_ERR_NOMEM){
    vnode_purge_inactive_mount(mnt, 1);
    memset(&rep, 0, sizeof(rep));
    st = fs_call_root_retry_raw(dp, &req, &rep, &g, 1);
  }
  if(st != 0)
    return 0;

  return fs_attach(mnt, (uint)rep.data[0],
                   (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

struct vnode *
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

  int st = fs_call_root_retry_raw(dp, &req, &rep, &g, 1);
  if(st == FS_ERR_NOMEM){
    vnode_purge_inactive_mount(mnt, 1);
    memset(&rep, 0, sizeof(rep));
    st = fs_call_root_retry_raw(dp, &req, &rep, &g, 1);
  }
  if(st != 0)
    return 0;

  return fs_attach(mnt, (uint)rep.data[0],
                   (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

int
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

int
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

int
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
    rvp->nocache = 0;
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

int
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

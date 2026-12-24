// SPDX-License-Identifier: BSD-2-Clause
//
// VFS vnode cache and backend filesystem RPC client (vfsd -> xv6fsd/ext2d/fat32d).
//

#include "user/srv/vfs_internal.h"

struct vnode vtable[NVNODE];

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
         vfs_gen_live(vp->mnt, vp->mnt_gen);
}

static void
fs_forget_raw(enum fs_type fstype, uint64 inum, uint64 nlookup)
{
  int cap = fs_cap_for(fstype);
  if(cap < 0 || nlookup == 0)
    return;
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_FORGET;
  req.data[0] = inum;
  req.data[1] = nlookup;
  if(ipc_call(cap, &req, &rep) == EIPC_DEAD)
    vfs_notify_fs_down(fstype);
}

// ---- Vnode table & lifecycle ----

struct vnode *
vget(struct mount *mnt, uint64 inum)
{
  uint64 gen = vfs_eff_gen(mnt);
  if(mnt == 0 || gen == 0)
    return 0;

  struct vnode *empty = 0;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if(vp->ref > 0 && vp->valid &&
       vp->mnt == mnt && vp->mnt_gen == gen &&
       vp->dev == mnt->dev && vp->inum == inum){
      vp->ref++;
      return vp;
    }
    if(vp->ref == 0 && !vp->valid && empty == 0)
      empty = vp;
  }

  // If vtable[NVNODE] is full, evict idle LRU dentries (skipping any mount
  // currently in transactional recovery) until a vnode slot frees or LRU empties.
  while(empty == 0 && d_evict_one_lru(vfs_recover_skip_mnt())){
    if(!vfs_gen_live(mnt, gen))
      return 0;
    for(int i = 0; i < NVNODE; i++){
      if(vtable[i].ref == 0 && !vtable[i].valid){
        empty = &vtable[i];
        break;
      }
    }
  }
  if(empty == 0)
    return 0;

  memset(empty, 0, sizeof(*empty));
  empty->dev = mnt->dev;
  empty->inum = inum;
  empty->ref = 1;
  empty->mnt = mnt;
  empty->mnt_gen = gen;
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
vput_ext(struct vnode *vp, int send_forget)
{
  if(vp == 0)
    return;
  if(vp->ref < 1)
    exit(1);

  vp->ref--;
  if(vp->ref > 0)
    return;

  uint64 nlookup = vp->nlookup;
  int live = send_forget && vp_is_live(vp);
  enum fs_type fstype = vp->mnt ? vp->mnt->fstype : FS_NONE;
  uint64 inum = vp->inum;

  memset(vp, 0, sizeof(*vp));

  if(live && nlookup > 0 && fstype != FS_NONE)
    fs_forget_raw(fstype, inum, nlookup);
}

void
vput(struct vnode *vp)
{
  vput_ext(vp, 1);
}

struct vnode *
fs_attach(struct mount *mnt, uint64 inum, short type, short major, short minor)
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
vfs_mount_busy_ex(struct mount *mnt, int ignore_aborted)
{
  if(mnt == 0)
    return 0;

  for(int i = 1; i < NMOUNT; i++){
    if(&mtable[i] != mnt && mtable[i].state != MOUNT_FREE &&
       mtable[i].parent_mnt == mnt)
      return 1;
  }

  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].cwd != 0 &&
       procs[i].cwd->d_mnt == mnt &&
       procs[i].cwd->d_mnt_gen == mnt->gen)
      return 1;
  }

  for(int i = 0; i < NFILE; i++){
    if(vfiles[i].refcnt > 0 && vfiles[i].type == VF_INODE &&
       vfiles[i].vp != 0 && vfiles[i].vp->mnt == mnt &&
       vfiles[i].mnt_gen == mnt->gen){
      if(!ignore_aborted || vfiles[i].refcnt > vfs_async_aborted_vf_refs(i))
        return 1;
    }
  }

  for(int i = 0; i < NEXEC_SLOT; i++){
    if(exec_slots[i].used && exec_slots[i].vp != 0 &&
       exec_slots[i].vp->mnt == mnt &&
       exec_slots[i].vp->mnt_gen == mnt->gen)
      return 1;
  }

  if(vfs_async_mount_busy_live(mnt))
    return 1;
  if(!ignore_aborted && vfs_async_mount_has_aborted(mnt))
    return 1;

  return 0;
}

int
vfs_mount_busy(struct mount *mnt)
{
  return vfs_mount_busy_ex(mnt, 0);
}

int
vfs_mount_busy_live(struct mount *mnt)
{
  return vfs_mount_busy_ex(mnt, 1);
}

int
vfs_mount_has_extra_refs(struct mount *mnt)
{
  if(mnt == 0)
    return 0;
  if(mnt->root != 0){
    if(mnt->root->d_ref > 1)
      return 1;
    if(mnt->root->d_vnode != 0 && mnt->root->d_vnode->ref > 1)
      return 1;
  }
  struct vnode *root_vp = (mnt->root != 0) ? mnt->root->d_vnode : 0;
  for(int i = 0; i < NVNODE; i++){
    struct vnode *vp = &vtable[i];
    if(vp->ref > 0 && vp->mnt == mnt && vp->mnt_gen == mnt->gen && vp != root_vp)
      return 1;
  }
  return 0;
}

static int
fs_dispatch(struct vnode *vp, const struct ipc_request_msg *req,
            struct ipc_reply_msg *rep, const struct ipc_grant *g,
            int ngrants)
{
  if(!vp_is_live(vp))
    return -1;
  int cap = fs_cap_for(vp->mnt->fstype);
  if(cap < 0)
    return -1;

  int rc = (ngrants > 0)
    ? ipc_call_grant(cap, req, rep, g, ngrants)
    : ipc_call(cap, req, rep);

  if(rc != EIPC_OK){
    if(rc == EIPC_DEAD)
      vfs_mark_mount_dead(vp->mnt);
    return -1;
  }

  if(rep->status == FS_ERR_UNMOUNTED){
    vfs_mark_mount_dead(vp->mnt);
    return FS_ERR_UNMOUNTED;
  }

  return rep->status;
}

static int
fs_call_vnode(struct vnode *vp, const struct ipc_request_msg *req,
              struct ipc_reply_msg *rep, const struct ipc_grant *g, int ngrants)
{
  int st = fs_dispatch(vp, req, rep, g, ngrants);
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

  int st = fs_dispatch(vp, &req, &rep, &g, 1);
  if(st == FS_ERR_NOSPC && d_shrink_mount(vp->mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(vp, &req, &rep, &g, 1);
  }
  return (st < 0 || (uint)st > n) ? -1 : st;
}

int
fs_readdir(struct vnode *vp, void *dst, uint *off, uint n)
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
  g.va = (uint64)dst;
  g.len = n;
  g.flags = IPC_GRANT_W;

  int st = fs_call_vnode(vp, &req, &rep, &g, 1);
  if(st < 0 || (uint)st > n)
    return -1;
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

  int st = fs_dispatch(vp, &req, &rep, &g, 1);
  if(st == FS_ERR_NOSPC && d_shrink_mount(vp->mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(vp, &req, &rep, &g, 1);
  }
  return (st < 0 || (uint)st > n) ? -1 : st;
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
  if(fs_dispatch(vp, &req, &rep, 0, 0) != 0)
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
fs_lookup_ex(struct vnode *dp, const char *name, int allow_shrink, int *status)
{
  if(status != 0)
    *status = FS_ERR_INVAL;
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

  int st = fs_dispatch(dp, &req, &rep, &g, 1);
  if(st == FS_ERR_NOMEM && allow_shrink && d_shrink_mount(mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(dp, &req, &rep, &g, 1);
  }
  if(st != 0){
    if(status != 0)
      *status = st;
    return 0;
  }

  struct vnode *vp = fs_attach(mnt, rep.data[0],
                               (short)rep.data[1], (short)rep.data[2],
                               (short)rep.data[3]);
  if(status != 0)
    *status = (vp != 0) ? 0 : FS_ERR_NOMEM;
  return vp;
}

struct vnode *
fs_lookup(struct vnode *dp, const char *name)
{
  int st = 0;
  struct vnode *vp = fs_lookup_ex(dp, name, 1, &st);
  (void)st;
  return vp;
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

  int st = fs_dispatch(dp, &req, &rep, &g, 1);
  if((st == FS_ERR_NOMEM || st == FS_ERR_NOSPC) &&
     d_shrink_mount(mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(dp, &req, &rep, &g, 1);
  }
  if(st != 0)
    return 0;

  return fs_attach(mnt, rep.data[0],
                   (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

int
fs_unlink(struct vnode *dp, const char *name)
{
  uint32 nlen = fs_namelen(name);
  if(dp == 0 || dp->mnt == 0 || nlen == 0)
    return -1;
  struct mount *mnt = dp->mnt;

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

  int st = fs_dispatch(dp, &req, &rep, &g, 1);
  if((st == FS_ERR_NOMEM || st == FS_ERR_NOSPC) &&
     d_shrink_mount(mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(dp, &req, &rep, &g, 1);
  }
  return (st == 0) ? 0 : -1;
}

int
fs_link(struct vnode *ip, struct vnode *dp, const char *name)
{
  uint32 nlen = fs_namelen(name);
  if(!vp_is_live(ip) || !vp_is_live(dp) ||
     ip->mnt != dp->mnt || ip->mnt_gen != dp->mnt_gen || nlen == 0)
    return -1;
  struct mount *mnt = dp->mnt;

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

  int st = fs_dispatch(dp, &req, &rep, &g, 1);
  if((st == FS_ERR_NOMEM || st == FS_ERR_NOSPC) &&
     d_shrink_mount(mnt, 1) > 0){
    memset(&rep, 0, sizeof(rep));
    st = fs_dispatch(dp, &req, &rep, &g, 1);
  }
  return (st == 0) ? 0 : -1;
}

int
fs_mount_rpc(struct mount *mnt, struct ipc_reply_msg *rep)
{
  int cap = fs_cap_for(mnt->fstype);
  if(cap < 0 || rep == 0)
    return -1;

  struct ipc_request_msg req;
  memset(&req, 0, sizeof(req));
  memset(rep, 0, sizeof(*rep));
  req.tag = FS_OP_MOUNT;
  req.data[0] = (uint64)mnt->dev;

  return ipc_call(cap, &req, rep);
}

int
fs_mount_volume(struct mount *mnt)
{
  if(mnt->root != 0)
    return -1;

  struct ipc_reply_msg rep;
  if(fs_mount_rpc(mnt, &rep) != EIPC_OK || rep.status != 0)
    return -1;

  struct vnode *rvp = fs_attach(mnt, rep.data[0],
                                (short)rep.data[1], (short)rep.data[2],
                                (short)rep.data[3]);
  if(rvp == 0){
    (void)fs_unmount_volume(mnt);
    return -1;
  }

  mnt->root = d_alloc_root(mnt, rvp);
  vput(rvp);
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

int
fs_fsck_volume(enum fs_type fstype, uint dev)
{
  int cap = fs_cap_for(fstype);
  if(cap < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_FSCK;
  req.data[0] = (uint64)dev;
  int rc = ipc_call(cap, &req, &rep);
  if(rc != EIPC_OK || rep.status < 0)
    return -1;
  return rep.status;
}

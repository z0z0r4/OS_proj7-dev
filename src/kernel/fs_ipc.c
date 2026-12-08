// SPDX-License-Identifier: BSD-2-Clause
//
// Generic kernel-side VFS IPC client adapter (fs_ipc.c).
// Implements struct fs_ops and struct vnode_ops by forwarding requests to
// user-space filesystem daemons (xv6fsd, and later ext2d / fat32d) over
// kernel/fs_abi.h with exact nlookup reference tracking.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "vfs.h"
#include "ipc.h"
#include "fs_abi.h"

#define FS_IPC_NBACKENDS 4

struct fs_ipc_backend {
  struct ipc_endpoint *ep;
  uint64 ep_gen;
  uint64 badge;
  int ready;
};

struct fs_ipc_node {
  int used;
  uint64 nlookup;
};

static struct {
  struct spinlock lock;
  struct fs_ipc_backend backends[FS_IPC_NBACKENDS];
} fs_ipc_table;

static struct {
  struct spinlock lock;
  struct fs_ipc_node nodes[NINODE];
} fs_ipc_ntable;

static struct vnode_ops fs_ipc_vnode_ops;
static struct fs_ops fs_ipc_fs_ops;

void
fs_ipc_init(void)
{
  initlock(&fs_ipc_table.lock, "fs_ipc");
  memset(fs_ipc_table.backends, 0, sizeof(fs_ipc_table.backends));
  initlock(&fs_ipc_ntable.lock, "fs_ipc_node");
  memset(fs_ipc_ntable.nodes, 0, sizeof(fs_ipc_ntable.nodes));
}

int
fs_ipc_bind(int fstype, struct ipc_endpoint *ep,
            uint64 ep_gen, uint64 badge)
{
  if(fstype <= FS_NONE || fstype >= FS_IPC_NBACKENDS || ep == 0)
    return -1;

  acquire(&fs_ipc_table.lock);
  struct fs_ipc_backend *be = &fs_ipc_table.backends[fstype];
  if(be->ready){
    release(&fs_ipc_table.lock);
    return -1;
  }
  if(ipc_ep_retain_send(ep, ep_gen) != EIPC_OK){
    release(&fs_ipc_table.lock);
    return -1;
  }
  be->ep = ep;
  be->ep_gen = ep_gen;
  be->badge = badge;
  be->ready = 1;
  release(&fs_ipc_table.lock);
  return 0;
}

static int
fs_ipc_get_backend(enum fs_type fstype, struct fs_ipc_backend *out)
{
  if(fstype <= FS_NONE || (int)fstype >= FS_IPC_NBACKENDS)
    return -1;

  acquire(&fs_ipc_table.lock);
  struct fs_ipc_backend *be = &fs_ipc_table.backends[fstype];
  if(!be->ready){
    release(&fs_ipc_table.lock);
    return -1;
  }
  *out = *be;
  release(&fs_ipc_table.lock);
  return 0;
}

static struct fs_ipc_node *
fs_ipc_node_alloc(void)
{
  acquire(&fs_ipc_ntable.lock);
  for(int i = 0; i < NINODE; i++){
    if(!fs_ipc_ntable.nodes[i].used){
      fs_ipc_ntable.nodes[i].used = 1;
      fs_ipc_ntable.nodes[i].nlookup = 0;
      release(&fs_ipc_ntable.lock);
      return &fs_ipc_ntable.nodes[i];
    }
  }
  release(&fs_ipc_ntable.lock);
  return 0;
}

static void
fs_ipc_node_free(struct fs_ipc_node *fn)
{
  if(fn == 0)
    return;
  acquire(&fs_ipc_ntable.lock);
  fn->used = 0;
  fn->nlookup = 0;
  release(&fs_ipc_ntable.lock);
}

static uint32
fs_ipc_namelen(const char *name)
{
  if(name == 0)
    return 0;
  uint32 n = 0;
  while(n < DIRSIZ && name[n] != '\0')
    n++;
  return n;
}

static void
fs_ipc_forget_raw(const struct fs_ipc_backend *be, uint inum, uint64 nlookup)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_FORGET;
  req.data[0] = (uint64)inum;
  req.data[1] = nlookup;
  ipc_kcall(be->ep, be->ep_gen, be->badge, &req, &rep);
}

static struct vnode *
fs_ipc_attach(struct mount *mnt, const struct fs_ipc_backend *be,
              uint inum, short type, short major, short minor)
{
  struct vnode *vp = vget(mnt, inum);
  if(vp == 0){
    fs_ipc_forget_raw(be, inum, 1);
    return 0;
  }

  vlock(vp);
  if(vp->valid){
    struct fs_ipc_node *fn = (struct fs_ipc_node *)vp->fs_private;
    fn->nlookup++;
    vunlock(vp);
    return vp;
  }

  struct fs_ipc_node *fn = fs_ipc_node_alloc();
  if(fn == 0){
    vunlock(vp);
    vput(vp);
    fs_ipc_forget_raw(be, inum, 1);
    return 0;
  }

  vp->type = type;
  vp->major = major;
  vp->minor = minor;
  fn->nlookup = 1;
  vp->fs_private = fn;
  __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
  vunlock(vp);
  return vp;
}

// ---- vnode_ops implementations ----

static int
fs_ipc_read(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  if(n == 0)
    return 0;
  struct fs_ipc_backend be;
  if(vp == 0 || vp->mnt == 0 || fs_ipc_get_backend(vp->mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_READ;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)off;
  req.data[2] = (uint64)n;

  int rc;
  if(user_dst)
    rc = ipc_kcall_ugrant(be.ep, be.ep_gen, be.badge, &req, &rep, dst, n, IPC_GRANT_W);
  else
    rc = ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep, (void *)dst, n, IPC_GRANT_W);
  return (rc == EIPC_OK) ? rep.status : -1;
}

static int
fs_ipc_readdir(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  if(off == 0)
    return -1;
  if(n == 0)
    return 0;
  struct fs_ipc_backend be;
  if(vp == 0 || vp->mnt == 0 || fs_ipc_get_backend(vp->mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_READDIR;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)*off;
  req.data[2] = (uint64)n;

  int rc;
  if(user_dst)
    rc = ipc_kcall_ugrant(be.ep, be.ep_gen, be.badge, &req, &rep, dst, n, IPC_GRANT_W);
  else
    rc = ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep, (void *)dst, n, IPC_GRANT_W);
  if(rc != EIPC_OK)
    return -1;
  if(rep.status > 0)
    *off = (uint)rep.data[0];
  return rep.status;
}

static int
fs_ipc_write(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  if(n == 0)
    return 0;
  struct fs_ipc_backend be;
  if(vp == 0 || vp->mnt == 0 || fs_ipc_get_backend(vp->mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_WRITE;
  req.data[0] = (uint64)vp->inum;
  req.data[1] = (uint64)off;
  req.data[2] = (uint64)n;

  int rc;
  if(user_src)
    rc = ipc_kcall_ugrant(be.ep, be.ep_gen, be.badge, &req, &rep, src, n, IPC_GRANT_R);
  else
    rc = ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep, (void *)src, n, IPC_GRANT_R);
  return (rc == EIPC_OK) ? rep.status : -1;
}

static void
fs_ipc_stat(struct vnode *vp, struct stat *st)
{
  if(st == 0)
    return;
  memset(st, 0, sizeof(*st));
  if(vp == 0 || vp->mnt == 0)
    return;
  st->dev = vp->dev;
  st->ino = vp->inum;
  st->type = vp->type;

  struct fs_ipc_backend be;
  if(fs_ipc_get_backend(vp->mnt->fstype, &be) < 0)
    return;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_STAT;
  req.data[0] = (uint64)vp->inum;
  if(ipc_kcall(be.ep, be.ep_gen, be.badge, &req, &rep) == EIPC_OK &&
     rep.status == 0){
    st->type = (short)rep.data[0];
    st->nlink = (short)rep.data[1];
    st->size = rep.data[2];
  }
}

static void
fs_ipc_trunc(struct vnode *vp)
{
  struct fs_ipc_backend be;
  if(vp == 0 || vp->mnt == 0 || fs_ipc_get_backend(vp->mnt->fstype, &be) < 0)
    return;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_TRUNC;
  req.data[0] = (uint64)vp->inum;
  ipc_kcall(be.ep, be.ep_gen, be.badge, &req, &rep);
}

static struct vnode *
fs_ipc_lookup(struct vnode *dp, char *name)
{
  uint32 nlen = fs_ipc_namelen(name);
  struct fs_ipc_backend be;
  if(dp == 0 || dp->mnt == 0 || nlen == 0 ||
     fs_ipc_get_backend(dp->mnt->fstype, &be) < 0)
    return 0;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_LOOKUP;
  req.data[0] = (uint64)dp->inum;

  if(ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep,
                     name, nlen, IPC_GRANT_R) != EIPC_OK || rep.status != 0)
    return 0;

  return fs_ipc_attach(dp->mnt, &be, (uint)rep.data[0],
                       (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

static struct vnode *
fs_ipc_create(struct vnode *dp, char *name, short type, short major, short minor,
              int open_existing)
{
  uint32 nlen = fs_ipc_namelen(name);
  struct fs_ipc_backend be;
  if(dp == 0 || dp->mnt == 0 || nlen == 0 ||
     fs_ipc_get_backend(dp->mnt->fstype, &be) < 0)
    return 0;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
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

  if(ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep,
                     name, nlen, IPC_GRANT_R) != EIPC_OK || rep.status != 0)
    return 0;

  return fs_ipc_attach(dp->mnt, &be, (uint)rep.data[0],
                       (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
}

static int
fs_ipc_unlink(struct vnode *dp, char *name)
{
  uint32 nlen = fs_ipc_namelen(name);
  struct fs_ipc_backend be;
  if(dp == 0 || dp->mnt == 0 || nlen == 0 ||
     fs_ipc_get_backend(dp->mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_UNLINK;
  req.data[0] = (uint64)dp->inum;

  if(ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep,
                     name, nlen, IPC_GRANT_R) != EIPC_OK)
    return -1;
  return rep.status;
}

static int
fs_ipc_link(struct vnode *ip, struct vnode *dp, char *name)
{
  uint32 nlen = fs_ipc_namelen(name);
  struct fs_ipc_backend be;
  if(ip == 0 || dp == 0 || dp->mnt == 0 || nlen == 0 ||
     fs_ipc_get_backend(dp->mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_LINK;
  req.data[0] = (uint64)ip->inum;
  req.data[1] = (uint64)dp->inum;

  if(ipc_kcall_grant(be.ep, be.ep_gen, be.badge, &req, &rep,
                     name, nlen, IPC_GRANT_R) != EIPC_OK)
    return -1;
  return rep.status;
}

static void
fs_ipc_evict(struct vnode *vp)
{
  if(vp == 0)
    return;
  struct fs_ipc_node *fn = (struct fs_ipc_node *)vp->fs_private;
  if(fn == 0)
    return;

  uint64 nlookup = fn->nlookup;
  vp->fs_private = 0;
  fs_ipc_node_free(fn);

  struct fs_ipc_backend be;
  if(nlookup > 0 && vp->mnt != 0 &&
     fs_ipc_get_backend(vp->mnt->fstype, &be) == 0)
    fs_ipc_forget_raw(&be, vp->inum, nlookup);
}

// ---- fs_ops implementations ----

static int
fs_ipc_mount(struct mount *mnt)
{
  if(mnt == 0)
    return -1;

  struct fs_ipc_backend be;
  if(fs_ipc_get_backend(mnt->fstype, &be) < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_MOUNT;
  req.data[0] = (uint64)mnt->dev;

  if(ipc_kcall(be.ep, be.ep_gen, be.badge, &req, &rep) != EIPC_OK ||
     rep.status != 0)
    return -1;

  mnt->vops = &fs_ipc_vnode_ops;
  mnt->root = fs_ipc_attach(mnt, &be, (uint)rep.data[0],
                            (short)rep.data[1], (short)rep.data[2], (short)rep.data[3]);
  if(mnt->root == 0)
    return -1;
  return 0;
}

static void
fs_ipc_unmount(struct mount *mnt)
{
  if(mnt == 0)
    return;

  struct fs_ipc_backend be;
  if(fs_ipc_get_backend(mnt->fstype, &be) < 0)
    return;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_UNMOUNT;
  ipc_kcall(be.ep, be.ep_gen, be.badge, &req, &rep);
}

static struct vnode_ops fs_ipc_vnode_ops = {
  .read    = fs_ipc_read,
  .readdir = fs_ipc_readdir,
  .write   = fs_ipc_write,
  .stat    = fs_ipc_stat,
  .trunc   = fs_ipc_trunc,
  .lookup  = fs_ipc_lookup,
  .create  = fs_ipc_create,
  .unlink  = fs_ipc_unlink,
  .link    = fs_ipc_link,
  .evict   = fs_ipc_evict,
};

static struct fs_ops fs_ipc_fs_ops = {
  .mount   = fs_ipc_mount,
  .unmount = fs_ipc_unmount,
};

struct fs_ops *
fs_ipc_get_fs_ops(void)
{
  return &fs_ipc_fs_ops;
}

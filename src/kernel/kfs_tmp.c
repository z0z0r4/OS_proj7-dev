// SPDX-License-Identifier: BSD-2-Clause
//
// Temporary raw-vnode kernel bridge for user-space vfsd.
// Isolates all remaining in-kernel disk/vnode calls behind a single
// vfsd-only syscall so kernel FD/ofile[] is completely eliminated without
// prematurely rewriting disk filesystems in user space.

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "buf.h"
#include "vfs.h"
#include "fcntl.h"
#include "blk_abi.h"
#include "kfs_tmp.h"

extern struct proc *initproc;

static struct {
  struct spinlock lock;
  struct vnode *vps[NFILE];
  int owner_pid;
} kfs_table;

static struct {
  struct spinlock lock;
  struct ipc_endpoint *ep;
  uint64 ep_gen;
  uint64 badge;
  int ready;
} kblk_bridge;

void
kfs_tmp_init(void)
{
  initlock(&kfs_table.lock, "kfs_tmp");
  memset(kfs_table.vps, 0, sizeof(kfs_table.vps));
  kfs_table.owner_pid = 0;

  initlock(&kblk_bridge.lock, "kblk_tmp");
  kblk_bridge.ep = 0;
  kblk_bridge.ep_gen = 0;
  kblk_bridge.badge = 0;
  kblk_bridge.ready = 0;
}

static int
do_kfs_bind_blk(int cap)
{
  struct proc *self = myproc();
  if(self != initproc)
    return -1;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 badge = 0;
  if(ipc_cap_resolve(self, cap, CAP_W, &ep, &ep_gen, &badge) != EIPC_OK)
    return -1;

  acquire(&kblk_bridge.lock);
  if(kblk_bridge.ready){
    release(&kblk_bridge.lock);
    return -1;
  }
  if(ipc_ep_retain_send(ep, ep_gen) != EIPC_OK){
    release(&kblk_bridge.lock);
    return -1;
  }
  kblk_bridge.ep = ep;
  kblk_bridge.ep_gen = ep_gen;
  kblk_bridge.badge = badge;
  kblk_bridge.ready = 1;
  release(&kblk_bridge.lock);
  return 0;
}

static int
do_kfs_bind_fs(int fstype, int cap)
{
  _Static_assert(KFS_FS_XV6 == FS_XV6, "KFS_FS_XV6 mismatch");
  _Static_assert(KFS_FS_EXT2 == FS_EXT2, "KFS_FS_EXT2 mismatch");
  _Static_assert(KFS_FS_FAT32 == FS_FAT32, "KFS_FS_FAT32 mismatch");

  struct proc *self = myproc();
  if(self != initproc)
    return -1;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 badge = 0;
  if(ipc_cap_resolve(self, cap, CAP_W, &ep, &ep_gen, &badge) != EIPC_OK)
    return -1;

  if(fs_ipc_bind(fstype, ep, ep_gen, badge) < 0)
    return -1;

  if(fstype == KFS_FS_XV6){
    // Mount the root xv6fs volume (superblock, WAL recovery, orphan reclaim)
    // via user-space xv6fsd, and bind init's cwd.
    if(vfs_mount_root() < 0)
      panic("do_kfs_bind_fs: vfs_mount_root");
    self->cwd = vfs_root();
    if(self->cwd == 0)
      panic("do_kfs_bind_fs: vfs_root");
  }
  return 0;
}

void
kfs_blk_rw(struct buf *b, int write)
{
  uint64 blockno = b->blockno;

  if(b->dev == ROOTDEV){
    if(blockno >= FSSIZE)
      panic("kfs_blk_rw: rootdev out of range");
  } else if(b->dev == EXT2DEV){
    if(blockno >= EXT2SIZE)
      panic("kfs_blk_rw: ext2dev out of range");
    blockno += FSSIZE;
  } else if(b->dev == FAT32DEV){
    blockno += FAT32START;
  } else {
    panic("kfs_blk_rw: invalid dev");
  }

  acquire(&kblk_bridge.lock);
  if(!kblk_bridge.ready){
    release(&kblk_bridge.lock);
    panic("kfs_blk_rw: virtio_diskd not bound");
  }
  struct ipc_endpoint *ep = kblk_bridge.ep;
  uint64 ep_gen = kblk_bridge.ep_gen;
  uint64 badge = kblk_bridge.badge;
  release(&kblk_bridge.lock);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = write ? BLK_OP_WRITE : BLK_OP_READ;
  req.data[0] = blockno;
  req.data[1] = 1;

  uint16 gflags = write ? IPC_GRANT_R : IPC_GRANT_W;
  int rc = ipc_kcall_grant(ep, ep_gen, badge, &req, &resp, b->data, BSIZE, gflags);
  if(rc != EIPC_OK || resp.status != BSIZE)
    panic("kfs_blk_rw: block ipc failed");
}

static int
kfs_slot_alloc(struct vnode *vp)
{
  acquire(&kfs_table.lock);
  for(int i = 0; i < NFILE; i++){
    if(kfs_table.vps[i] == 0){
      kfs_table.vps[i] = vp;
      release(&kfs_table.lock);
      return i;
    }
  }
  release(&kfs_table.lock);
  return -1;
}

static struct vnode *
kfs_slot_get(int slot)
{
  if(slot < 0 || slot >= NFILE)
    return 0;
  acquire(&kfs_table.lock);
  struct vnode *vp = kfs_table.vps[slot];
  release(&kfs_table.lock);
  return vp;
}

static int
do_kfs_open(int caller_pid, uint64 upath, int omode, uint64 uinfo)
{
  char path[MAXPATH];
  struct proc *self = myproc();
  if(fetchstr(upath, path, MAXPATH) < 0)
    return -1;

  struct vnode *caller_cwd = 0;
  if(path[0] != '/'){
    caller_cwd = proc_dup_cwd(caller_pid);
    if(caller_cwd == 0)
      return -1;
  }

  struct vnode *saved_cwd = self->cwd;
  if(caller_cwd != 0)
    self->cwd = caller_cwd;

  struct vnode *vp = 0;
  if(omode & O_CREATE){
    vp = vfs_create_path(path, T_FILE, 0, 0, 1);
  } else {
    vp = vfs_namei(path);
    if(vp != 0 && vp->type == T_DIR && omode != O_RDONLY){
      vput(vp);
      vp = 0;
    }
  }

  self->cwd = saved_cwd;
  if(caller_cwd)
    vput(caller_cwd);

  if(vp == 0)
    return -1;

  if(vp->type == T_DEVICE && (vp->major < 0 || vp->major >= NDEV)){
    vput(vp);
    return -1;
  }

  int kslot = kfs_slot_alloc(vp);
  if(kslot < 0){
    vput(vp);
    return -1;
  }

  if((omode & O_TRUNC) && vp->type == T_FILE)
    vfs_trunc(vp);

  struct kfs_open_info info;
  info.kslot = kslot;
  info.type = vp->type;
  info.major = vp->major;

  if(copyout(self->pagetable, uinfo, (char *)&info, sizeof(info)) < 0){
    acquire(&kfs_table.lock);
    kfs_table.vps[kslot] = 0;
    release(&kfs_table.lock);
    vput(vp);
    return -1;
  }
  return 0;
}

static int
do_kfs_readi(int kslot, uint64 ubuf, uint64 uoff_ptr, int n)
{
  if(n < 0)
    return -1;
  struct vnode *vp = kfs_slot_get(kslot);
  if(vp == 0)
    return -1;

  struct proc *self = myproc();
  uint off = 0;
  if(copyin(self->pagetable, (char *)&off, uoff_ptr, sizeof(off)) < 0)
    return -1;

  int r = 0;
  if(vp->type == T_DIR){
    r = vfs_readdir(vp, 1, ubuf, &off, (uint)n);
  } else if((r = vfs_read(vp, 1, ubuf, off, (uint)n)) > 0){
    off += (uint)r;
  }

  if(r > 0){
    if(copyout(self->pagetable, uoff_ptr, (char *)&off, sizeof(off)) < 0)
      return -1;
  }
  return r;
}

static int
do_kfs_writei(int kslot, uint64 ubuf, uint64 uoff_ptr, int n)
{
  if(n < 0)
    return -1;
  struct vnode *vp = kfs_slot_get(kslot);
  if(vp == 0)
    return -1;

  struct proc *self = myproc();
  uint off = 0;
  if(copyin(self->pagetable, (char *)&off, uoff_ptr, sizeof(off)) < 0)
    return -1;

  int r = vfs_write(vp, 1, ubuf, off, (uint)n);
  if(r > 0){
    off += (uint)r;
    if(copyout(self->pagetable, uoff_ptr, (char *)&off, sizeof(off)) < 0)
      return -1;
  }
  return (r == n) ? n : -1;
}

static int
do_kfs_stati(int kslot, uint64 ust)
{
  struct vnode *vp = kfs_slot_get(kslot);
  if(vp == 0)
    return -1;

  struct stat st;
  vfs_stat(vp, &st);

  if(copyout(myproc()->pagetable, ust, (char *)&st, sizeof(st)) < 0)
    return -1;
  return 0;
}

static int
do_kfs_iput(int kslot)
{
  if(kslot < 0 || kslot >= NFILE)
    return -1;

  acquire(&kfs_table.lock);
  struct vnode *vp = kfs_table.vps[kslot];
  kfs_table.vps[kslot] = 0;
  release(&kfs_table.lock);

  if(vp == 0)
    return -1;

  vput(vp);
  return 0;
}

uint64
sys_kfs_cmd(void)
{
  struct proc *self = myproc();
  int op;
  uint64 a1, a2, a3, a4;
  argint(0, &op);
  argaddr(1, &a1);
  argaddr(2, &a2);
  argaddr(3, &a3);
  argaddr(4, &a4);

  if(op == KFS_BIND_BLK)
    return (uint64)do_kfs_bind_blk((int)a1);

  if(op == KFS_BIND_FS)
    return (uint64)do_kfs_bind_fs((int)a1, (int)a2);

  if(op == KFS_BIND){
    if(!(self->flags & PFLAG_SERVICE))
      return (uint64)-1;
    acquire(&kfs_table.lock);
    if(kfs_table.owner_pid != 0 && kfs_table.owner_pid != self->pid){
      release(&kfs_table.lock);
      return (uint64)-1;
    }
    kfs_table.owner_pid = self->pid;
    release(&kfs_table.lock);
    return 0;
  }

  acquire(&kfs_table.lock);
  int allowed = (kfs_table.owner_pid > 0 && self->pid == kfs_table.owner_pid);
  release(&kfs_table.lock);
  if(!allowed)
    return (uint64)-1;

  switch(op){
  case KFS_OPEN:
    return (uint64)do_kfs_open((int)a1, a2, (int)a3, a4);
  case KFS_READI:
    return (uint64)do_kfs_readi((int)a1, a2, a3, (int)a4);
  case KFS_WRITEI:
    return (uint64)do_kfs_writei((int)a1, a2, a3, (int)a4);
  case KFS_STATI:
    return (uint64)do_kfs_stati((int)a1, a2);
  case KFS_IPUT:
    return (uint64)do_kfs_iput((int)a1);
  default:
    return (uint64)-1;
  }
}

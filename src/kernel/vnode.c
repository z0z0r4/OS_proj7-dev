// SPDX-License-Identifier: BSD-2-Clause
//
// Common VFS vnode cache and lifecycle management.
// Filesystem-specific node fields live exclusively inside each backend's
// private node pool (attached via vp->fs_private).

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "vfs.h"

static struct {
  struct spinlock lock;
  struct vnode vnodes[NINODE];
} vtable;

void
vinit(void)
{
  initlock(&vtable.lock, "vtable");
  for(int i = 0; i < NINODE; i++)
    initsleeplock(&vtable.vnodes[i].lock, "vnode");
}

// Find or allocate an in-memory vnode for (mnt, inum).
// Returns an unlocked referenced vnode, or 0 if the vnode table is full.
struct vnode *
vget(struct mount *mnt, uint inum)
{
  struct vnode *vp, *empty;

  if(mnt == 0)
    return 0;

  acquire(&vtable.lock);

  empty = 0;
  for(vp = &vtable.vnodes[0]; vp < &vtable.vnodes[NINODE]; vp++){
    if(vp->ref > 0 && !vp->unhashed &&
       vp->mnt == mnt && vp->dev == mnt->dev && vp->inum == inum){
      vp->ref++;
      release(&vtable.lock);
      return vp;
    }
    if(empty == 0 && vp->ref == 0)
      empty = vp;
  }

  if(empty == 0){
    release(&vtable.lock);
    return 0;
  }

  vp = empty;
  vp->dev = mnt->dev;
  vp->inum = inum;
  vp->ref = 1;
  vp->unhashed = 0;
  vp->valid = 0;
  vp->mnt = mnt;
  vp->ops = mnt->vops;
  vp->type = 0;
  vp->major = 0;
  vp->minor = 0;
  vp->fs_private = 0;
  release(&vtable.lock);

  return vp;
}

// Increment reference count for vp.
struct vnode *
vdup(struct vnode *vp)
{
  if(vp == 0)
    return 0;
  acquire(&vtable.lock);
  if(vp->ref < 1)
    panic("vdup");
  vp->ref++;
  release(&vtable.lock);
  return vp;
}

// Acquire the vnode's sleeplock.
void
vlock(struct vnode *vp)
{
  if(vp == 0 || vp->ref < 1)
    panic("vlock");
  acquiresleep(&vp->lock);
}

// Release the vnode's sleeplock.
void
vunlock(struct vnode *vp)
{
  if(vp == 0 || !holdingsleep(&vp->lock) || vp->ref < 1)
    panic("vunlock");
  releasesleep(&vp->lock);
}

// Detach a vnode from future vget() lookups while keeping existing open
// references valid until they call vput().
void
vunhash(struct vnode *vp)
{
  if(vp == 0)
    return;
  acquire(&vtable.lock);
  vp->unhashed = 1;
  release(&vtable.lock);
}

// Drop a reference to an in-memory vnode.
// When the last reference is released, hide the slot from concurrent lookups
// and invoke ops->evict(vp) so the backend can reclaim unlinked on-disk
// resources and release its private node slot.
void
vput(struct vnode *vp)
{
  if(vp == 0)
    return;

  acquire(&vtable.lock);
  if(vp->ref < 1)
    panic("vput");

  if(vp->ref == 1){
    // Hide from future vget() before dropping vtable.lock, while keeping
    // ref == 1 so the slot cannot be recycled and vfs_mount_busy() still
    // sees this mount as active until evict() finishes.
    vp->unhashed = 1;
    __atomic_store_n(&vp->valid, 0, __ATOMIC_RELEASE);
    release(&vtable.lock);

    if(vp->ops && vp->ops->evict)
      vp->ops->evict(vp);

    acquire(&vtable.lock);
    vp->fs_private = 0;
    vp->mnt = 0;
    vp->ops = 0;
    vp->type = 0;
    vp->major = 0;
    vp->minor = 0;
    vp->unhashed = 0;
  }

  vp->ref--;
  release(&vtable.lock);
}

// Common idiom: unlock, then put.
void
vunlockput(struct vnode *vp)
{
  vunlock(vp);
  vput(vp);
}

// Return non-zero if mnt has active vnode references other than mnt->root.
int
vfs_mount_busy(struct mount *mnt)
{
  struct vnode *vp;
  int refs;

  acquire(&vtable.lock);
  for(vp = &vtable.vnodes[0]; vp < &vtable.vnodes[NINODE]; vp++){
    if(vp->ref == 0 || vp->mnt != mnt)
      continue;
    refs = vp->ref - (vp == mnt->root);
    if(refs > 0){
      release(&vtable.lock);
      return 1;
    }
  }
  release(&vtable.lock);
  return 0;
}

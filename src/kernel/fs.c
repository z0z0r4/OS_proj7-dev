// SPDX-License-Identifier: BSD-2-Clause
//
// Pure xv6fs filesystem backend.
// Owns its superblock, block allocator, WAL transactions (log.c), and
// private xv6_inode pool (with exact NDIRECT+1 block pointers).
// Zero knowledge of other filesystems, mount tables, or VFS path walks.

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "vfs.h"

#define min(a, b) ((a) < (b) ? (a) : (b))

// xv6fs-private in-memory inode state attached via vp->fs_private.
struct xv6_inode {
  int used;
  short nlink;
  uint size;
  uint addrs[NDIRECT + 1];   // 12 direct + 1 single-indirect
};

static struct {
  struct spinlock lock;
  struct xv6_inode inodes[NINODE];
} xv6_itable;

static struct superblock sb;
static struct vnode_ops xv6_vnode_ops;
static struct fs_ops xv6_fs_ops;

static inline struct xv6_inode *
xv6_priv(struct vnode *vp)
{
  return (struct xv6_inode *)vp->fs_private;
}

static struct xv6_inode *
xv6_inode_alloc(void)
{
  acquire(&xv6_itable.lock);
  for(int i = 0; i < NINODE; i++){
    if(!xv6_itable.inodes[i].used){
      memset(&xv6_itable.inodes[i], 0, sizeof(xv6_itable.inodes[i]));
      xv6_itable.inodes[i].used = 1;
      release(&xv6_itable.lock);
      return &xv6_itable.inodes[i];
    }
  }
  release(&xv6_itable.lock);
  return 0;
}

static void
xv6_inode_free(struct xv6_inode *xi)
{
  if(xi == 0)
    return;
  acquire(&xv6_itable.lock);
  memset(xi, 0, sizeof(*xi));
  release(&xv6_itable.lock);
}

static void
readsb(int dev, struct superblock *sbp)
{
  struct buf *bp;

  bp = bread(dev, 1);
  memmove(sbp, bp->data, sizeof(*sbp));
  brelse(bp);
}

// Zero a block.
static void
bzero(int dev, int bno)
{
  struct buf *bp;

  bp = bread(dev, bno);
  memset(bp->data, 0, BSIZE);
  log_write(bp);
  brelse(bp);
}

// Allocate a zeroed disk block. Returns 0 if out of disk space.
static uint
balloc(uint dev)
{
  int b, bi, m;
  struct buf *bp;

  for(b = 0; b < sb.size; b += BPB){
    bp = bread(dev, BBLOCK(b, sb));
    for(bi = 0; bi < BPB && b + bi < sb.size; bi++){
      m = 1 << (bi % 8);
      if((bp->data[bi / 8] & m) == 0){
        bp->data[bi / 8] |= m;
        log_write(bp);
        brelse(bp);
        bzero(dev, b + bi);
        return b + bi;
      }
    }
    brelse(bp);
  }
  printf("balloc: out of blocks\n");
  return 0;
}

// Free a disk block.
static void
bfree(int dev, uint b)
{
  struct buf *bp;
  int bi, m;

  bp = bread(dev, BBLOCK(b, sb));
  bi = b % BPB;
  m = 1 << (bi % 8);
  if((bp->data[bi / 8] & m) == 0)
    panic("freeing free block");
  bp->data[bi / 8] &= ~m;
  log_write(bp);
  brelse(bp);
}

// Write modified in-memory inode back to disk. Caller holds vlock(vp) & begin_op().
static void
xv6_iupdate_locked(struct vnode *vp)
{
  struct xv6_inode *xi = xv6_priv(vp);
  struct buf *bp;
  struct dinode *dip;

  bp = bread(vp->dev, IBLOCK(vp->inum, sb));
  dip = (struct dinode *)bp->data + vp->inum % IPB;
  dip->type = vp->type;
  dip->major = vp->major;
  dip->minor = vp->minor;
  dip->nlink = xi->nlink;
  dip->size = xi->size;
  memmove(dip->addrs, xi->addrs, sizeof(dip->addrs));
  log_write(bp);
  brelse(bp);
}

// Look up or load an xv6fs vnode for (mnt, inum).
// Returns an unlocked referenced vnode with valid == 1, or 0 on error.
static struct vnode *
xv6_vget(struct mount *mnt, uint inum)
{
  struct vnode *vp;
  struct xv6_inode *xi;
  struct buf *bp;
  struct dinode *dip;

  if(inum == 0 || inum >= sb.ninodes)
    return 0;

  vp = vget(mnt, inum);
  if(vp == 0)
    return 0;

  if(__atomic_load_n(&vp->valid, __ATOMIC_ACQUIRE))
    return vp;

  vlock(vp);
  if(vp->valid){
    vunlock(vp);
    return vp;
  }

  xi = xv6_inode_alloc();
  if(xi == 0){
    vunlock(vp);
    vput(vp);
    return 0;
  }

  bp = bread(vp->dev, IBLOCK(vp->inum, sb));
  dip = (struct dinode *)bp->data + vp->inum % IPB;
  if(dip->type == 0){
    brelse(bp);
    xv6_inode_free(xi);
    vunlock(vp);
    vput(vp);
    return 0;
  }

  vp->type = dip->type;
  vp->major = dip->major;
  vp->minor = dip->minor;
  xi->nlink = dip->nlink;
  xi->size = dip->size;
  memmove(xi->addrs, dip->addrs, sizeof(xi->addrs));
  brelse(bp);

  vp->fs_private = xi;
  __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
  vunlock(vp);
  return vp;
}

// Allocate a new on-disk inode and its in-memory vnode + xv6_inode.
// Reserves in-memory slots BEFORE mutating on-disk state so exhaustion
// never leaks orphaned on-disk inodes.
// Caller must be inside begin_op(). Returns a LOCKED referenced vnode or 0.
static struct vnode *
xv6_ialloc_locked(struct mount *mnt, short type, short major, short minor)
{
  struct xv6_inode *xi;
  struct vnode *vp;
  struct buf *bp;
  struct dinode *dip;
  uint inum;

  xi = xv6_inode_alloc();
  if(xi == 0)
    return 0;

  for(inum = 1; inum < sb.ninodes; inum++){
    bp = bread(mnt->dev, IBLOCK(inum, sb));
    dip = (struct dinode *)bp->data + inum % IPB;
    if(dip->type == 0){
      vp = vget(mnt, inum);
      if(vp == 0){
        brelse(bp);
        xv6_inode_free(xi);
        return 0;
      }
      memset(dip, 0, sizeof(*dip));
      dip->type = type;
      dip->major = major;
      dip->minor = minor;
      dip->nlink = 1;
      log_write(bp);
      brelse(bp);

      vlock(vp);
      vp->type = type;
      vp->major = major;
      vp->minor = minor;
      xi->nlink = 1;
      xi->size = 0;
      vp->fs_private = xi;
      __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
      return vp;
    }
    brelse(bp);
  }

  xv6_inode_free(xi);
  printf("ialloc: no inodes\n");
  return 0;
}

// Return the disk block address of the nth block in vp.
// Allocates if alloc != 0. Caller holds vlock(vp).
static uint
xv6_bmap_locked(struct vnode *vp, uint bn, int alloc)
{
  struct xv6_inode *xi = xv6_priv(vp);
  uint addr, *a;
  struct buf *bp;

  if(bn < NDIRECT){
    if((addr = xi->addrs[bn]) == 0){
      if(!alloc)
        return 0;
      addr = balloc(vp->dev);
      if(addr == 0)
        return 0;
      xi->addrs[bn] = addr;
    }
    return addr;
  }
  bn -= NDIRECT;

  if(bn < NINDIRECT){
    if((addr = xi->addrs[NDIRECT]) == 0){
      if(!alloc)
        return 0;
      addr = balloc(vp->dev);
      if(addr == 0)
        return 0;
      xi->addrs[NDIRECT] = addr;
    }
    bp = bread(vp->dev, addr);
    a = (uint *)bp->data;
    if((addr = a[bn]) == 0 && alloc){
      addr = balloc(vp->dev);
      if(addr){
        a[bn] = addr;
        log_write(bp);
      }
    }
    brelse(bp);
    return addr;
  }

  panic("bmap: out of range");
}

// Truncate file content (discard data blocks). Caller holds vlock(vp) & begin_op().
static void
xv6_itrunc_locked(struct vnode *vp)
{
  struct xv6_inode *xi = xv6_priv(vp);
  int i, j;
  struct buf *bp;
  uint *a;

  for(i = 0; i < NDIRECT; i++){
    if(xi->addrs[i]){
      bfree(vp->dev, xi->addrs[i]);
      xi->addrs[i] = 0;
    }
  }

  if(xi->addrs[NDIRECT]){
    bp = bread(vp->dev, xi->addrs[NDIRECT]);
    a = (uint *)bp->data;
    for(j = 0; j < NINDIRECT; j++){
      if(a[j])
        bfree(vp->dev, a[j]);
    }
    brelse(bp);
    bfree(vp->dev, xi->addrs[NDIRECT]);
    xi->addrs[NDIRECT] = 0;
  }

  xi->size = 0;
  xv6_iupdate_locked(vp);
}

static int
xv6_readi_locked(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  struct xv6_inode *xi = xv6_priv(vp);
  uint tot, m;
  struct buf *bp;

  if(off > xi->size || off + n < off)
    return 0;
  if(off + n > xi->size)
    n = xi->size - off;

  for(tot = 0; tot < n; tot += m, off += m, dst += m){
    uint addr = xv6_bmap_locked(vp, off / BSIZE, 0);
    if(addr == 0)
      break;
    bp = bread(vp->dev, addr);
    m = min(n - tot, BSIZE - off % BSIZE);
    if(either_copyout(user_dst, dst, bp->data + (off % BSIZE), m) == -1){
      brelse(bp);
      tot = -1;
      break;
    }
    brelse(bp);
  }
  return tot;
}

static int
xv6_writei_locked(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  struct xv6_inode *xi = xv6_priv(vp);
  uint tot, m;
  struct buf *bp;

  if(off > xi->size || off + n < off)
    return -1;
  if(off + n > MAXFILE * BSIZE)
    return -1;

  for(tot = 0; tot < n; tot += m, off += m, src += m){
    uint addr = xv6_bmap_locked(vp, off / BSIZE, 1);
    if(addr == 0)
      break;
    bp = bread(vp->dev, addr);
    m = min(n - tot, BSIZE - off % BSIZE);
    if(either_copyin(bp->data + (off % BSIZE), user_src, src, m) == -1){
      brelse(bp);
      break;
    }
    log_write(bp);
    brelse(bp);
  }

  if(off > xi->size)
    xi->size = off;

  xv6_iupdate_locked(vp);
  return tot;
}

// Look up name in locked directory dp. Returns matching inum or 0 if not found.
static uint
xv6_dirlookup_inum_locked(struct vnode *dp, char *name, uint *poff)
{
  struct xv6_inode *dxi = xv6_priv(dp);
  uint off;
  struct dirent de;

  if(dp->type != T_DIR)
    panic("dirlookup not DIR");

  for(off = 0; off < dxi->size; off += sizeof(de)){
    if(xv6_readi_locked(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("dirlookup read");
    if(de.inum == 0)
      continue;
    if(namecmp(name, de.name) == 0){
      if(poff)
        *poff = off;
      return de.inum;
    }
  }
  return 0;
}

// Write a new directory entry (name, inum) into locked directory dp.
static int
xv6_dirlink_locked(struct vnode *dp, char *name, uint inum)
{
  struct xv6_inode *dxi = xv6_priv(dp);
  uint off;
  struct dirent de;

  if(xv6_dirlookup_inum_locked(dp, name, 0) != 0)
    return -1;

  for(off = 0; off < dxi->size; off += sizeof(de)){
    if(xv6_readi_locked(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("dirlink read");
    if(de.inum == 0)
      break;
  }

  strncpy(de.name, name, DIRSIZ);
  de.inum = inum;
  if(xv6_writei_locked(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    return -1;
  return 0;
}

static int
xv6_isdirempty_locked(struct vnode *dp)
{
  struct xv6_inode *dxi = xv6_priv(dp);
  uint off;
  struct dirent de;

  for(off = 2 * sizeof(de); off < dxi->size; off += sizeof(de)){
    if(xv6_readi_locked(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if(de.inum != 0)
      return 0;
  }
  return 1;
}

// ---- vnode_ops implementations (all called UNLOCKED) ----

static int
xv6_read(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  int r;

  vlock(vp);
  r = xv6_readi_locked(vp, user_dst, dst, off, n);
  vunlock(vp);
  return r;
}

static int
xv6_readdir(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  int r;

  vlock(vp);
  r = xv6_readi_locked(vp, user_dst, dst, *off, n);
  if(r > 0)
    *off += (uint)r;
  vunlock(vp);
  return r;
}

static int
xv6_write(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  int max = ((MAXOPBLOCKS - 1 - 1 - 2) / 2) * BSIZE;
  uint done = 0;

  while(done < n){
    uint n1 = n - done;
    if(n1 > (uint)max)
      n1 = (uint)max;

    begin_op();
    vlock(vp);
    int r = xv6_writei_locked(vp, user_src, src + done, off + done, n1);
    vunlock(vp);
    end_op();

    if(r < 0)
      return (done > 0) ? (int)done : -1;
    done += (uint)r;
    if((uint)r != n1)
      break;
  }
  return (int)done;
}

static void
xv6_stat(struct vnode *vp, struct stat *st)
{
  struct xv6_inode *xi;

  vlock(vp);
  xi = xv6_priv(vp);
  st->dev = vp->dev;
  st->ino = vp->inum;
  st->type = vp->type;
  st->nlink = xi->nlink;
  st->size = xi->size;
  vunlock(vp);
}

static void
xv6_trunc(struct vnode *vp)
{
  begin_op();
  vlock(vp);
  xv6_itrunc_locked(vp);
  vunlock(vp);
  end_op();
}

static struct vnode *
xv6_lookup(struct vnode *dp, char *name)
{
  uint inum;

  vlock(dp);
  inum = xv6_dirlookup_inum_locked(dp, name, 0);
  vunlock(dp);
  if(inum == 0)
    return 0;
  return xv6_vget(dp->mnt, inum);
}

static struct vnode *
xv6_create(struct vnode *dp, char *name, short type, short major, short minor,
           int open_existing)
{
  struct vnode *vp = 0;
  uint existing_inum;

  begin_op();
  vlock(dp);
  if(dp->type != T_DIR || xv6_priv(dp)->nlink < 1){
    vunlock(dp);
    end_op();
    return 0;
  }

  existing_inum = xv6_dirlookup_inum_locked(dp, name, 0);
  if(existing_inum != 0){
    vp = xv6_vget(dp->mnt, existing_inum);
    vunlock(dp);
    end_op();
    if(vp == 0)
      return 0;
    if(open_existing && type == T_FILE &&
       (vp->type == T_FILE || vp->type == T_DEVICE))
      return vp;
    vput(vp);
    return 0;
  }

  vp = xv6_ialloc_locked(dp->mnt, type, major, minor);
  if(vp == 0){
    vunlock(dp);
    end_op();
    return 0;
  }

  if(type == T_DIR){
    if(xv6_dirlink_locked(vp, ".", vp->inum) < 0 ||
       xv6_dirlink_locked(vp, "..", dp->inum) < 0)
      goto fail;
  }

  if(xv6_dirlink_locked(dp, name, vp->inum) < 0)
    goto fail;

  if(type == T_DIR){
    xv6_priv(dp)->nlink++;
    xv6_iupdate_locked(dp);
  }

  vunlock(vp);
  vunlock(dp);
  end_op();
  return vp;

fail:
  xv6_priv(vp)->nlink = 0;
  xv6_iupdate_locked(vp);
  vunlock(vp);
  vunlock(dp);
  end_op();
  // Release outside end_op() so xv6_evict() can run its own transaction safely.
  vput(vp);
  return 0;
}

static int
xv6_unlink(struct vnode *dp, char *name)
{
  struct vnode *vp;
  struct dirent de;
  uint inum, off;

  begin_op();
  vlock(dp);
  if(dp->type != T_DIR || xv6_priv(dp)->nlink < 1){
    vunlock(dp);
    end_op();
    return -1;
  }

  inum = xv6_dirlookup_inum_locked(dp, name, &off);
  if(inum == 0){
    vunlock(dp);
    end_op();
    return -1;
  }

  vp = xv6_vget(dp->mnt, inum);
  if(vp == 0 || vp == dp){
    vunlock(dp);
    end_op();
    if(vp)
      vput(vp);
    return -1;
  }

  vlock(vp);
  if(xv6_priv(vp)->nlink < 1)
    panic("unlink: nlink < 1");
  if(vp->type == T_DIR && !xv6_isdirempty_locked(vp)){
    vunlock(vp);
    vunlock(dp);
    end_op();
    vput(vp);
    return -1;
  }

  memset(&de, 0, sizeof(de));
  if(xv6_writei_locked(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if(vp->type == T_DIR){
    xv6_priv(dp)->nlink--;
    xv6_iupdate_locked(dp);
  }
  xv6_priv(vp)->nlink--;
  xv6_iupdate_locked(vp);

  vunlock(vp);
  vunlock(dp);
  end_op();

  // Drop reference outside end_op() so xv6_evict() never nests begin_op().
  vput(vp);
  return 0;
}

static int
xv6_link(struct vnode *ip, struct vnode *dp, char *name)
{
  begin_op();

  vlock(ip);
  if(ip->type == T_DIR || xv6_priv(ip)->nlink < 1){
    vunlock(ip);
    end_op();
    return -1;
  }
  xv6_priv(ip)->nlink++;
  xv6_iupdate_locked(ip);
  vunlock(ip);

  vlock(dp);
  if(dp->dev != ip->dev || dp->type != T_DIR || xv6_priv(dp)->nlink < 1 ||
     xv6_dirlink_locked(dp, name, ip->inum) < 0){
    vunlock(dp);
    vlock(ip);
    xv6_priv(ip)->nlink--;
    xv6_iupdate_locked(ip);
    vunlock(ip);
    end_op();
    return -1;
  }
  vunlock(dp);

  end_op();
  return 0;
}

// Called by vput() when vp->ref drops to 0 on an unhashed vnode.
static void
xv6_evict(struct vnode *vp)
{
  struct xv6_inode *xi = xv6_priv(vp);
  if(xi == 0)
    return;

  if(xi->nlink == 0){
    begin_op();
    vlock(vp);
    xv6_itrunc_locked(vp);
    vp->type = 0;
    xv6_iupdate_locked(vp);
    vunlock(vp);
    end_op();
  }

  vp->fs_private = 0;
  xv6_inode_free(xi);
}

static void
xv6_ireclaim(struct mount *mnt)
{
  for(uint inum = 1; inum < sb.ninodes; inum++){
    struct vnode *vp = 0;
    struct buf *bp = bread(mnt->dev, IBLOCK(inum, sb));
    struct dinode *dip = (struct dinode *)bp->data + inum % IPB;
    if(dip->type != 0 && dip->nlink == 0){
      printf("ireclaim: orphaned inode %d\n", inum);
      brelse(bp);
      vp = xv6_vget(mnt, inum);
      if(vp)
        vput(vp);
      continue;
    }
    brelse(bp);
  }
}

static int
xv6_mount(struct mount *mnt)
{
  if(mnt == 0)
    return -1;

  initlock(&xv6_itable.lock, "xv6_itable");
  memset(xv6_itable.inodes, 0, sizeof(xv6_itable.inodes));

  readsb(mnt->dev, &sb);
  if(sb.magic != FSMAGIC)
    panic("invalid file system");
  initlog(mnt->dev, &sb);

  mnt->vops = &xv6_vnode_ops;
  mnt->fs_private = &sb;
  xv6_ireclaim(mnt);

  mnt->root = xv6_vget(mnt, ROOTINO);
  if(mnt->root == 0)
    return -1;
  return 0;
}

static struct vnode_ops xv6_vnode_ops = {
  .read    = xv6_read,
  .readdir = xv6_readdir,
  .write   = xv6_write,
  .stat    = xv6_stat,
  .trunc   = xv6_trunc,
  .lookup  = xv6_lookup,
  .create  = xv6_create,
  .unlink  = xv6_unlink,
  .link    = xv6_link,
  .evict   = xv6_evict,
};

static struct fs_ops xv6_fs_ops = {
  .mount   = xv6_mount,
  .unmount = 0,
};

struct fs_ops *
xv6fs_get_fs_ops(void)
{
  return &xv6_fs_ops;
}

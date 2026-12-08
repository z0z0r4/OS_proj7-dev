// SPDX-License-Identifier: BSD-2-Clause
//
// Filesystem-agnostic Virtual File System layer:
//   - Mount table & mount lifecycle (mount / umount / cross-mount traversal)
//   - Pathname resolution (namex / vfs_namei / vfs_nameiparent)
//   - Uniform vnode operation dispatch (zero FS-type branches or WAL coupling)

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "fs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "proc.h"
#include "vfs.h"

static struct {
  struct spinlock lock;
  struct sleeplock oplock;
  struct mount mount[NMOUNT];
} mtable;

static enum fs_type
vfs_parse_fstype(char *fstype)
{
  if(strncmp(fstype, "xv6", 4) == 0)
    return FS_XV6;
  if(strncmp(fstype, "ext2", 5) == 0)
    return FS_EXT2;
  if(strncmp(fstype, "fat32", 6) == 0)
    return FS_FAT32;
  return FS_NONE;
}

static struct fs_ops *
vfs_fsops(enum fs_type fstype)
{
  switch(fstype){
  case FS_XV6:
    return fs_ipc_get_fs_ops();
  case FS_EXT2:
    return ext2_get_fs_ops();
  case FS_FAT32:
    return fat32_get_fs_ops();
  default:
    return 0;
  }
}

void
vfsinit(void)
{
  fs_ipc_init();
  initlock(&mtable.lock, "mtable");
  initsleeplock(&mtable.oplock, "mountop");
  memset(mtable.mount, 0, sizeof(mtable.mount));
}

// Mount the root xv6fs volume once user-space xv6fsd is bound.
int
vfs_mount_root(void)
{
  struct mount *root = &mtable.mount[0];
  struct fs_ops *ops = fs_ipc_get_fs_ops();

  acquiresleep(&mtable.oplock);
  acquire(&mtable.lock);
  if(root->state != MOUNT_FREE){
    release(&mtable.lock);
    releasesleep(&mtable.oplock);
    return -1;
  }
  memset(root, 0, sizeof(*root));
  root->state = MOUNTING;
  root->fstype = FS_XV6;
  root->dev = ROOTDEV;
  root->fsops = ops;
  release(&mtable.lock);

  if(ops == 0 || ops->mount == 0 || ops->mount(root) < 0 || root->root == 0){
    acquire(&mtable.lock);
    memset(root, 0, sizeof(*root));
    release(&mtable.lock);
    releasesleep(&mtable.oplock);
    return -1;
  }

  acquire(&mtable.lock);
  root->state = MOUNTED;
  release(&mtable.lock);
  releasesleep(&mtable.oplock);
  return 0;
}

// Return a referenced vnode for the root filesystem's "/" directory.
struct vnode *
vfs_root(void)
{
  struct vnode *root = 0;

  acquire(&mtable.lock);
  if(mtable.mount[0].state == MOUNTED && mtable.mount[0].root != 0){
    root = mtable.mount[0].root;
    mtable.mount[0].readers++;
  }
  release(&mtable.lock);

  if(root != 0){
    root = vdup(root);
    acquire(&mtable.lock);
    mtable.mount[0].readers--;
    release(&mtable.lock);
  }
  return root;
}

int
namecmp(const char *s, const char *t)
{
  return strncmp(s, t, DIRSIZ);
}

// Copy the next path element from path into name.
static char *
skipelem(char *path, char *name)
{
  char *s;
  int len;

  while(*path == '/')
    path++;
  if(*path == 0)
    return 0;
  s = path;
  while(*path != '/' && *path != 0)
    path++;
  len = path - s;
  if(len >= DIRSIZ)
    memmove(name, s, DIRSIZ);
  else {
    memmove(name, s, len);
    name[len] = 0;
  }
  while(*path == '/')
    path++;
  return path;
}

static struct vnode *
namex(char *path, int nameiparent, char *name)
{
  struct vnode *vp, *next, *root;

  if(*path == '/')
    vp = vfs_root();
  else
    vp = vdup(myproc()->cwd);
  if(vp == 0)
    return 0;

  while((path = skipelem(path, name)) != 0){
    if(vp->type != T_DIR){
      vput(vp);
      return 0;
    }
    if(nameiparent && *path == '\0')
      return vp;
    if((next = vfs_lookup(vp, name)) == 0){
      vput(vp);
      return 0;
    }
    vput(vp);
    if((root = vfs_mounted_root(next)) != 0){
      vput(next);
      next = root;
    }
    vp = next;
  }
  if(nameiparent){
    vput(vp);
    return 0;
  }
  return vp;
}

struct vnode *
vfs_namei(char *path)
{
  char name[DIRSIZ];
  return namex(path, 0, name);
}

struct vnode *
vfs_nameiparent(char *path, char *name)
{
  return namex(path, 1, name);
}

static int
vfs_valid_mount_dev(int dev)
{
  return dev == EXT2DEV || dev == FAT32DEV;
}

int
vfs_mount(char *fstype, char *path, int dev)
{
  enum fs_type type;
  struct fs_ops *ops;
  struct vnode *mp, *parent;
  struct mount *mnt;
  struct stat st;
  char name[DIRSIZ];
  int free, i;

  if(fstype == 0 || path == 0 || !vfs_valid_mount_dev(dev))
    return -1;

  type = vfs_parse_fstype(fstype);
  ops = vfs_fsops(type);
  if(type == FS_NONE || ops == 0)
    return -1;

  // The xv6 root filesystem is mounted at boot and cannot be mounted again.
  if(type == FS_XV6)
    return -1;

  if(path[0] == '/' && path[1] == '\0')
    return -1;

  // Serialize mount/umount/unlink-mountpoint at the outermost lock level.
  acquiresleep(&mtable.oplock);

  if((parent = vfs_nameiparent(path, name)) == 0){
    releasesleep(&mtable.oplock);
    return -1;
  }

  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
    vput(parent);
    releasesleep(&mtable.oplock);
    return -1;
  }

  mp = vfs_lookup(parent, name);
  if(mp == 0){
    vput(parent);
    releasesleep(&mtable.oplock);
    return -1;
  }

  memset(&st, 0, sizeof(st));
  vfs_stat(mp, &st);
  if((mp->dev == ROOTDEV && mp->inum == ROOTINO) ||
     mp->type != T_DIR || st.nlink < 1){
    vput(mp);
    vput(parent);
    releasesleep(&mtable.oplock);
    return -1;
  }

  free = -1;
  acquire(&mtable.lock);
  for(i = 1; i < NMOUNT; i++){
    mnt = &mtable.mount[i];
    if(mnt->state == MOUNT_FREE){
      if(free < 0)
        free = i;
      continue;
    }
    if(mnt->fstype == type ||
       mnt->dev == dev ||
       (mnt->mountpoint != 0 &&
        mnt->mountpoint->dev == mp->dev &&
        mnt->mountpoint->inum == mp->inum) ||
       (mnt->state == MOUNTED && mnt->root != 0 &&
        mnt->root->dev == mp->dev &&
        mnt->root->inum == mp->inum)){
      free = -1;
      break;
    }
  }

  if(free < 0){
    release(&mtable.lock);
    vput(mp);
    vput(parent);
    releasesleep(&mtable.oplock);
    return -1;
  }

  mnt = &mtable.mount[free];
  memset(mnt, 0, sizeof(*mnt));
  mnt->fstype = type;
  mnt->dev = dev;
  mnt->mountpoint = mp;
  mnt->parent = parent;
  mnt->root = 0;
  mnt->fsops = ops;
  mnt->vops = 0;
  mnt->fs_private = 0;
  mnt->state = MOUNTING;
  release(&mtable.lock);

  if(ops->mount(mnt) < 0 || mnt->root == 0){
    acquire(&mtable.lock);
    memset(mnt, 0, sizeof(*mnt));
    release(&mtable.lock);
    vput(mp);
    vput(parent);
    releasesleep(&mtable.oplock);
    return -1;
  }

  acquire(&mtable.lock);
  mnt->state = MOUNTED;
  release(&mtable.lock);

  releasesleep(&mtable.oplock);
  return 0;
}

// Caller must hold mtable.lock.
static int
vfs_has_child_mount(struct mount *mnt)
{
  for(int i = 1; i < NMOUNT; i++){
    struct mount *child = &mtable.mount[i];
    if(child == mnt || child->state == MOUNT_FREE)
      continue;
    if((child->mountpoint != 0 && child->mountpoint->mnt == mnt) ||
       (child->parent != 0 && child->parent->mnt == mnt))
      return 1;
  }
  return 0;
}

int
vfs_umount(char *path)
{
  struct vnode *mp = 0, *parent = 0;
  struct vnode *root, *mountpoint, *mntparent;
  struct fs_ops *ops;
  struct mount *mnt = 0;
  char name[DIRSIZ];
  int i;

  if(path == 0 || (path[0] == '/' && path[1] == '\0'))
    return -1;

  acquiresleep(&mtable.oplock);

  if((parent = vfs_nameiparent(path, name)) == 0)
    goto bad;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  mp = vfs_lookup(parent, name);
  if(mp == 0)
    goto bad;

  acquire(&mtable.lock);
  for(i = 1; i < NMOUNT; i++){
    if(mtable.mount[i].state == MOUNTED &&
       mtable.mount[i].mountpoint != 0 &&
       mtable.mount[i].mountpoint->dev == mp->dev &&
       mtable.mount[i].mountpoint->inum == mp->inum){
      mnt = &mtable.mount[i];
      break;
    }
  }
  if(mnt == 0 || mnt->readers != 0 || mnt->root == 0 || mnt->fsops == 0 ||
     mnt->fsops->unmount == 0 || vfs_has_child_mount(mnt)){
    release(&mtable.lock);
    goto bad;
  }
  mnt->state = MOUNT_UNMOUNTING;
  release(&mtable.lock);

  if(vfs_mount_busy(mnt)){
    acquire(&mtable.lock);
    mnt->state = MOUNTED;
    release(&mtable.lock);
    goto bad;
  }

  acquire(&mtable.lock);
  root = mnt->root;
  mountpoint = mnt->mountpoint;
  mntparent = mnt->parent;
  ops = mnt->fsops;
  mnt->root = 0;
  mnt->parent = 0;
  release(&mtable.lock);

  vput(root);
  ops->unmount(mnt);

  acquire(&mtable.lock);
  memset(mnt, 0, sizeof(*mnt));
  release(&mtable.lock);

  vput(mp);
  vput(mountpoint);
  vput(parent);
  vput(mntparent);
  releasesleep(&mtable.oplock);
  return 0;

bad:
  if(mp != 0)
    vput(mp);
  if(parent != 0)
    vput(parent);
  releasesleep(&mtable.oplock);
  return -1;
}

// Check whether vp is currently used as a mountpoint (including MOUNTING).
struct mount *
vfs_mountpoint(struct vnode *vp)
{
  struct mount *mnt;
  int i;

  if(vp == 0)
    return 0;

  acquire(&mtable.lock);
  for(i = 1; i < NMOUNT; i++){
    mnt = &mtable.mount[i];
    if(mnt->state != MOUNT_FREE &&
       mnt->mountpoint != 0 &&
       mnt->mountpoint->dev == vp->dev &&
       mnt->mountpoint->inum == vp->inum){
      release(&mtable.lock);
      return mnt;
    }
  }
  release(&mtable.lock);

  return 0;
}

// Return a referenced mounted root if vp is a published mountpoint.
struct vnode *
vfs_mounted_root(struct vnode *vp)
{
  struct vnode *root = 0;
  struct mount *mnt = 0;
  int i;

  if(vp == 0)
    return 0;

  acquire(&mtable.lock);
  for(i = 1; i < NMOUNT; i++){
    mnt = &mtable.mount[i];
    if(mnt->state == MOUNTED &&
       mnt->mountpoint != 0 &&
       mnt->mountpoint->dev == vp->dev &&
       mnt->mountpoint->inum == vp->inum){
      root = mnt->root;
      mnt->readers++;
      break;
    }
  }
  release(&mtable.lock);

  if(root != 0){
    root = vdup(root);
    acquire(&mtable.lock);
    mnt->readers--;
    release(&mtable.lock);
  }
  return root;
}

struct vnode *
vfs_lookup(struct vnode *dp, char *name)
{
  struct mount *mnt;
  struct vnode *parent;
  int i;

  if(dp == 0 || dp->ops == 0 || dp->ops->lookup == 0)
    return 0;

  if(namecmp(name, "..") == 0){
    acquire(&mtable.lock);
    for(i = 1; i < NMOUNT; i++){
      mnt = &mtable.mount[i];
      if((mnt->state == MOUNTED || mnt->state == MOUNT_UNMOUNTING) &&
         mnt->root == dp && mnt->parent != 0){
        parent = mnt->parent;
        mnt->readers++;
        release(&mtable.lock);
        parent = vdup(parent);
        acquire(&mtable.lock);
        mnt->readers--;
        release(&mtable.lock);
        return parent;
      }
    }
    release(&mtable.lock);
  }

  return dp->ops->lookup(dp, name);
}

struct vnode *
vfs_create_path(char *path, short type, short major, short minor,
                int open_existing)
{
  struct vnode *dp, *vp;
  char name[DIRSIZ];

  if((dp = vfs_nameiparent(path, name)) == 0)
    return 0;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
    vput(dp);
    return 0;
  }
  if(dp->type != T_DIR || dp->ops == 0 || dp->ops->create == 0){
    vput(dp);
    return 0;
  }
  vp = dp->ops->create(dp, name, type, major, minor, open_existing);
  vput(dp);
  return vp;
}

int
vfs_unlink_path(char *path)
{
  struct vnode *dp, *target;
  char name[DIRSIZ];
  int r;

  if((dp = vfs_nameiparent(path, name)) == 0)
    return -1;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
    vput(dp);
    return -1;
  }
  if(dp->type != T_DIR || dp->ops == 0 || dp->ops->unlink == 0){
    vput(dp);
    return -1;
  }

  // Enforce mountpoint unlink rejection strictly in VFS (zero backend-to-VFS
  // reverse callbacks). Holding mtable.oplock across target lookup and backend
  // unlink closes any race with concurrent vfs_mount() on the same directory.
  acquiresleep(&mtable.oplock);
  target = vfs_lookup(dp, name);
  if(target == 0){
    releasesleep(&mtable.oplock);
    vput(dp);
    return -1;
  }
  if(vfs_mountpoint(target) != 0){
    vput(target);
    releasesleep(&mtable.oplock);
    vput(dp);
    return -1;
  }
  vput(target);

  r = dp->ops->unlink(dp, name);
  releasesleep(&mtable.oplock);
  vput(dp);
  return r;
}

int
vfs_link_path(char *oldpath, char *newpath)
{
  struct vnode *ip, *dp;
  char name[DIRSIZ];
  int r = -1;

  if((ip = vfs_namei(oldpath)) == 0)
    return -1;
  if((dp = vfs_nameiparent(newpath, name)) == 0){
    vput(ip);
    return -1;
  }
  if(ip->mnt == dp->mnt && ip->ops != 0 && ip->ops->link != 0)
    r = ip->ops->link(ip, dp, name);
  vput(dp);
  vput(ip);
  return r;
}

int
vfs_read(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  if(vp == 0 || vp->ops == 0 || vp->ops->read == 0)
    return -1;
  return vp->ops->read(vp, user_dst, dst, off, n);
}

int
vfs_readdir(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  int r;

  if(vp == 0 || vp->ops == 0)
    return -1;
  if(vp->ops->readdir)
    return vp->ops->readdir(vp, user_dst, dst, off, n);
  if((r = vfs_read(vp, user_dst, dst, *off, n)) > 0)
    *off += r;
  return r;
}

int
vfs_write(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  if(vp == 0 || vp->ops == 0 || vp->ops->write == 0)
    return -1;
  return vp->ops->write(vp, user_src, src, off, n);
}

void
vfs_stat(struct vnode *vp, struct stat *st)
{
  if(vp == 0 || vp->ops == 0 || vp->ops->stat == 0)
    return;
  vp->ops->stat(vp, st);
}

void
vfs_trunc(struct vnode *vp)
{
  if(vp == 0 || vp->ops == 0 || vp->ops->trunc == 0)
    return;
  vp->ops->trunc(vp);
}

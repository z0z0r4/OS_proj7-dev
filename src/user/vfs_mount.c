// SPDX-License-Identifier: BSD-2-Clause
//
// VFS mount table lifecycle and pathname resolution.
//

#include "user/vfs_internal.h"

struct mount mtable[NMOUNT];
static uint64 mount_gen_seq;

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

void
vfs_mark_root_stale(void)
{
  struct mount *root = &mtable[0];
  if(root->state == MOUNT_FREE)
    return;
  vnode_purge_inactive_mount(root, 0);
  root->state = MOUNT_FREE;
  root->gen = ++mount_gen_seq;
}

int
vfs_remount_root(void)
{
  struct mount *root = &mtable[0];
  int cap = fs_cap_for(FS_XV6);
  if(cap < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_MOUNT;
  req.data[0] = (uint64)ROOTDEV;

  if(ipc_call(cap, &req, &rep) != EIPC_OK){
    vfs_mark_root_stale();
    return -1;
  }
  if(rep.status == FS_ERR_BUSY &&
     root->state == MOUNTED && root->root != 0){
    return 0;
  }
  if(rep.status != 0){
    vfs_mark_root_stale();
    return -1;
  }

  struct vnode *old_root = root->root;
  root->root = 0;
  vnode_purge_inactive_mount(root, 0);

  root->state = MOUNTING;
  root->fstype = FS_XV6;
  root->dev = ROOTDEV;
  root->gen = ++mount_gen_seq;

  struct vnode *new_root = fs_attach(root, (uint)rep.data[0],
                                     (short)rep.data[1], (short)rep.data[2],
                                     (short)rep.data[3]);
  if(new_root == 0){
    root->root = old_root;
    root->state = MOUNT_FREE;
    return -1;
  }

  root->root = new_root;
  root->state = MOUNTED;

  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].cwd != 0 &&
       procs[i].cwd->mnt == root &&
       procs[i].cwd->inum == new_root->inum &&
       procs[i].cwd != new_root){
      struct vnode *prev = procs[i].cwd;
      procs[i].cwd = vdup(new_root);
      vput(prev);
    }
  }

  for(int i = 1; i < NMOUNT; i++){
    if(mtable[i].state != MOUNT_FREE && mtable[i].parent != 0 &&
       mtable[i].parent->mnt == root &&
       mtable[i].parent->inum == new_root->inum &&
       mtable[i].parent != new_root){
      struct vnode *prev = mtable[i].parent;
      mtable[i].parent = vdup(new_root);
      vput(prev);
    }
  }

  if(old_root != 0){
    old_root->nocache = 1;
    vput(old_root);
  }
  return 0;
}

int
vfs_mount_root(void)
{
  if(mtable[0].state != MOUNT_FREE || mtable[0].root != 0)
    return -1;
  return vfs_remount_root();
}

struct vnode *
vfs_root(void)
{
  if(mtable[0].state != MOUNTED){
    if(vfs_remount_root() < 0)
      return 0;
  }
  return vdup(mtable[0].root);
}

struct mount *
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

struct vnode *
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

static struct mount *
vfs_child_mount_by_name(const struct vnode *dp, const char *name)
{
  if(dp == 0 || name == 0 || name[0] == '\0' ||
     namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    return 0;
  if(dp->mnt != 0 && dp->mnt_gen != dp->mnt->gen)
    return 0;
  for(int i = 1; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state == MOUNTED &&
       mnt->parent != 0 &&
       mnt->mountpoint != 0 &&
       mnt->parent->dev == dp->dev &&
       mnt->parent->inum == dp->inum &&
       namecmp(mnt->mp_name, name) == 0)
      return mnt;
  }
  return 0;
}

struct vnode *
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

  struct mount *cmnt = vfs_child_mount_by_name(dp, name);
  if(cmnt != 0)
    return vdup(cmnt->mountpoint);

  return fs_lookup(dp, name);
}

static char *
skipelem(char *path, char *name, int *too_long)
{
  while(*path == '/')
    path++;
  if(*path == 0)
    return 0;
  char *s = path;
  while(*path != '/' && *path != 0)
    path++;
  int len = (int)(path - s);
  if(len > (int)FS_MAXNAME){
    if(too_long)
      *too_long = 1;
    return 0;
  }
  memmove(name, s, len);
  name[len] = '\0';
  while(*path == '/')
    path++;
  return path;
}

struct vnode *
namex(int pid, char *path, int nameiparent, char *name)
{
  struct vnode *vp;

  if(*path == '/'){
    vp = vfs_root();
  } else {
    struct vfs_proc *pr = find_or_alloc_proc(pid);
    if(pr == 0 || pr->cwd == 0 ||
       (pr->cwd->mnt == &mtable[0] && mtable[0].root != 0 &&
        pr->cwd->inum == mtable[0].root->inum && !vp_is_live(pr->cwd)))
      vp = vfs_root();
    else
      vp = vdup(pr->cwd);
  }
  if(vp == 0)
    return 0;

  int too_long = 0;
  while((path = skipelem(path, name, &too_long)) != 0){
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
      vput(next);
      next = mroot;
    }
    vp = next;
  }
  if(too_long){
    vput(vp);
    return 0;
  }

  if(nameiparent){
    vput(vp);
    return 0;
  }
  if(!vp_is_live(vp)){
    vput(vp);
    return 0;
  }
  return vp;
}

struct vnode *
vfs_namei(int pid, char *path)
{
  char name[MAXPATH];
  return namex(pid, path, 0, name);
}

struct vnode *
vfs_nameiparent(int pid, char *path, char *name)
{
  return namex(pid, path, 1, name);
}

struct vnode *
vfs_create_path(int pid, char *path, short type,
                short major, short minor, int open_existing)
{
  char name[MAXPATH];
  struct vnode *dp = vfs_nameiparent(pid, path, name);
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

int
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
  target->nocache = 1;
  vput(target);

  int r = fs_unlink(dp, name);
  vput(dp);
  return r;
}

int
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

int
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
  int is_root_dir = (mtable[0].root != 0 &&
                     mp->dev == mtable[0].root->dev &&
                     mp->inum == mtable[0].root->inum);
  if(fs_stat(mp, &st) < 0 || is_root_dir ||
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

int
vfs_do_umount(int pid, char *path)
{
  if(path == 0 || (path[0] == '/' && path[1] == '\0'))
    return -1;

  char name[MAXPATH];
  struct vnode *parent = vfs_nameiparent(pid, path, name);
  if(parent == 0)
    return -1;
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0){
    vput(parent);
    return -1;
  }

  struct mount *mnt = vfs_child_mount_by_name(parent, name);
  struct vnode *mp = 0;
  if(mnt == 0){
    mp = vfs_lookup(parent, name);
    if(mp != 0)
      mnt = vfs_mountpoint(mp);
    if(mnt != 0 && mnt->state != MOUNTED)
      mnt = 0;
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
    if(mp != 0)
      vput(mp);
    if(parent != 0)
      vput(parent);
    return -1;
  }

  vnode_purge_inactive_mount(mnt, 1);

  struct vnode *root = mnt->root;
  struct vnode *mountpoint = mnt->mountpoint;
  struct vnode *mntparent = mnt->parent;
  mnt->root = 0;
  mnt->parent = 0;

  root->nocache = 1;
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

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
  (void)d_shrink_mount(root, 0);
  struct dentry *old_root = root->root;
  root->root = 0;
  root->state = MOUNT_FREE;
  root->gen = ++mount_gen_seq;
  if(old_root != 0){
    d_drop(old_root);
    dput_ext(old_root, 0);
  }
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
     root->state == MOUNTED && !root->dead && root->root != 0){
    return 0;
  }
  if(rep.status != 0){
    vfs_mark_root_stale();
    return -1;
  }

  (void)d_shrink_mount(root, 0);
  struct dentry *old_root = root->root;
  root->root = 0;

  root->state = MOUNTING;
  root->fstype = FS_XV6;
  root->dev = ROOTDEV;
  root->dead = 0;
  root->gen = ++mount_gen_seq;

  struct vnode *new_root_vp = fs_attach(root, rep.data[0],
                                        (short)rep.data[1], (short)rep.data[2],
                                        (short)rep.data[3]);
  if(new_root_vp == 0){
    root->root = old_root;
    root->state = MOUNT_FREE;
    return -1;
  }

  struct dentry *new_root = d_alloc_root(root, new_root_vp);
  vput(new_root_vp);
  if(new_root == 0){
    root->root = old_root;
    root->state = MOUNT_FREE;
    return -1;
  }

  root->root = new_root;
  root->state = MOUNTED;

  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].cwd != 0 &&
       procs[i].cwd == old_root){
      procs[i].cwd = dget(new_root);
      dput_ext(old_root, 0);
    }
  }

  if(old_root != 0){
    while(old_root->d_children != 0)
      d_reparent(old_root->d_children, new_root);
    d_drop(old_root);
    dput_ext(old_root, 0);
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

struct dentry *
vfs_root_dentry(void)
{
  if(mtable[0].state != MOUNTED || mtable[0].dead || mtable[0].root == 0){
    if(vfs_remount_root() < 0)
      return 0;
  }
  return dget(mtable[0].root);
}

struct vnode *
vfs_root(void)
{
  struct dentry *d = vfs_root_dentry();
  if(d == 0)
    return 0;
  struct vnode *vp = (d->d_vnode != 0) ? vdup(d->d_vnode) : 0;
  dput(d);
  return vp;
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
       mnt->mountpoint->d_vnode != 0 &&
       mnt->mountpoint->d_vnode->dev == vp->dev &&
       mnt->mountpoint->d_vnode->inum == vp->inum)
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
       mnt->mountpoint->d_vnode != 0 &&
       mnt->mountpoint->d_vnode->dev == vp->dev &&
       mnt->mountpoint->d_vnode->inum == vp->inum &&
       mnt->root != 0 &&
       mnt->root->d_vnode != 0)
      return vdup(mnt->root->d_vnode);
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
       mnt->mountpoint != 0 &&
       mnt->mountpoint->d_parent != 0 &&
       mnt->mountpoint->d_parent->d_vnode != 0 &&
       mnt->mountpoint->d_parent->d_vnode->dev == dp->dev &&
       mnt->mountpoint->d_parent->d_vnode->inum == dp->inum &&
       namecmp(mnt->mountpoint->d_name, name) == 0)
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
         mnt->root != 0 && mnt->root->d_vnode == dp &&
         mnt->mountpoint != 0 && mnt->mountpoint->d_parent != 0 &&
         mnt->mountpoint->d_parent->d_vnode != 0)
        return vdup(mnt->mountpoint->d_parent->d_vnode);
    }
  }

  struct mount *cmnt = vfs_child_mount_by_name(dp, name);
  if(cmnt != 0 && cmnt->mountpoint != 0 && cmnt->mountpoint->d_vnode != 0)
    return vdup(cmnt->mountpoint->d_vnode);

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
    struct dentry *sd = 0;
    struct vfs_proc *pr = find_or_alloc_proc(pid);
    if(pr != 0 && pr->cwd != 0){
      int attached = (pr->cwd->d_sib_pprev != 0) ||
                     ((pr->cwd->d_flags & DFLAGS_ROOT) != 0);
      if(attached && pr->cwd->d_vnode != 0 && vp_is_live(pr->cwd->d_vnode))
        sd = pr->cwd;
    }
    vp = (sd != 0) ? vdup(sd->d_vnode) : 0;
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
d_is_dir_node(const struct dentry *d)
{
  if(d == 0)
    return 0;
  if(d->d_flags & DFLAGS_UNBACKED)
    return 1;
  return d->d_vnode != 0 && d->d_vnode->type == T_DIR;
}

static struct dentry *
vfs_walk_dentry_from(struct dentry *start, char *path, int allow_dead_final,
                     int *last_is_dot_out)
{
  if(start == 0)
    return 0;

  struct dentry *cur = start;
  char name[MAXPATH];
  int too_long = 0;
  int last_dot = 0;

  while((path = skipelem(path, name, &too_long)) != 0){
    if(!d_is_dir_node(cur)){
      dput(cur);
      return 0;
    }

    if(namecmp(name, ".") == 0){
      last_dot = 1;
      continue;
    }
    if(namecmp(name, "..") == 0){
      last_dot = 1;
      while(cur == cur->d_mnt->root && cur->d_mnt->mountpoint != 0){
        struct dentry *mp = dget(cur->d_mnt->mountpoint);
        dput(cur);
        cur = mp;
      }
      struct dentry *par = dget(cur->d_parent);
      dput(cur);
      cur = par;
      continue;
    }

    last_dot = 0;
    uint32 nlen = fs_namelen(name);
    struct dentry *next = d_lookup_child(cur, name, nlen);
    if(next == 0){
      if(cur->d_mnt == 0 || cur->d_mnt->dead ||
         (cur->d_flags & DFLAGS_UNBACKED) || cur->d_vnode == 0){
        dput(cur);
        return 0;
      }
      struct vnode *nvp = fs_lookup(cur->d_vnode, name);
      if(nvp == 0){
        dput(cur);
        return 0;
      }
      next = d_add(cur, name, nlen, nvp);
      vput(nvp);
      if(next == 0){
        dput(cur);
        return 0;
      }
    }

    while(next->d_mounted != 0 && next->d_mounted->state == MOUNTED &&
          next->d_mounted->root != 0){
      struct dentry *mroot = dget(next->d_mounted->root);
      dput(next);
      next = mroot;
    }

    dput(cur);
    cur = next;
  }

  if(too_long){
    dput(cur);
    return 0;
  }
  if(cur->d_mnt == 0 || cur->d_mnt->state != MOUNTED ||
     cur->d_mnt_gen != cur->d_mnt->gen ||
     (!allow_dead_final && (cur->d_mnt->dead || (cur->d_flags & DFLAGS_UNBACKED)))){
    dput(cur);
    return 0;
  }
  if(last_is_dot_out != 0)
    *last_is_dot_out = last_dot;
  return cur;
}

static struct dentry *
vfs_start_dentry_for_pid(int pid, const char *path)
{
  if(*path == '/')
    return vfs_root_dentry();

  struct vfs_proc *pr = find_or_alloc_proc(pid);
  if(pr == 0 || pr->cwd == 0)
    return 0;

  if(pr->cwd->d_mnt == &mtable[0] &&
     (mtable[0].state != MOUNTED || mtable[0].dead)){
    (void)vfs_remount_root();
  }

  struct dentry *cwd = pr->cwd;
  if(cwd == 0 || !cwd->d_valid)
    return 0;

  int attached = (cwd->d_sib_pprev != 0) || ((cwd->d_flags & DFLAGS_ROOT) != 0);
  if(!attached || cwd->d_mnt == 0 || cwd->d_mnt->state != MOUNTED ||
     cwd->d_mnt->dead || cwd->d_mnt_gen != cwd->d_mnt->gen ||
     (cwd->d_flags & DFLAGS_UNBACKED))
    return 0;

  return dget(cwd);
}

struct dentry *
vfs_namei_dentry(int pid, char *path)
{
  if(path == 0)
    return 0;
  struct dentry *start = vfs_start_dentry_for_pid(pid, path);
  return vfs_walk_dentry_from(start, path, 0, 0);
}

int
vfs_do_mount(int pid, char *fstype_str, char *path, int dev)
{
  if(fstype_str == 0 || path == 0 || !vfs_valid_mount_dev(dev))
    return -1;

  enum fs_type type = vfs_parse_fstype(fstype_str);
  if(type == FS_NONE || type == FS_XV6 || fs_cap_for(type) < 0)
    return -1;

  if(path[0] == '\0' || (path[0] == '/' && path[1] == '\0'))
    return -1;

  struct dentry *start = vfs_start_dentry_for_pid(pid, path);
  int last_is_dot = 0;
  struct dentry *mp = vfs_walk_dentry_from(start, path, 0, &last_is_dot);
  if(mp == 0)
    return -1;
  if(last_is_dot ||
     (mp->d_flags & (DFLAGS_ROOT | DFLAGS_UNBACKED)) != 0 ||
     mp == mp->d_mnt->root ||
     mp->d_mounted != 0 ||
     mp->d_vnode == 0 ||
     mp->d_vnode->type != T_DIR){
    dput(mp);
    return -1;
  }

  struct stat st;
  if(fs_stat(mp->d_vnode, &st) < 0 || st.nlink < 1){
    dput(mp);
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
       (mnt->mountpoint != 0 && mnt->mountpoint->d_vnode != 0 &&
        mnt->mountpoint->d_vnode->dev == mp->d_vnode->dev &&
        mnt->mountpoint->d_vnode->inum == mp->d_vnode->inum) ||
       (mnt->state == MOUNTED && mnt->root != 0 && mnt->root->d_vnode != 0 &&
        mnt->root->d_vnode->dev == mp->d_vnode->dev &&
        mnt->root->d_vnode->inum == mp->d_vnode->inum)){
      free_idx = -1;
      break;
    }
  }

  if(free_idx < 0){
    dput(mp);
    return -1;
  }

  struct mount *mnt = &mtable[free_idx];
  memset(mnt, 0, sizeof(*mnt));
  mnt->fstype = type;
  mnt->dev = (uint)dev;
  mnt->gen = ++mount_gen_seq;
  mnt->parent_mnt = mp->d_mnt;
  mnt->mountpoint = mp;
  mnt->state = MOUNTING;

  if(fs_mount_volume(mnt) < 0 || mnt->root == 0){
    memset(mnt, 0, sizeof(*mnt));
    dput(mp);
    return -1;
  }

  mp->d_mounted = mnt;
  mnt->state = MOUNTED;
  return 0;
}

int
vfs_do_umount(int pid, char *path)
{
  if(path == 0 || path[0] == '\0' || (path[0] == '/' && path[1] == '\0'))
    return -1;

  struct dentry *start = vfs_start_dentry_for_pid(pid, path);
  int last_is_dot = 0;
  struct dentry *d = vfs_walk_dentry_from(start, path, 1, &last_is_dot);
  if(d == 0)
    return -1;

  struct mount *mnt = d->d_mnt;
  int valid_target = (!last_is_dot &&
                      mnt != 0 && mnt != &mtable[0] &&
                      mnt->state == MOUNTED &&
                      d == mnt->root);
  dput(d);
  if(!valid_target)
    return -1;

  if(vfs_mount_busy(mnt))
    return -1;

  mnt->state = MOUNT_UNMOUNTING;
  (void)d_shrink_mount(mnt, !mnt->dead);

  struct dentry *mp = mnt->mountpoint;
  mnt->mountpoint = 0;
  if(mp != 0){
    mp->d_mounted = 0;
    dput(mp);
  }

  struct dentry *old_root = mnt->root;
  mnt->root = 0;
  if(old_root != 0){
    d_drop(old_root);
    dput_ext(old_root, !mnt->dead);
  }

  int um_rc = mnt->dead ? 0 : fs_unmount_volume(mnt);
  memset(mnt, 0, sizeof(*mnt));
  return (um_rc == 0) ? 0 : -1;
}

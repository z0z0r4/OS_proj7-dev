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
  vnode_purge_inactive_mount(root, 0);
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

int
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

struct vnode *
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
  if(too_long){
    vput(vp);
    return 0;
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

struct vnode *
namex(int pid, char *path, int nameiparent, char *name)
{
  return namex_ext(pid, path, nameiparent, name, 0, 0);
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

struct vnode *
vfs_create_path(int pid, char *path, short type,
                short major, short minor, int open_existing)
{
  return vfs_create_path_ext(pid, path, type, major, minor, open_existing, 0, 0);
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
  char elem[FS_MAXNAME + 1];
  int too_long = 0;

  while((path = skipelem(path, elem, &too_long)) != 0){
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
      while((path = skipelem(path, elem, &too_long)) != 0){
        if(subpath_apply(subpath_out, elem) < 0){
          vput(vp);
          return -1;
        }
      }
      vput(vp);
      if(too_long || subpath_out[0] == '\0')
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
  if(too_long || !valid || base_mnt == 0 || subpath_out[0] == '\0')
    return -1;
  *mnt_out = base_mnt;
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

int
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

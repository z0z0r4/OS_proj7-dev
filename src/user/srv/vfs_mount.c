// SPDX-License-Identifier: BSD-2-Clause
//
// VFS mount table lifecycle and pathname resolution.
//

#include "user/srv/vfs_internal.h"

struct mount mtable[NMOUNT];
static uint64 mount_gen_seq;

struct vfs_recover_ctx {
  int            active;
  struct mount  *mnt;
  uint64         gen;
};

static struct vfs_recover_ctx recover_ctx;

struct vfs_skel_plan {
  struct dentry *nodes[NDENTRY];
  struct vnode *fresh[NDENTRY];
  short          parent[NDENTRY];
  uint8          unbacked[NDENTRY];
  int            count;
  int            err;
};

static struct vfs_skel_plan skel_plan;
static short skel_mark[NDENTRY];

uint64
vfs_eff_gen(const struct mount *mnt)
{
  if(mnt == 0)
    return 0;
  if(recover_ctx.active && recover_ctx.mnt == mnt)
    return recover_ctx.gen;
  return mnt->gen;
}

int
vfs_gen_live(const struct mount *mnt, uint64 gen)
{
  if(mnt == 0 || mnt->state == MOUNT_FREE || gen == 0)
    return 0;
  if(recover_ctx.active && recover_ctx.mnt == mnt)
    return (mnt->state == MOUNTED || mnt->state == MOUNTING) &&
           gen == recover_ctx.gen;
  return !mnt->dead && gen == mnt->gen;
}

struct mount *
vfs_recover_skip_mnt(void)
{
  return recover_ctx.active ? recover_ctx.mnt : 0;
}

static void
vfs_recover_clear(void)
{
  recover_ctx.active = 0;
  recover_ctx.mnt = 0;
  recover_ctx.gen = 0;
}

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
vfs_mark_mount_dead(struct mount *mnt)
{
  if(mnt == 0 || mnt->state == MOUNT_FREE)
    return;
  mnt->dead = 1;
  (void)d_shrink_mount(mnt, 0);
}

void
vfs_notify_fs_down(enum fs_type fstype)
{
  if(fstype <= FS_NONE || fstype >= FS_MAX)
    return;
  for(int i = 0; i < NMOUNT; i++){
    if(mtable[i].state != MOUNT_FREE && mtable[i].fstype == fstype)
      vfs_mark_mount_dead(&mtable[i]);
  }
}

static int
vfs_skel_plan_build(struct mount *mnt, struct dentry *old_root,
                    struct dentry *new_root, int strict, int allow_shrink,
                    struct vfs_skel_plan *plan)
{
  plan->count = 0;
  plan->err = 0;
  for(int i = 0; i < NDENTRY; i++)
    skel_mark[i] = -1;

  // Mark the ancestor closure of active child mountpoints on this mount.
  for(int i = 0; i < NDENTRY; i++){
    struct dentry *d = &dtable[i];
    if(!d->d_valid || d->d_mnt != mnt || d == old_root || d == new_root ||
       d->d_sib_pprev == 0 || d->d_mounted == 0 ||
       d->d_mounted->state == MOUNT_FREE)
      continue;

    struct dentry *cur = d;
    int ok = 0;
    for(int steps = 0; cur != 0 && steps < NDENTRY; steps++){
      if(cur == old_root){
        ok = 1;
        break;
      }
      if(!cur->d_valid || cur->d_mnt != mnt || cur->d_sib_pprev == 0)
        break;
      cur = cur->d_parent;
    }
    if(!ok)
      continue;

    cur = d;
    while(cur != 0 && cur != old_root){
      int idx = (int)(cur - dtable);
      if(idx < 0 || idx >= NDENTRY || skel_mark[idx] >= 0)
        break;
      skel_mark[idx] = 1;
      cur = cur->d_parent;
    }
  }

  // Enqueue skeleton roots (old_root children), then process top-down.
  for(struct dentry *c = old_root->d_children; c != 0; c = c->d_sib_next){
    if(!c->d_valid || c->d_mnt != mnt || c->d_sib_pprev == 0)
      continue;
    int ci = (int)(c - dtable);
    if(ci < 0 || ci >= NDENTRY || skel_mark[ci] < 0)
      continue;
    if(plan->count >= NDENTRY){
      plan->err = FS_ERR_NOMEM;
      return -1;
    }
    int ni = plan->count++;
    plan->nodes[ni] = c;
    plan->parent[ni] = -1;
    plan->fresh[ni] = 0;
    plan->unbacked[ni] = 0;
  }

  for(int i = 0; i < plan->count; i++){
    struct dentry *d = plan->nodes[i];
    struct vnode *par_vp = 0;
    int par_unbacked = 0;
    if(plan->parent[i] < 0){
      par_vp = new_root->d_vnode;
      par_unbacked = (new_root->d_flags & DFLAGS_UNBACKED) != 0;
    } else {
      int pi = plan->parent[i];
      par_vp = plan->fresh[pi];
      par_unbacked = plan->unbacked[pi];
    }
    plan->fresh[i] = 0;
    plan->unbacked[i] = 0;

    if(par_unbacked || par_vp == 0 || par_vp->type != T_DIR){
      plan->unbacked[i] = 1;
    } else {
      int st = 0;
      struct vnode *vp = fs_lookup_ex(par_vp, d->d_name, allow_shrink, &st);
      if(vp != 0){
        if(vp->type == T_DIR){
          plan->fresh[i] = vp;
        } else {
          vput(vp);
          plan->unbacked[i] = 1;
        }
      } else if(!strict || st == FS_ERR_NOENT){
        // Root recovery tolerates WAL rollback of directories by marking the
        // skeleton unbacked; non-root recovery does the same only for NOENT
        // and treats I/O, fsck, IPC, and resource errors as fatal.
        plan->unbacked[i] = 1;
      } else {
        plan->err = (st != 0) ? st : -1;
        return -1;
      }
    }

    for(struct dentry *c = d->d_children; c != 0; c = c->d_sib_next){
      if(!c->d_valid || c->d_mnt != mnt || c->d_sib_pprev == 0)
        continue;
      int ci = (int)(c - dtable);
      if(ci < 0 || ci >= NDENTRY || skel_mark[ci] < 0)
        continue;
      if(plan->count >= NDENTRY){
        plan->err = FS_ERR_NOMEM;
        return -1;
      }
      int ni = plan->count++;
      plan->nodes[ni] = c;
      plan->parent[ni] = (short)i;
      plan->fresh[ni] = 0;
      plan->unbacked[ni] = 0;
    }
  }
  return 0;
}

static void
vfs_skel_plan_release(struct vfs_skel_plan *plan)
{
  for(int i = 0; i < plan->count; i++){
    if(plan->fresh[i] != 0){
      vput(plan->fresh[i]);
      plan->fresh[i] = 0;
    }
  }
}

static void
vfs_skel_plan_commit(struct mount *mnt, struct dentry *old_root,
                     struct dentry *new_root, uint64 new_gen,
                     struct vfs_skel_plan *plan)
{
  // Iteratively drop all non-mountpoint leaf subtrees on this mount (such as
  // stale non-root process cwds), leaving only chains that anchor submounts.
  int dropped;
  do {
    dropped = 0;
    for(int i = 0; i < NDENTRY; i++){
      struct dentry *d = &dtable[i];
      if(d->d_valid && d->d_mnt == mnt &&
         d != old_root && d != new_root &&
         d->d_sib_pprev != 0 && d->d_children == 0 &&
         (d->d_mounted == 0 || d->d_mounted->state == MOUNT_FREE)){
        d_drop_ext(d, 0);
        dropped = 1;
      }
    }
  } while(dropped);

  while(old_root->d_children != 0)
    d_reparent(old_root->d_children, new_root);

  for(int i = 0; i < plan->count; i++){
    struct dentry *cur = plan->nodes[i];
    struct vnode *old_vp = cur->d_vnode;
    struct vnode *fresh_vp = plan->fresh[i];
    plan->fresh[i] = 0;

    if(plan->unbacked[i]){
      if(fresh_vp != 0)
        vput(fresh_vp);
      cur->d_vnode = 0;
      cur->d_flags |= DFLAGS_UNBACKED;
    } else {
      cur->d_vnode = fresh_vp;
      cur->d_flags &= (uint8)~DFLAGS_UNBACKED;
    }
    if(old_vp != 0)
      vput_ext(old_vp, 0);
    cur->d_mnt_gen = new_gen;
  }

  d_drop_ext(old_root, 0);
  dput_ext(old_root, 0);
}

static void
vfs_migrate_root_skeletons(struct mount *root, struct dentry *old_root,
                           struct dentry *new_root)
{
  if(old_root == 0)
    return;

  // Iteratively drop all non-mountpoint leaf subtrees on root (such as stale
  // non-root process cwds), leaving only chains that anchor active submounts.
  int dropped;
  do {
    dropped = 0;
    for(int i = 0; i < NDENTRY; i++){
      struct dentry *d = &dtable[i];
      if(d->d_valid && d->d_mnt == root &&
         d != old_root && d != new_root &&
         d->d_sib_pprev != 0 && d->d_children == 0 &&
         (d->d_mounted == 0 || d->d_mounted->state == MOUNT_FREE)){
        d_drop_ext(d, 0);
        dropped = 1;
      }
    }
  } while(dropped);

  while(old_root->d_children != 0)
    d_reparent(old_root->d_children, new_root);

  // Rebind migrated submount skeleton directories top-down on the restarted
  // root filesystem; fall back to DFLAGS_UNBACKED if WAL recovery rolled a
  // directory back on disk so active child mounts remain reachable/unmountable.
  struct dentry *cur = new_root->d_children;
  while(cur != 0){
    struct vnode *old_vp = cur->d_vnode;
    cur->d_vnode = 0;
    if(old_vp != 0)
      vput_ext(old_vp, 0);

    struct dentry *par = cur->d_parent;
    struct vnode *fresh_vp = 0;
    if(par != 0 && !(par->d_flags & DFLAGS_UNBACKED) &&
       par->d_vnode != 0 && par->d_vnode->type == T_DIR){
      fresh_vp = fs_lookup(par->d_vnode, cur->d_name);
    }
    if(fresh_vp != 0 && fresh_vp->type == T_DIR){
      cur->d_vnode = fresh_vp;
      cur->d_flags &= (uint8)~DFLAGS_UNBACKED;
    } else {
      if(fresh_vp != 0)
        vput(fresh_vp);
      cur->d_vnode = 0;
      cur->d_flags |= DFLAGS_UNBACKED;
    }
    cur->d_mnt_gen = root->gen;

    if(cur->d_children != 0){
      cur = cur->d_children;
      continue;
    }
    while(cur != new_root && cur->d_sib_next == 0)
      cur = cur->d_parent;
    if(cur == new_root)
      break;
    cur = cur->d_sib_next;
  }

  d_drop_ext(old_root, 0);
  dput_ext(old_root, 0);
}

static void
vfs_diag_append(char *buf, int cap, int *len, const char *s)
{
  while(*s != '\0' && *len + 1 < cap)
    buf[(*len)++] = *s++;
  buf[*len] = '\0';
}

static void
vfs_diag_append_uint(char *buf, int cap, int *len, uint v)
{
  char digits[12];
  int n = 0;
  do {
    digits[n++] = (char)('0' + (v % 10));
    v /= 10;
  } while(v != 0);
  while(n > 0 && *len + 1 < cap)
    buf[(*len)++] = digits[--n];
  buf[*len] = '\0';
}

static void
vfs_diag_append_int(char *buf, int cap, int *len, int v)
{
  if(v < 0 && *len + 1 < cap){
    buf[(*len)++] = '-';
    buf[*len] = '\0';
    v = -v;
  }
  vfs_diag_append_uint(buf, cap, len, (uint)v);
}

static void
vfs_log_plan_build_failure(enum fs_type fstype, uint dev, int err,
                           int queued, int fresh)
{
  if(vfs_console_cap <= 0)
    return;

  char buf[160];
  int len = 0;
  buf[0] = '\0';
  vfs_diag_append(buf, (int)sizeof(buf), &len,
                  "vfsd: recover fail fstype=");
  if(fstype == FS_EXT2)
    vfs_diag_append(buf, (int)sizeof(buf), &len, "ext2");
  else if(fstype == FS_FAT32)
    vfs_diag_append(buf, (int)sizeof(buf), &len, "fat32");
  else if(fstype == FS_XV6)
    vfs_diag_append(buf, (int)sizeof(buf), &len, "xv6");
  else
    vfs_diag_append(buf, (int)sizeof(buf), &len, "none");
  vfs_diag_append(buf, (int)sizeof(buf), &len, " dev=");
  vfs_diag_append_uint(buf, (int)sizeof(buf), &len, dev);
  vfs_diag_append(buf, (int)sizeof(buf), &len, " stage=plan_build err=");
  vfs_diag_append_int(buf, (int)sizeof(buf), &len, err);
  vfs_diag_append(buf, (int)sizeof(buf), &len, " queued=");
  vfs_diag_append_int(buf, (int)sizeof(buf), &len, queued);
  vfs_diag_append(buf, (int)sizeof(buf), &len, " fresh=");
  vfs_diag_append_int(buf, (int)sizeof(buf), &len, fresh);
  vfs_diag_append(buf, (int)sizeof(buf), &len, "\n");

  struct ipc_request_msg creq;
  struct ipc_reply_msg cresp;
  struct ipc_grant cgrant;
  memset(&creq, 0, sizeof(creq));
  memset(&cresp, 0, sizeof(cresp));
  creq.tag = CONSOLE_OP_WRITE;
  cgrant.va = (uint64)buf;
  cgrant.len = (uint64)len;
  cgrant.flags = IPC_GRANT_R;
  (void)ipc_call_grant(vfs_console_cap, &creq, &cresp, &cgrant, 1);
}

static int
vfs_recover_mount_one(struct mount *mnt)
{
  if(mnt == 0 || mnt->state != MOUNTED || !mnt->dead ||
     mnt->root == 0 || mnt->mountpoint == 0 || mnt->parent_mnt == 0)
    return -1;
  if(recover_ctx.active || fs_cap_for(mnt->fstype) < 0)
    return -1;

  uint64 new_gen = ++mount_gen_seq;
  if(new_gen == 0)
    new_gen = ++mount_gen_seq;

  recover_ctx.active = 1;
  recover_ctx.mnt = mnt;
  recover_ctx.gen = new_gen;

  struct ipc_reply_msg rep;
  int rc = fs_mount_rpc(mnt, &rep);
  if(rc != EIPC_OK || rep.status != 0){
    int err = (rc != EIPC_OK) ? -1 : rep.status;
    vfs_recover_clear();
    return err;
  }

  struct vnode *rvp = fs_attach(mnt, rep.data[0],
                                (short)rep.data[1], (short)rep.data[2],
                                (short)rep.data[3]);
  struct dentry *new_root = 0;
  if(rvp != 0){
    new_root = d_alloc_root(mnt, rvp);
    vput(rvp);
  }
  if(new_root == 0){
    (void)fs_unmount_volume(mnt);
    vfs_recover_clear();
    return -1;
  }

  if(vfs_skel_plan_build(mnt, mnt->root, new_root, 1, 0, &skel_plan) < 0){
    int err = skel_plan.err;
    int queued = skel_plan.count;
    int fresh = 0;
    for(int i = 0; i < skel_plan.count; i++){
      if(skel_plan.fresh[i] != 0)
        fresh++;
    }
    enum fs_type fstype = mnt->fstype;
    uint dev = mnt->dev;
    vfs_skel_plan_release(&skel_plan);
    d_drop_ext(new_root, 0);
    dput_ext(new_root, 1);
    (void)fs_unmount_volume(mnt);
    vfs_recover_clear();
    vfs_log_plan_build_failure(fstype, dev, err, queued, fresh);
    return err;
  }

  // All staging succeeded: commit tree rebinding, then advance generation
  // and clear dead in one final step.
  vfs_skel_plan_commit(mnt, mnt->root, new_root, new_gen, &skel_plan);
  mnt->root = new_root;
  mnt->gen = new_gen;
  mnt->dead = 0;
  mnt->state = MOUNTED;
  vfs_recover_clear();
  return 0;
}

int
vfs_recover_mount(enum fs_type fstype)
{
  if(fstype != FS_EXT2 && fstype != FS_FAT32)
    return -1;

  int result = 0;
  for(int i = 1; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state != MOUNTED || !mnt->dead || mnt->fstype != fstype)
      continue;
    int rc = vfs_recover_mount_one(mnt);
    if(rc < 0)
      result = rc;
  }
  return result;
}

int
vfs_remount_root(void)
{
  struct mount *root = &mtable[0];
  int cap = fs_cap_for(FS_XV6);
  if(cap < 0 || recover_ctx.active)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = FS_OP_MOUNT;
  req.data[0] = (uint64)ROOTDEV;

  if(ipc_call(cap, &req, &rep) != EIPC_OK){
    vfs_mark_mount_dead(root);
    return -1;
  }
  if(rep.status == FS_ERR_BUSY &&
     root->state == MOUNTED && root->root != 0 &&
     root->root->d_mnt_gen == root->gen){
    root->dead = 0;
    return 0;
  }
  if(rep.status != 0){
    vfs_mark_mount_dead(root);
    return -1;
  }

  // Stage candidate generation in recover_ctx without mutating root->gen or
  // root->root until both fs_attach() and d_alloc_root() succeed, so rollback
  // cleanly unmounts xv6fsd and preserves old_root/old_gen for future retries.
  enum mount_state old_state = root->state;
  struct dentry *old_root = root->root;
  uint64 new_gen = ++mount_gen_seq;
  if(new_gen == 0)
    new_gen = ++mount_gen_seq;

  if(old_state == MOUNT_FREE){
    root->state = MOUNTING;
    root->fstype = FS_XV6;
    root->dev = ROOTDEV;
    root->dead = 0;
  }
  recover_ctx.active = 1;
  recover_ctx.mnt = root;
  recover_ctx.gen = new_gen;

  (void)d_shrink_mount(root, 0);

  struct vnode *new_root_vp = fs_attach(root, rep.data[0],
                                        (short)rep.data[1], (short)rep.data[2],
                                        (short)rep.data[3]);
  struct dentry *new_root = 0;
  if(new_root_vp != 0){
    new_root = d_alloc_root(root, new_root_vp);
    vput(new_root_vp);
  }
  if(new_root == 0){
    (void)fs_unmount_volume(root);
    vfs_recover_clear();
    if(old_state == MOUNT_FREE){
      root->state = MOUNT_FREE;
      root->fstype = FS_NONE;
      root->dev = 0;
      root->dead = 0;
    } else {
      root->root = old_root;
      root->state = old_state;
      root->dead = 1;
    }
    return -1;
  }

  root->root = new_root;
  root->fstype = FS_XV6;
  root->dev = ROOTDEV;
  root->gen = new_gen;
  root->dead = 0;
  root->state = MOUNTED;
  vfs_recover_clear();

  if(old_root != 0){
    for(int i = 0; i < NPROC; i++){
      if(procs[i].used && procs[i].cwd == old_root){
        procs[i].cwd = dget(new_root);
        dput_ext(old_root, 0);
      }
    }
    vfs_migrate_root_skeletons(root, old_root, new_root);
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

static int
d_is_dir_node(const struct dentry *d)
{
  if(d == 0)
    return 0;
  if(d->d_flags & DFLAGS_UNBACKED)
    return 1;
  return d->d_vnode != 0 && d->d_vnode->type == T_DIR;
}

static int
d_final_ok(const struct dentry *d, int allow_dead_final)
{
  if(d == 0 || d->d_mnt == 0 || d->d_mnt->state != MOUNTED ||
     d->d_mnt_gen != d->d_mnt->gen)
    return 0;
  if(!allow_dead_final &&
     (d->d_mnt->dead || (d->d_flags & DFLAGS_UNBACKED)))
    return 0;
  return 1;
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
namex_dentry(int pid, char *path, int nameiparent, char *name,
             int allow_dead_final, int *last_is_dot_out)
{
  if(path == 0)
    return 0;

  struct dentry *cur = vfs_start_dentry_for_pid(pid, path);
  if(cur == 0)
    return 0;

  int too_long = 0;
  int last_dot = 0;
  while((path = skipelem(path, name, &too_long)) != 0){
    if(!d_is_dir_node(cur)){
      dput(cur);
      return 0;
    }

    int is_dot = (namecmp(name, ".") == 0);
    int is_dotdot = (namecmp(name, "..") == 0);
    if(nameiparent && *path == '\0'){
      if(!d_final_ok(cur, allow_dead_final)){
        dput(cur);
        return 0;
      }
      if(last_is_dot_out != 0)
        *last_is_dot_out = (is_dot || is_dotdot);
      return cur;
    }

    if(is_dot){
      last_dot = 1;
      continue;
    }
    if(is_dotdot){
      last_dot = 1;
      while(cur == cur->d_mnt->root && cur->d_mnt->mountpoint != 0){
        struct dentry *mp = dget(cur->d_mnt->mountpoint);
        dput(cur);
        cur = mp;
      }
      struct dentry *par = dget(cur->d_parent);
      while(par->d_mounted != 0 && par->d_mounted->state == MOUNTED &&
            par->d_mounted->root != 0){
        struct dentry *mroot = dget(par->d_mounted->root);
        dput(par);
        par = mroot;
      }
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

  if(too_long || nameiparent || !d_final_ok(cur, allow_dead_final)){
    dput(cur);
    return 0;
  }
  if(last_is_dot_out != 0)
    *last_is_dot_out = last_dot;
  return cur;
}

struct dentry *
vfs_namei_dentry(int pid, char *path)
{
  char name[MAXPATH];
  return namex_dentry(pid, path, 0, name, 0, 0);
}

struct dentry *
vfs_nameiparent_dentry(int pid, char *path, char *name)
{
  return namex_dentry(pid, path, 1, name, 0, 0);
}

struct vnode *
vfs_namei(int pid, char *path)
{
  struct dentry *d = vfs_namei_dentry(pid, path);
  if(d == 0)
    return 0;
  struct vnode *vp = (d->d_vnode != 0 && vp_is_live(d->d_vnode))
    ? vdup(d->d_vnode) : 0;
  dput(d);
  return vp;
}

struct vnode *
vfs_create_path(int pid, char *path, short type,
                short major, short minor, int open_existing)
{
  char name[MAXPATH];
  struct dentry *dp = vfs_nameiparent_dentry(pid, path, name);
  if(dp == 0)
    return 0;

  uint32 nlen = fs_namelen(name);
  if(nlen == 0 || namecmp(name, ".") == 0 || namecmp(name, "..") == 0 ||
     (dp->d_flags & DFLAGS_UNBACKED) || dp->d_mnt == 0 || dp->d_mnt->dead ||
     dp->d_vnode == 0 || dp->d_vnode->type != T_DIR){
    dput(dp);
    return 0;
  }

  struct dentry *existing = d_lookup_child(dp, name, nlen);
  if(existing != 0){
    while(existing->d_mounted != 0 && existing->d_mounted->state == MOUNTED &&
          existing->d_mounted->root != 0){
      struct dentry *mroot = dget(existing->d_mounted->root);
      dput(existing);
      existing = mroot;
    }
    struct vnode *evp = 0;
    if(open_existing && type == T_FILE &&
       !(existing->d_flags & DFLAGS_UNBACKED) &&
       existing->d_vnode != 0 && vp_is_live(existing->d_vnode) &&
       (existing->d_vnode->type == T_FILE || existing->d_vnode->type == T_DEVICE)){
      evp = vdup(existing->d_vnode);
    }
    dput(existing);
    dput(dp);
    return evp;
  }

  struct vnode *vp = fs_create(dp->d_vnode, name, type, major, minor, open_existing);
  if(vp != 0){
    struct dentry *child = d_add(dp, name, nlen, vp);
    if(child != 0)
      dput(child);
  }
  dput(dp);
  return vp;
}

static int
vfs_dentry_is_mounting(const struct dentry *d)
{
  if(d == 0)
    return 0;
  for(int i = 1; i < NMOUNT; i++){
    if(mtable[i].state == MOUNTING && mtable[i].mountpoint == d)
      return 1;
  }
  return 0;
}

int
vfs_unlink_path(int pid, char *path)
{
  char name[MAXPATH];
  struct dentry *dp = vfs_nameiparent_dentry(pid, path, name);
  if(dp == 0)
    return -1;

  uint32 nlen = fs_namelen(name);
  if(nlen == 0 || namecmp(name, ".") == 0 || namecmp(name, "..") == 0 ||
     (dp->d_flags & DFLAGS_UNBACKED) || dp->d_mnt == 0 || dp->d_mnt->dead ||
     dp->d_vnode == 0 || dp->d_vnode->type != T_DIR){
    dput(dp);
    return -1;
  }

  // Enforce mountpoint and non-empty dcache conflicts directly in vfsd without
  // crossing down into child mounts on the target component. Do NOT reject
  // target->d_ref > 1 so POSIX rmdir of a process's empty cwd remains allowed.
  struct dentry *target = d_lookup_child(dp, name, nlen);
  if(target == 0){
    struct vnode *tvp = fs_lookup(dp->d_vnode, name);
    if(tvp == 0){
      dput(dp);
      return -1;
    }
    target = d_add(dp, name, nlen, tvp);
    vput(tvp);
  }
  if(target != 0 &&
     (target->d_mounted != 0 ||
      vfs_dentry_is_mounting(target) ||
      (target->d_flags & (DFLAGS_ROOT | DFLAGS_UNBACKED)) != 0 ||
      target == target->d_mnt->root ||
      target->d_children != 0)){
    dput(target);
    dput(dp);
    return -1;
  }

  int r = fs_unlink(dp->d_vnode, name);
  if(r == 0 && target != 0)
    d_drop(target);
  if(target != 0)
    dput(target);
  dput(dp);
  return r;
}

int
vfs_link_path(int pid, char *oldpath, char *newpath)
{
  struct dentry *old_d = vfs_namei_dentry(pid, oldpath);
  if(old_d == 0)
    return -1;
  if((old_d->d_flags & DFLAGS_UNBACKED) || old_d->d_mnt == 0 ||
     old_d->d_mnt->dead || old_d->d_vnode == 0 ||
     old_d->d_vnode->type == T_DIR){
    dput(old_d);
    return -1;
  }

  char name[MAXPATH];
  struct dentry *new_dp = vfs_nameiparent_dentry(pid, newpath, name);
  if(new_dp == 0){
    dput(old_d);
    return -1;
  }

  uint32 nlen = fs_namelen(name);
  if(nlen == 0 || namecmp(name, ".") == 0 || namecmp(name, "..") == 0 ||
     (new_dp->d_flags & DFLAGS_UNBACKED) || new_dp->d_mnt == 0 ||
     new_dp->d_mnt->dead || new_dp->d_vnode == 0 ||
     new_dp->d_vnode->type != T_DIR || old_d->d_mnt != new_dp->d_mnt){
    dput(new_dp);
    dput(old_d);
    return -1;
  }

  struct dentry *existing = d_lookup_child(new_dp, name, nlen);
  if(existing != 0){
    dput(existing);
    dput(new_dp);
    dput(old_d);
    return -1;
  }

  int r = fs_link(old_d->d_vnode, new_dp->d_vnode, name);
  if(r == 0){
    struct dentry *nd = d_add(new_dp, name, nlen, old_d->d_vnode);
    if(nd != 0)
      dput(nd);
  }
  dput(new_dp);
  dput(old_d);
  return r;
}

static int
vfs_valid_mount_dev(int dev)
{
  return dev == EXT2DEV || dev == FAT32DEV;
}

int
vfs_mount_begin(int pid, char *fstype_str, char *path, int dev,
                struct mount **mnt_out)
{
  if(fstype_str == 0 || path == 0 || !vfs_valid_mount_dev(dev) || mnt_out == 0)
    return -1;

  enum fs_type type = vfs_parse_fstype(fstype_str);
  if(type == FS_NONE || type == FS_XV6 || fs_cap_for(type) < 0)
    return -1;
  if(vfs_async_fsck_busy(type))
    return -1;

  if(path[0] == '\0' || (path[0] == '/' && path[1] == '\0'))
    return -1;

  char name[MAXPATH];
  int last_is_dot = 0;
  struct dentry *mp = namex_dentry(pid, path, 0, name, 0, &last_is_dot);
  if(mp == 0)
    return -1;
  if(last_is_dot ||
     (mp->d_flags & (DFLAGS_ROOT | DFLAGS_UNBACKED)) != 0 ||
     mp == mp->d_mnt->root ||
     mp->d_mounted != 0 ||
     vfs_dentry_is_mounting(mp) ||
     d_subtree_has_mount(mp) ||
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
  uint64 gen = ++mount_gen_seq;
  if(gen == 0)
    gen = ++mount_gen_seq;
  mnt->gen = gen;
  mnt->parent_mnt = mp->d_mnt;
  mnt->mountpoint = mp;
  mnt->state = MOUNTING;
  *mnt_out = mnt;
  return 0;
}

void
vfs_mount_abort(struct mount *mnt)
{
  if(mnt == 0)
    return;
  struct dentry *mp = mnt->mountpoint;
  memset(mnt, 0, sizeof(*mnt));
  if(mp != 0)
    dput(mp);
}

int
vfs_mount_finish(struct mount *mnt, int ipc_ret,
                 const struct ipc_reply_msg *rep, int aborted)
{
  if(mnt == 0 || mnt->state != MOUNTING)
    return -1;

  struct dentry *mp = mnt->mountpoint;
  if(aborted || mnt->dead || ipc_ret != EIPC_OK || rep == 0 || rep->status != 0){
    // Roll back backend mount if backend succeeded right as caller was killed.
    if(!mnt->dead && ipc_ret == EIPC_OK && rep != 0 && rep->status == 0)
      (void)fs_unmount_volume(mnt);
    memset(mnt, 0, sizeof(*mnt));
    if(mp != 0)
      dput(mp);
    return -1;
  }

  struct vnode *rvp = fs_attach(mnt, rep->data[0],
                                (short)rep->data[1], (short)rep->data[2],
                                (short)rep->data[3]);
  if(rvp == 0){
    (void)fs_unmount_volume(mnt);
    memset(mnt, 0, sizeof(*mnt));
    if(mp != 0)
      dput(mp);
    return -1;
  }

  mnt->root = d_alloc_root(mnt, rvp);
  vput(rvp);
  if(mnt->root == 0){
    (void)fs_unmount_volume(mnt);
    memset(mnt, 0, sizeof(*mnt));
    if(mp != 0)
      dput(mp);
    return -1;
  }

  mp->d_mounted = mnt;
  mnt->state = MOUNTED;
  return 0;
}

int
vfs_do_mount(int pid, char *fstype_str, char *path, int dev)
{
  struct mount *mnt = 0;
  if(vfs_mount_begin(pid, fstype_str, path, dev, &mnt) < 0)
    return -1;

  struct ipc_reply_msg rep;
  int rc = fs_mount_rpc(mnt, &rep);
  return vfs_mount_finish(mnt, rc, &rep, 0);
}

int
vfs_umount_prepare(int pid, char *path, struct mount **mnt_out)
{
  if(path == 0 || path[0] == '\0' || (path[0] == '/' && path[1] == '\0'))
    return -1;

  char name[MAXPATH];
  int last_is_dot = 0;
  struct dentry *d = namex_dentry(pid, path, 0, name, 1, &last_is_dot);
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

  if(vfs_mount_busy_live(mnt))
    return -1;
  if(vfs_async_mount_has_aborted(mnt))
    return -2; // Only draining aborted requests remain; retry once they complete.

  // Reclaim all idle dentries while MOUNTED and confirm no unaccounted live
  // pins remain before detaching the mountpoint or forgetting mnt->root.
  (void)d_shrink_mount(mnt, !mnt->dead);
  if(vfs_mount_busy(mnt) || vfs_mount_has_extra_refs(mnt))
    return -1;

  if(mnt->dead){
    vfs_umount_detach(mnt);
    memset(mnt, 0, sizeof(*mnt));
    return 1;
  }

  *mnt_out = mnt;
  return 0;
}

void
vfs_umount_detach(struct mount *mnt)
{
  mnt->state = MOUNT_UNMOUNTING;

  struct dentry *mp = mnt->mountpoint;
  mnt->mountpoint = 0;
  if(mp != 0){
    mp->d_mounted = 0;
    dput(mp);
  }

  struct dentry *old_root = mnt->root;
  mnt->root = 0;
  if(old_root != 0){
    d_drop_ext(old_root, !mnt->dead);
    dput_ext(old_root, !mnt->dead);
  }
}

int
vfs_do_umount(int pid, char *path)
{
  struct mount *mnt = 0;
  int prc = vfs_umount_prepare(pid, path, &mnt);
  if(prc == 1)
    return 0;
  if(prc < 0 || mnt == 0)
    return -1;

  vfs_umount_detach(mnt);
  int um_rc = fs_unmount_volume(mnt);
  memset(mnt, 0, sizeof(*mnt));
  return (um_rc == 0) ? 0 : -1;
}

int
vfs_fsck_validate(char *fstype_str, int dev, enum fs_type *type_out)
{
  if(fstype_str == 0 || !vfs_valid_mount_dev(dev))
    return -1;

  enum fs_type type = vfs_parse_fstype(fstype_str);
  if(type == FS_NONE || type == FS_XV6 || fs_cap_for(type) < 0)
    return -1;

  for(int i = 0; i < NMOUNT; i++){
    struct mount *mnt = &mtable[i];
    if(mnt->state != MOUNT_FREE &&
       (mnt->fstype == type || mnt->dev == (uint)dev))
      return -1;
  }

  if(type_out)
    *type_out = type;
  return 0;
}

int
vfs_do_fsck(char *fstype_str, int dev)
{
  enum fs_type type = FS_NONE;
  if(vfs_fsck_validate(fstype_str, dev, &type) < 0)
    return -1;
  return fs_fsck_volume(type, (uint)dev);
}

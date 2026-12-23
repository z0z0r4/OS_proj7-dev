// SPDX-License-Identifier: BSD-2-Clause
//
// Tree-based VFS directory entry cache (dcache) with intrusive sibling lists
// and leaf-only LRU eviction.
//

#include "user/srv/vfs_internal.h"

struct dentry dtable[NDENTRY];

static struct dentry dentry_lru_head;
static int           dcache_ready;

static void
d_ensure_init(void)
{
  if(!dcache_ready){
    memset(dtable, 0, sizeof(dtable));
    memset(&dentry_lru_head, 0, sizeof(dentry_lru_head));
    dentry_lru_head.d_lru_prev = &dentry_lru_head;
    dentry_lru_head.d_lru_next = &dentry_lru_head;
    dcache_ready = 1;
  }
}

void
dcache_init(void)
{
  dcache_ready = 0;
  d_ensure_init();
}

static uchar
ascii_tolower(uchar c)
{
  if(c >= 'A' && c <= 'Z')
    return (uchar)(c - 'A' + 'a');
  return c;
}

static int
d_name_eq(enum fs_type fstype, const char *a, const char *b, uint len)
{
  if(fstype == FS_FAT32){
    for(uint i = 0; i < len; i++){
      if(ascii_tolower((uchar)a[i]) != ascii_tolower((uchar)b[i]))
        return 0;
    }
    return 1;
  }
  return memcmp(a, b, len) == 0;
}

static int
d_mount_live(const struct dentry *d)
{
  return d->d_mnt != 0 && vfs_gen_live(d->d_mnt, d->d_mnt_gen);
}

static void
d_lru_insert_mru(struct dentry *d)
{
  d_ensure_init();
  if(d->d_lru_next != 0 || d->d_ref != 0)
    exit(1);

  struct dentry *first = dentry_lru_head.d_lru_next;
  d->d_lru_next = first;
  d->d_lru_prev = &dentry_lru_head;
  first->d_lru_prev = d;
  dentry_lru_head.d_lru_next = d;

  if(d->d_mnt != 0)
    d->d_mnt->dcache_lru_cnt++;
}

static void
d_lru_remove(struct dentry *d)
{
  if(d->d_lru_next == 0)
    return;

  d->d_lru_prev->d_lru_next = d->d_lru_next;
  d->d_lru_next->d_lru_prev = d->d_lru_prev;
  d->d_lru_prev = 0;
  d->d_lru_next = 0;

  if(d->d_mnt != 0 && d->d_mnt->dcache_lru_cnt > 0)
    d->d_mnt->dcache_lru_cnt--;
}

static void
d_attach_child(struct dentry *parent, struct dentry *child)
{
  child->d_parent = dget(parent);
  child->d_sib_next = parent->d_children;
  if(parent->d_children != 0)
    parent->d_children->d_sib_pprev = &child->d_sib_next;
  parent->d_children = child;
  child->d_sib_pprev = &parent->d_children;
}

static struct dentry *
d_detach_parent_edge(struct dentry *d)
{
  if(d->d_sib_pprev != 0){
    if(d->d_sib_next != 0)
      d->d_sib_next->d_sib_pprev = d->d_sib_pprev;
    *d->d_sib_pprev = d->d_sib_next;
    d->d_sib_next = 0;
    d->d_sib_pprev = 0;
  }

  if(d->d_parent != 0 && d->d_parent != d){
    struct dentry *old_parent = d->d_parent;
    d->d_parent = d;
    return old_parent;
  }
  return 0;
}

// Destroy a d_ref == 0 leaf dentry and iteratively cascade parent ref drops.
// When keep_within_budget == 0 (full mount shrink), newly exposed d_ref == 0
// ancestors on the same chain are destroyed in-place without touching LRU.
static int
d_kill_leaf_cascade(struct dentry *victim, int send_forget, int keep_within_budget)
{
  int killed = 0;
  struct dentry *cur = victim;

  while(cur != 0){
    if(!cur->d_valid || cur->d_ref != 0 || cur->d_children != 0)
      exit(1);

    d_lru_remove(cur);
    struct dentry *parent = d_detach_parent_edge(cur);
    struct vnode *vp = cur->d_vnode;
    memset(cur, 0, sizeof(*cur));
    killed++;
    if(vp != 0)
      vput_ext(vp, send_forget);

    if(parent == 0)
      break;
    if(!parent->d_valid || parent->d_ref < 1)
      exit(1);

    parent->d_ref--;
    if(parent->d_ref > 0)
      break;

    int attached = (parent->d_sib_pprev != 0) ||
                   ((parent->d_flags & DFLAGS_ROOT) != 0);
    if(!attached || (parent->d_flags & DFLAGS_UNBACKED) != 0 ||
       !d_mount_live(parent) || !keep_within_budget){
      cur = parent;
      continue;
    }

    d_lru_insert_mru(parent);
    break;
  }

  return killed;
}

static int
d_evict_oldest_for_mount(struct mount *mnt, int send_forget)
{
  d_ensure_init();
  for(struct dentry *d = dentry_lru_head.d_lru_prev;
      d != &dentry_lru_head;
      d = d->d_lru_prev){
    if(d->d_mnt == mnt){
      (void)d_kill_leaf_cascade(d, send_forget, 1);
      return 1;
    }
  }
  return 0;
}

int
d_evict_one_lru(struct mount *skip_mnt)
{
  d_ensure_init();
  for(struct dentry *d = dentry_lru_head.d_lru_prev;
      d != &dentry_lru_head;
      d = d->d_lru_prev){
    if(skip_mnt != 0 && d->d_mnt == skip_mnt)
      continue;
    (void)d_kill_leaf_cascade(d, 1, 1);
    return 1;
  }
  return 0;
}

static struct dentry *
d_alloc_slot(void)
{
  d_ensure_init();
  for(int i = 0; i < NDENTRY; i++){
    if(!dtable[i].d_valid){
      memset(&dtable[i], 0, sizeof(dtable[i]));
      return &dtable[i];
    }
  }

  struct dentry *victim = dentry_lru_head.d_lru_prev;
  if(victim == &dentry_lru_head)
    return 0;

  (void)d_kill_leaf_cascade(victim, 1, 1);
  if(!victim->d_valid){
    memset(victim, 0, sizeof(*victim));
    return victim;
  }

  for(int i = 0; i < NDENTRY; i++){
    if(!dtable[i].d_valid){
      memset(&dtable[i], 0, sizeof(dtable[i]));
      return &dtable[i];
    }
  }
  return 0;
}

struct dentry *
dget(struct dentry *d)
{
  if(d == 0)
    return 0;
  if(!d->d_valid || d->d_ref < 0)
    exit(1);
  if(d->d_ref == 0)
    d_lru_remove(d);
  d->d_ref++;
  return d;
}

void
dput_ext(struct dentry *d, int send_forget)
{
  while(d != 0){
    if(!d->d_valid || d->d_ref < 1)
      exit(1);

    d->d_ref--;
    if(d->d_ref > 0)
      return;

    int attached = (d->d_sib_pprev != 0) || ((d->d_flags & DFLAGS_ROOT) != 0);
    if(!attached || (d->d_flags & DFLAGS_UNBACKED) != 0 || !d_mount_live(d)){
      struct dentry *parent = d_detach_parent_edge(d);
      struct vnode *vp = d->d_vnode;
      memset(d, 0, sizeof(*d));
      if(vp != 0)
        vput_ext(vp, send_forget);
      d = parent;
      continue;
    }

    struct mount *mnt = d->d_mnt;
    d_lru_insert_mru(d);
    while(mnt != 0 && mnt->dcache_lru_cnt > DENTRY_CACHE_PER_MNT){
      if(!d_evict_oldest_for_mount(mnt, send_forget))
        break;
    }
    return;
  }
}

void
dput(struct dentry *d)
{
  dput_ext(d, 1);
}

struct dentry *
d_alloc_root(struct mount *mnt, struct vnode *root_vp)
{
  if(mnt == 0 || root_vp == 0)
    return 0;

  struct dentry *d = d_alloc_slot();
  if(d == 0)
    return 0;

  d->d_valid = 1;
  d->d_namelen = 1;
  d->d_flags = DFLAGS_ROOT;
  d->d_ref = 1;
  d->d_mnt = mnt;
  d->d_mnt_gen = vfs_eff_gen(mnt);
  d->d_vnode = vdup(root_vp);
  d->d_parent = d;
  d->d_name[0] = '/';
  d->d_name[1] = '\0';
  return d;
}

struct dentry *
d_lookup_child(struct dentry *parent, const char *name, uint len)
{
  if(parent == 0 || parent->d_mnt == 0 || name == 0 ||
     len == 0 || len > FS_MAXNAME)
    return 0;

  enum fs_type fstype = parent->d_mnt->fstype;
  for(struct dentry *c = parent->d_children; c != 0; c = c->d_sib_next){
    if(c->d_namelen == (uint8)len && d_name_eq(fstype, c->d_name, name, len))
      return dget(c);
  }
  return 0;
}

struct dentry *
d_find_vnode_child(struct dentry *parent, const struct vnode *vp)
{
  if(parent == 0 || vp == 0)
    return 0;

  for(struct dentry *c = parent->d_children; c != 0; c = c->d_sib_next){
    if(c->d_vnode == vp)
      return dget(c);
  }
  return 0;
}

struct dentry *
d_add(struct dentry *parent, const char *name, uint len, struct vnode *vp)
{
  if(parent == 0 || parent->d_mnt == 0 || name == 0 ||
     len == 0 || len > FS_MAXNAME || vp == 0)
    return 0;

  // Enforce single hashed dentry per directory vnode on all filesystems, and
  // coalesce case / 8.3 short-name aliases to one canonical dentry on FAT32.
  if(vp->type == T_DIR || parent->d_mnt->fstype == FS_FAT32){
    struct dentry *alias = d_find_vnode_child(parent, vp);
    if(alias != 0)
      return alias;
  }

  struct dentry *existing = d_lookup_child(parent, name, len);
  if(existing != 0)
    return existing;

  struct dentry *d = d_alloc_slot();
  if(d == 0)
    return 0;

  d->d_valid = 1;
  d->d_namelen = (uint8)len;
  d->d_flags = 0;
  d->d_ref = 1;
  d->d_mnt = parent->d_mnt;
  d->d_mnt_gen = vfs_eff_gen(parent->d_mnt);
  d->d_vnode = vdup(vp);
  memmove(d->d_name, name, len);
  d->d_name[len] = '\0';
  d_attach_child(parent, d);
  return d;
}

void
d_drop_ext(struct dentry *d, int send_forget)
{
  if(d == 0 || !d->d_valid)
    return;

  d->d_flags &= (uint8)~DFLAGS_ROOT;
  struct dentry *old_parent = d_detach_parent_edge(d);

  if(d->d_ref == 0){
    d_lru_remove(d);
    struct vnode *vp = d->d_vnode;
    memset(d, 0, sizeof(*d));
    if(vp != 0)
      vput_ext(vp, send_forget);
  }

  if(old_parent != 0)
    dput_ext(old_parent, send_forget);
}

void
d_drop(struct dentry *d)
{
  d_drop_ext(d, 1);
}

void
d_reparent(struct dentry *child, struct dentry *new_parent)
{
  if(child == 0 || new_parent == 0 || !child->d_valid || !new_parent->d_valid)
    return;

  struct dentry *old_parent = d_detach_parent_edge(child);
  d_attach_child(new_parent, child);
  if(old_parent != 0)
    dput_ext(old_parent, 0);
}

int
d_shrink_mount(struct mount *mnt, int send_forget)
{
  if(mnt == 0)
    return 0;

  d_ensure_init();
  int evicted = 0;
  for(;;){
    struct dentry *victim = 0;
    for(struct dentry *d = dentry_lru_head.d_lru_prev;
        d != &dentry_lru_head;
        d = d->d_lru_prev){
      if(d->d_mnt == mnt){
        victim = d;
        break;
      }
    }
    if(victim == 0)
      break;
    evicted += d_kill_leaf_cascade(victim, send_forget, 0);
  }
  return evicted;
}

int
d_subtree_has_mount(const struct dentry *root)
{
  if(root == 0 || !root->d_valid)
    return 0;

  const struct dentry *cur = root;
  for(;;){
    if(cur->d_mounted != 0 && cur->d_mounted->state != MOUNT_FREE)
      return 1;
    if(cur->d_children != 0){
      cur = cur->d_children;
      continue;
    }
    while(cur != root && cur->d_sib_next == 0)
      cur = cur->d_parent;
    if(cur == root)
      break;
    cur = cur->d_sib_next;
  }
  return 0;
}

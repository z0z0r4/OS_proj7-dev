// SPDX-License-Identifier: BSD-2-Clause
//
// FAT32 filesystem backend.
// Owns its private fat32_node pool with explicitly named cluster/dirent fields
// (eliminating all magic addrs[] indices and VFS reverse callbacks).

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "vfs.h"

#define FAT32_SIG0           0x55
#define FAT32_SIG1           0xAA
#define FAT32_ROOT_INO       2
#define FAT32_EOC            0x0ffffff8
#define FAT32_MASK           0x0fffffff
#define FAT32_FILE_INO_BIT   0x40000000U
#define FAT32_MAX_LFN_SLOTS  20

#define FAT32_ATTR_VOL   0x08
#define FAT32_ATTR_DIR   0x10
#define FAT32_ATTR_ARCH  0x20
#define FAT32_ATTR_LFN   0x0f

#define BPB_BYTSPERSEC   11
#define BPB_SECPERCLUS   13
#define BPB_RSVDSECCNT   14
#define BPB_NUMFATS      16
#define BPB_ROOTENTCNT   17
#define BPB_TOTSEC16     19
#define BPB_FATSZ16      22
#define BPB_TOTSEC32     32
#define BPB_FATSZ32      36
#define BPB_ROOTCLUS     44
#define BPB_FSTYPE       82
#define BPB_BOOTSIG      510

struct fat32_fs {
  int used;
  uint dev;
  uint bytes_per_sec;
  uint sec_per_clus;
  uint cluster_size;
  uint rsvd_sec;
  uint num_fats;
  uint fat_sz;
  uint total_sec;
  uint root_clus;
  uint data_sec;
  uint data_start_sec;
  uint nclus;
  uint next_free;
  // Serializes FAT allocation and free paths (including next_free hint)
  // across CPUs. Only ever taken after vnode locks and before buffer locks.
  struct sleeplock lock;
};

struct fat32_dirent {
  uchar name[11];
  uchar attr;
  uchar ntres;
  uchar crt_time_tenth;
  ushort crt_time;
  ushort crt_date;
  ushort access_date;
  ushort clus_hi;
  ushort write_time;
  ushort write_date;
  ushort clus_lo;
  uint size;
} __attribute__((packed));

struct fat32_lfn_dirent {
  uchar ord;
  ushort name1[5];
  uchar attr;
  uchar type;
  uchar cksum;
  ushort name2[6];
  ushort first_clus_lo;
  ushort name3[2];
} __attribute__((packed));

// FAT32-private in-memory node state attached via vp->fs_private.
struct fat32_node {
  int used;
  short nlink;
  uint size;
  uint first_clus;       // Head cluster of FAT chain (0 for empty file)
  uint dirent_off;       // Byte offset of 8.3 dirent on disk (0 for root/unlinked)
  uint cache_clus_idx;   // Last walked cluster index for O(1) sequential I/O
  uint cache_clus_no;    // Cluster number at cache_clus_idx
};

static struct fat32_fs fat32fs;
static struct {
  struct spinlock lock;
  struct fat32_node nodes[NINODE];
} fat32_ntable;

static struct vnode_ops fat32_vnode_ops;
static struct fs_ops fat32_fs_ops;

static inline struct fat32_node *
fat32_priv(struct vnode *vp)
{
  return (struct fat32_node *)vp->fs_private;
}

static struct fat32_node *
fat32_node_alloc(void)
{
  acquire(&fat32_ntable.lock);
  for(int i = 0; i < NINODE; i++){
    if(!fat32_ntable.nodes[i].used){
      memset(&fat32_ntable.nodes[i], 0, sizeof(fat32_ntable.nodes[i]));
      fat32_ntable.nodes[i].used = 1;
      release(&fat32_ntable.lock);
      return &fat32_ntable.nodes[i];
    }
  }
  release(&fat32_ntable.lock);
  return 0;
}

static void
fat32_node_free(struct fat32_node *fn)
{
  if(fn == 0)
    return;
  acquire(&fat32_ntable.lock);
  memset(fn, 0, sizeof(*fn));
  release(&fat32_ntable.lock);
}

static ushort
fat32_get16(uchar *p)
{
  return p[0] | (p[1] << 8);
}

static uint
fat32_get32(uchar *p)
{
  return (uint)p[0] | ((uint)p[1] << 8) |
         ((uint)p[2] << 16) | ((uint)p[3] << 24);
}

static void
fat32_put32(uchar *p, uint v)
{
  p[0] = v & 0xff;
  p[1] = (v >> 8) & 0xff;
  p[2] = (v >> 16) & 0xff;
  p[3] = (v >> 24) & 0xff;
}

static uint
fat32_min(uint a, uint b)
{
  return a < b ? a : b;
}

static int
fat32_is_power2(uint n)
{
  return n != 0 && (n & (n - 1)) == 0;
}

static int
fat32_check_type(uchar *boot)
{
  return boot[BPB_FSTYPE + 0] == 'F' &&
         boot[BPB_FSTYPE + 1] == 'A' &&
         boot[BPB_FSTYPE + 2] == 'T' &&
         boot[BPB_FSTYPE + 3] == '3' &&
         boot[BPB_FSTYPE + 4] == '2';
}

static uint
fat32_clus_offset(struct fat32_fs *fs, uint clus)
{
  return (fs->data_start_sec + (clus - 2) * fs->sec_per_clus) *
         fs->bytes_per_sec;
}

static uint
fat32_fat_offset(struct fat32_fs *fs, int fatno, uint clus)
{
  return (fs->rsvd_sec + fatno * fs->fat_sz) * fs->bytes_per_sec + clus * 4;
}

static int
fat32_is_eoc(uint v)
{
  return (v & FAT32_MASK) >= FAT32_EOC;
}

static uint
fat32_first_cluster(struct fat32_dirent *de)
{
  return ((uint)de->clus_hi << 16) | de->clus_lo;
}

static void
fat32_set_cluster(struct fat32_dirent *de, uint clus)
{
  de->clus_hi = clus >> 16;
  de->clus_lo = clus & 0xffff;
}

static int
fat32_read_fat(struct fat32_fs *fs, uint clus, uint *val)
{
  uchar buf[4];

  if(clus < 2 || clus > fs->nclus + 1)
    return -1;
  if(block_read_bytes(fs->dev, fat32_fat_offset(fs, 0, clus),
                      buf, sizeof(buf)) != sizeof(buf))
    return -1;
  *val = fat32_get32(buf) & FAT32_MASK;
  return 0;
}

static int
fat32_write_fat(struct fat32_fs *fs, uint clus, uint val)
{
  uchar buf[4];
  int i;

  if(clus < 2 || clus > fs->nclus + 1)
    return -1;
  fat32_put32(buf, val & FAT32_MASK);
  for(i = 0; i < fs->num_fats; i++){
    if(block_write_bytes(fs->dev, fat32_fat_offset(fs, i, clus),
                         buf, sizeof(buf)) != sizeof(buf))
      return -1;
  }
  return 0;
}

static int
fat32_zero_cluster(struct fat32_fs *fs, uint clus)
{
  uchar zero[BSIZE];
  uint off, n;

  if(clus < 2 || clus > fs->nclus + 1)
    return -1;
  memset(zero, 0, sizeof(zero));
  for(off = 0; off < fs->cluster_size; off += n){
    n = fat32_min(BSIZE, fs->cluster_size - off);
    if(block_write_bytes(fs->dev, fat32_clus_offset(fs, clus) + off,
                         zero, n) != n)
      return -1;
  }
  return 0;
}

// Caller must hold fs->lock.
static uint
fat32_alloc_cluster_locked(struct fat32_fs *fs)
{
  uint clus, val, start;

  start = fs->next_free;
  if(start < 2 || start > fs->nclus + 1)
    start = 2;
  clus = start;
  for(;;){
    if(fat32_read_fat(fs, clus, &val) < 0)
      return 0;
    if(val == 0){
      if(fat32_write_fat(fs, clus, FAT32_EOC) < 0)
        return 0;
      if(fat32_zero_cluster(fs, clus) < 0){
        fat32_write_fat(fs, clus, 0);
        return 0;
      }
      fs->next_free = clus + 1;
      return clus;
    }
    clus++;
    if(clus > fs->nclus + 1)
      clus = 2;
    if(clus == start)
      return 0;
  }
}

static uint
fat32_alloc_cluster(struct fat32_fs *fs)
{
  uint clus;

  acquiresleep(&fs->lock);
  clus = fat32_alloc_cluster_locked(fs);
  releasesleep(&fs->lock);
  return clus;
}

static uint
fat32_append_cluster(struct fat32_fs *fs, uint prev_clus)
{
  uint newclus;

  acquiresleep(&fs->lock);
  newclus = fat32_alloc_cluster_locked(fs);
  if(newclus == 0){
    releasesleep(&fs->lock);
    return 0;
  }
  if(fat32_write_fat(fs, prev_clus, newclus) < 0){
    fat32_write_fat(fs, newclus, 0);
    if(newclus < fs->next_free)
      fs->next_free = newclus;
    releasesleep(&fs->lock);
    return 0;
  }
  releasesleep(&fs->lock);
  return newclus;
}

static void
fat32_free_after(struct fat32_fs *fs, uint first)
{
  uint next, cur, hops = 0;

  if(first < 2)
    return;
  if(fat32_read_fat(fs, first, &cur) < 0)
    return;
  fat32_write_fat(fs, first, FAT32_EOC);

  while(!fat32_is_eoc(cur) && cur >= 2){
    if(++hops > fs->nclus)
      break;
    if(fat32_read_fat(fs, cur, &next) < 0)
      break;
    fat32_write_fat(fs, cur, 0);
    if(cur < fs->next_free)
      fs->next_free = cur;
    cur = next;
  }
}

static void
fat32_free_chain(struct fat32_fs *fs, uint first)
{
  acquiresleep(&fs->lock);
  fat32_free_after(fs, first);
  if(first >= 2){
    fat32_write_fat(fs, first, 0);
    if(first < fs->next_free)
      fs->next_free = first;
  }
  releasesleep(&fs->lock);
}

static uint
fat32_cluster_at_locked(struct vnode *vp, uint index, int alloc)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_node *fn = fat32_priv(vp);
  uint clus, next, cur, hops = 0;

  if(fn->cache_clus_no >= 2 && fn->cache_clus_idx <= index){
    clus = fn->cache_clus_no;
    cur = fn->cache_clus_idx;
  } else {
    clus = fn->first_clus;
    cur = 0;
  }
  if(clus < 2)
    return 0;

  while(cur < index){
    if(++hops > fs->nclus)
      return 0;
    if(fat32_read_fat(fs, clus, &next) < 0)
      return 0;
    if(fat32_is_eoc(next)){
      if(!alloc)
        return 0;
      next = fat32_append_cluster(fs, clus);
      if(next == 0)
        return 0;
    }
    clus = next;
    cur++;
  }

  fn->cache_clus_idx = cur;
  fn->cache_clus_no = clus;
  return clus;
}

static int
fat32_is_valid_entry(struct fat32_dirent *de)
{
  if(de->name[0] == 0x00 || de->name[0] == 0xe5)
    return 0;
  if((de->attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN)
    return 0;
  if(de->attr & FAT32_ATTR_VOL)
    return 0;
  return 1;
}

static char
fat32_toupper(char c)
{
  if(c >= 'a' && c <= 'z')
    return c - 'a' + 'A';
  return c;
}

static char
fat32_tolower(char c)
{
  if(c >= 'A' && c <= 'Z')
    return c - 'A' + 'a';
  return c;
}

static int
fat32_name83(char *name, uchar out[11])
{
  int i, j;

  memset(out, ' ', 11);
  if(name[0] == 0)
    return -1;

  for(i = 0; name[i] && name[i] != '.'; i++){
    if(i >= 8 || name[i] == '/' || name[i] == ' ')
      return -1;
    out[i] = fat32_toupper(name[i]);
  }
  if(i == 0)
    return -1;

  if(name[i] == '.'){
    i++;
    for(j = 0; name[i]; i++, j++){
      if(j >= 3 || name[i] == '/' || name[i] == '.' || name[i] == ' ')
        return -1;
      out[8 + j] = fat32_toupper(name[i]);
    }
    if(j == 0)
      return -1;
  }
  return 0;
}

static void
fat32_name_from83(struct fat32_dirent *de, char *name)
{
  int i, n = 0;

  for(i = 0; i < 8 && de->name[i] != ' '; i++)
    name[n++] = fat32_tolower(de->name[i]);
  if(de->name[8] != ' '){
    name[n++] = '.';
    for(i = 8; i < 11 && de->name[i] != ' '; i++)
      name[n++] = fat32_tolower(de->name[i]);
  }
  name[n] = 0;
}

static void
fat32_fill_vnode(struct vnode *vp, struct fat32_node *fn,
                 struct fat32_dirent *de, uint entry_off)
{
  vp->type = (de->attr & FAT32_ATTR_DIR) ? T_DIR : T_FILE;
  vp->major = 0;
  vp->minor = 0;
  fn->nlink = 1;
  fn->size = (vp->type == T_DIR) ? 0 : de->size;
  fn->first_clus = fat32_first_cluster(de);
  fn->dirent_off = entry_off;
  fn->cache_clus_idx = 0;
  fn->cache_clus_no = 0;
  vp->fs_private = fn;
  __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
}

static struct vnode *
fat32_vget(struct mount *mnt, struct fat32_dirent *de, uint entry_off)
{
  struct fat32_fs *fs = (struct fat32_fs *)mnt->fs_private;
  struct fat32_node *fn;
  struct vnode *vp;
  uint clus, inum;

  clus = fat32_first_cluster(de);
  if(de->attr & FAT32_ATTR_DIR){
    if(clus < 2 || clus > fs->nclus + 1)
      return 0;
    if(mnt->root != 0 && clus == fs->root_clus)
      return vdup(mnt->root);
    inum = clus;
  } else {
    // Key regular files by their unique directory-entry offset so
    // allocating the first cluster of a 0-byte file never changes inum.
    if(entry_off == 0 || (clus != 0 && (clus < 2 || clus > fs->nclus + 1)))
      return 0;
    inum = FAT32_FILE_INO_BIT | (entry_off >> 5);
  }

  vp = vget(mnt, inum);
  if(vp == 0)
    return 0;

  if(__atomic_load_n(&vp->valid, __ATOMIC_ACQUIRE))
    return vp;

  vlock(vp);
  if(!vp->valid){
    fn = fat32_node_alloc();
    if(fn == 0){
      vunlock(vp);
      vput(vp);
      return 0;
    }
    fat32_fill_vnode(vp, fn, de, entry_off);
  }
  vunlock(vp);
  return vp;
}

static struct vnode *
fat32_root_vnode(struct mount *mnt)
{
  struct fat32_fs *fs = (struct fat32_fs *)mnt->fs_private;
  struct fat32_node *fn;
  struct vnode *vp;

  vp = vget(mnt, fs->root_clus);
  if(vp == 0)
    return 0;

  vlock(vp);
  if(!vp->valid){
    fn = fat32_node_alloc();
    if(fn == 0){
      vunlock(vp);
      vput(vp);
      return 0;
    }
    vp->type = T_DIR;
    vp->major = 0;
    vp->minor = 0;
    fn->nlink = 1;
    fn->size = 0;
    fn->first_clus = fs->root_clus;
    fn->dirent_off = 0;
    fn->cache_clus_idx = 0;
    fn->cache_clus_no = 0;
    vp->fs_private = fn;
    __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
  }
  vunlock(vp);
  return vp;
}

static int
fat32_read_entry(struct fat32_fs *fs, uint off, struct fat32_dirent *de)
{
  return block_read_bytes(fs->dev, off, (uchar *)de, sizeof(*de)) ==
         sizeof(*de) ? 0 : -1;
}

static int
fat32_write_entry(struct fat32_fs *fs, uint off, struct fat32_dirent *de)
{
  return block_write_bytes(fs->dev, off, (uchar *)de, sizeof(*de)) ==
         sizeof(*de) ? 0 : -1;
}

static int
fat32_find_entry(struct fat32_fs *fs, uint dir_clus, uchar name83[11],
                 struct fat32_dirent *out, uint *entry_off)
{
  struct fat32_dirent de;
  uint clus, next, pos, off, hops = 0;

  clus = dir_clus;
  while(clus >= 2){
    if(++hops > fs->nclus)
      return -1;
    for(pos = 0; pos < fs->cluster_size; pos += sizeof(de)){
      off = fat32_clus_offset(fs, clus) + pos;
      if(fat32_read_entry(fs, off, &de) < 0)
        return -1;
      if(de.name[0] == 0x00)
        return -1;
      if(fat32_is_valid_entry(&de) && memcmp(de.name, name83, 11) == 0){
        if(out)
          *out = de;
        if(entry_off)
          *entry_off = off;
        return 0;
      }
    }
    if(fat32_read_fat(fs, clus, &next) < 0 || fat32_is_eoc(next))
      break;
    clus = next;
  }
  return -1;
}

static int
fat32_find_free_entry(struct fat32_fs *fs, uint dir_clus, uint *entry_off)
{
  struct fat32_dirent de;
  uint clus, next, pos, off, newclus, hops = 0;

  clus = dir_clus;
  while(clus >= 2){
    if(++hops > fs->nclus)
      return -1;
    for(pos = 0; pos < fs->cluster_size; pos += sizeof(de)){
      off = fat32_clus_offset(fs, clus) + pos;
      if(fat32_read_entry(fs, off, &de) < 0)
        return -1;
      if(de.name[0] == 0x00 || de.name[0] == 0xe5){
        *entry_off = off;
        return 0;
      }
    }
    if(fat32_read_fat(fs, clus, &next) < 0)
      return -1;
    if(fat32_is_eoc(next))
      break;
    clus = next;
  }

  newclus = fat32_append_cluster(fs, clus);
  if(newclus == 0)
    return -1;
  *entry_off = fat32_clus_offset(fs, newclus);
  return 0;
}

static int
fat32_remove_entry(struct fat32_fs *fs, uint entry_off)
{
  struct fat32_dirent de;

  if(entry_off == 0)
    return -1;
  if(fat32_read_entry(fs, entry_off, &de) < 0)
    return -1;
  de.name[0] = 0xe5;
  return fat32_write_entry(fs, entry_off, &de);
}

static int
fat32_add_entry(struct fat32_fs *fs, uint dir_clus, uchar name83[11],
                uchar attr, uint clus, uint size, uint *entry_off)
{
  struct fat32_dirent de;

  if(fat32_find_free_entry(fs, dir_clus, entry_off) < 0)
    return -1;

  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, 11);
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = size;
  return fat32_write_entry(fs, *entry_off, &de);
}

static int
fat32_sync_node_locked(struct vnode *vp)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_node *fn = fat32_priv(vp);
  struct fat32_dirent de;

  if(fn->dirent_off == 0 || fn->nlink == 0)
    return 0;
  if(fat32_read_entry(fs, fn->dirent_off, &de) < 0)
    return -1;
  de.size = vp->type == T_DIR ? 0 : fn->size;
  fat32_set_cluster(&de, fn->first_clus);
  return fat32_write_entry(fs, fn->dirent_off, &de);
}

static int
fat32_parse_bpb(uchar *boot, struct fat32_fs *fs)
{
  uint root_entries, fat16, total16;
  uint64 data_start, fat_bytes, needed, total_bytes;

  if(boot[BPB_BOOTSIG] != FAT32_SIG0 || boot[BPB_BOOTSIG + 1] != FAT32_SIG1)
    return -1;
  if(!fat32_check_type(boot))
    return -1;

  memset(fs, 0, sizeof(*fs));
  fs->bytes_per_sec = fat32_get16(boot + BPB_BYTSPERSEC);
  fs->sec_per_clus = boot[BPB_SECPERCLUS];
  fs->rsvd_sec = fat32_get16(boot + BPB_RSVDSECCNT);
  fs->num_fats = boot[BPB_NUMFATS];
  fs->total_sec = fat32_get32(boot + BPB_TOTSEC32);
  fs->fat_sz = fat32_get32(boot + BPB_FATSZ32);
  fs->root_clus = fat32_get32(boot + BPB_ROOTCLUS);

  root_entries = fat32_get16(boot + BPB_ROOTENTCNT);
  total16 = fat32_get16(boot + BPB_TOTSEC16);
  fat16 = fat32_get16(boot + BPB_FATSZ16);

  if(fs->bytes_per_sec != 512)
    return -1;
  if(!fat32_is_power2(fs->sec_per_clus) || fs->sec_per_clus > 128)
    return -1;
  if(fs->rsvd_sec == 0 || fs->num_fats == 0 ||
     fs->fat_sz == 0 || fs->total_sec == 0 ||
     fs->root_clus < FAT32_ROOT_INO)
    return -1;
  if(root_entries != 0 || total16 != 0 || fat16 != 0)
    return -1;

  total_bytes = (uint64)fs->total_sec * fs->bytes_per_sec;
  if(total_bytes > 0xffffffffULL)
    return -1;
  data_start = (uint64)fs->rsvd_sec + (uint64)fs->num_fats * fs->fat_sz;
  if(data_start >= fs->total_sec)
    return -1;

  fs->data_start_sec = (uint)data_start;
  fs->data_sec = fs->total_sec - fs->data_start_sec;
  fs->cluster_size = fs->bytes_per_sec * fs->sec_per_clus;
  fs->nclus = fs->data_sec / fs->sec_per_clus;
  if(fs->cluster_size == 0 || fs->nclus == 0)
    return -1;
  if(fs->root_clus > fs->nclus + 1)
    return -1;

  fat_bytes = (uint64)fs->fat_sz * fs->bytes_per_sec;
  needed = ((uint64)fs->nclus + 2) * 4;
  if(fat_bytes < needed)
    return -1;
  return 0;
}

static int
fat32_mount(struct mount *mnt)
{
  uchar boot[BSIZE];
  struct fat32_fs fs;

  if(fat32fs.used)
    return -1;

  if(block_read_bytes(mnt->dev, 0, boot, sizeof(boot)) != sizeof(boot))
    return -1;
  if(fat32_parse_bpb(boot, &fs) < 0)
    return -1;

  initlock(&fat32_ntable.lock, "fat32_ntable");
  memset(fat32_ntable.nodes, 0, sizeof(fat32_ntable.nodes));

  fat32fs = fs;
  fat32fs.used = 1;
  fat32fs.dev = mnt->dev;
  fat32fs.next_free = 2;
  initsleeplock(&fat32fs.lock, "fat32fs");

  mnt->vops = &fat32_vnode_ops;
  mnt->fs_private = &fat32fs;
  mnt->root = fat32_root_vnode(mnt);
  if(mnt->root == 0){
    memset(&fat32fs, 0, sizeof(fat32fs));
    mnt->fs_private = 0;
    mnt->vops = 0;
    return -1;
  }

  return 0;
}

static void
fat32_unmount(struct mount *mnt)
{
  memset(&fat32fs, 0, sizeof(fat32fs));
  memset(fat32_ntable.nodes, 0, sizeof(fat32_ntable.nodes));
  mnt->fs_private = 0;
  mnt->vops = 0;
}

// ---- FAT32 long file name (LFN) read support ----

struct fat32_lfn {
  int expect;
  int ready;
  uchar cksum;
  int endpos;
  char name[DIRSIZ];
  uint slot_offs[FAT32_MAX_LFN_SLOTS];
  int slot_cnt;
};

struct fat32_entry_loc {
  struct fat32_dirent de;
  uint entry_off;
  uint lfn_offs[FAT32_MAX_LFN_SLOTS];
  int lfn_cnt;
};

static uchar
fat32_lfn_checksum(uchar *name83)
{
  uchar sum = 0;
  int i;

  for(i = 0; i < 11; i++)
    sum = ((sum & 1) << 7) + (sum >> 1) + name83[i];
  return sum;
}

static ushort
fat32_lfn_char(const struct fat32_lfn_dirent *lde, int i)
{
  if(i < 5)
    return lde->name1[i];
  if(i < 11)
    return lde->name2[i - 5];
  return lde->name3[i - 11];
}

static void
fat32_lfn_reset(struct fat32_lfn *st)
{
  st->expect = 0;
  st->ready = 0;
  st->slot_cnt = 0;
}

static void
fat32_lfn_feed(struct fat32_lfn *st, struct fat32_dirent *de, uint slot_off)
{
  const struct fat32_lfn_dirent *lde = (const struct fat32_lfn_dirent *)de;
  int seq, i, pos;
  ushort w;

  seq = lde->ord & 0x3F;
  if(seq < 1 || seq > FAT32_MAX_LFN_SLOTS){
    fat32_lfn_reset(st);
    return;
  }
  if(lde->ord & 0x40){
    st->expect = seq;
    st->ready = 0;
    st->cksum = lde->cksum;
    st->endpos = seq * 13;
    st->slot_cnt = 0;
    memset(st->name, 0, sizeof(st->name));
  } else if(st->expect == 0 || seq != st->expect || lde->cksum != st->cksum){
    fat32_lfn_reset(st);
    return;
  }

  if(st->slot_cnt < FAT32_MAX_LFN_SLOTS)
    st->slot_offs[st->slot_cnt++] = slot_off;

  for(i = 0; i < 13; i++){
    pos = (seq - 1) * 13 + i;
    w = fat32_lfn_char(lde, i);
    if(w == 0x0000 || w == 0xFFFF){
      if(pos < st->endpos)
        st->endpos = pos;
      continue;
    }
    if(pos < DIRSIZ && pos < st->endpos)
      st->name[pos] = w < 0x80 ? w : '?';
  }

  if(seq == 1){
    st->expect = 0;
    st->ready = 1;
  } else {
    st->expect = seq - 1;
  }
}

static int
fat32_lfn_take(struct fat32_lfn *st, struct fat32_dirent *de,
               char *name, int *len, uint *lfn_offs, int *lfn_cnt)
{
  int ok;

  ok = st->ready && st->cksum == fat32_lfn_checksum(de->name);
  if(ok){
    memmove(name, st->name, DIRSIZ);
    *len = st->endpos;
    if(lfn_offs && lfn_cnt){
      memmove(lfn_offs, st->slot_offs, st->slot_cnt * sizeof(uint));
      *lfn_cnt = st->slot_cnt;
    }
  } else {
    *len = 0;
    if(lfn_cnt)
      *lfn_cnt = 0;
  }
  fat32_lfn_reset(st);
  return ok;
}

static int
fat32_lfn_match(char *query, int qlen, char *lname, int llen)
{
  int i;

  if(llen <= DIRSIZ){
    if(qlen != llen)
      return 0;
  } else {
    if(qlen != DIRSIZ)
      return 0;
    llen = DIRSIZ;
  }
  for(i = 0; i < llen; i++)
    if(fat32_tolower(query[i]) != fat32_tolower(lname[i]))
      return 0;
  return 1;
}

static int
fat32_namelen(char *name)
{
  int len;

  for(len = 0; len < DIRSIZ && name[len]; len++)
    ;
  return len;
}

static int
fat32_locate_entry_locked(struct vnode *dp, char *name,
                          struct fat32_entry_loc *out)
{
  struct fat32_fs *fs = (struct fat32_fs *)dp->mnt->fs_private;
  struct fat32_dirent de;
  struct fat32_lfn st;
  struct fat32_entry_loc alias_loc;
  uchar name83[11];
  char lname[DIRSIZ];
  uint clus, next, pos, off, hops = 0;
  uint lfn_offs[FAT32_MAX_LFN_SLOTS];
  int lfn_cnt = 0, llen = 0, qlen, has_name83, has_lfn, has_alias = 0;

  if(dp->type != T_DIR)
    return -1;

  qlen = fat32_namelen(name);
  has_name83 = (fat32_name83(name, name83) == 0);
  memset(&st, 0, sizeof(st));
  clus = fat32_priv(dp)->first_clus;
  while(clus >= 2){
    if(++hops > fs->nclus)
      return -1;
    for(pos = 0; pos < fs->cluster_size; pos += sizeof(de)){
      off = fat32_clus_offset(fs, clus) + pos;
      if(fat32_read_entry(fs, off, &de) < 0)
        return -1;
      if(de.name[0] == 0x00)
        goto done;
      if(de.name[0] == 0xe5){
        fat32_lfn_reset(&st);
        continue;
      }
      if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN){
        fat32_lfn_feed(&st, &de, off);
        continue;
      }
      if(de.attr & FAT32_ATTR_VOL){
        fat32_lfn_reset(&st);
        continue;
      }
      has_lfn = fat32_lfn_take(&st, &de, lname, &llen, lfn_offs, &lfn_cnt);
      if((has_name83 && memcmp(de.name, name83, 11) == 0) ||
         (has_lfn && llen <= DIRSIZ &&
          fat32_lfn_match(name, qlen, lname, llen))){
        if(out){
          out->de = de;
          out->entry_off = off;
          out->lfn_cnt = lfn_cnt;
          if(lfn_cnt > 0)
            memmove(out->lfn_offs, lfn_offs, lfn_cnt * sizeof(uint));
        }
        return 0;
      }
      if(!has_alias && has_lfn && llen > DIRSIZ &&
         fat32_lfn_match(name, qlen, lname, llen)){
        has_alias = 1;
        alias_loc.de = de;
        alias_loc.entry_off = off;
        alias_loc.lfn_cnt = lfn_cnt;
        if(lfn_cnt > 0)
          memmove(alias_loc.lfn_offs, lfn_offs, lfn_cnt * sizeof(uint));
      }
    }
    if(fat32_read_fat(fs, clus, &next) < 0 || fat32_is_eoc(next))
      break;
    clus = next;
  }

done:
  if(has_alias){
    if(out)
      *out = alias_loc;
    return 0;
  }
  return -1;
}

static int
fat32_readdir_locked(struct vnode *vp, int user_dst, uint64 dst,
                     uint *off, uint n)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct dirent xde;
  struct fat32_dirent de;
  struct fat32_lfn lst;
  char name[DIRSIZ];
  char lname[DIRSIZ];
  uint cur, tot = 0, clus, pos, deoff;
  int llen = 0, has_lfn;

  if(n < sizeof(xde))
    return 0;

  cur = *off;
  if(cur % sizeof(de) != 0)
    return 0;

  memset(&lst, 0, sizeof(lst));
  while(tot + sizeof(xde) <= n){
    clus = fat32_cluster_at_locked(vp, cur / fs->cluster_size, 0);
    if(clus < 2)
      break;
    pos = cur % fs->cluster_size;
    for(; pos < fs->cluster_size && tot + sizeof(xde) <= n; pos += sizeof(de)){
      deoff = fat32_clus_offset(fs, clus) + pos;
      if(fat32_read_entry(fs, deoff, &de) < 0)
        return tot ? (int)tot : -1;
      if(de.name[0] == 0x00){
        *off = cur;
        return tot;
      }
      cur += sizeof(de);
      if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN &&
         de.name[0] != 0xe5){
        fat32_lfn_feed(&lst, &de, deoff);
        continue;
      }
      if(!fat32_is_valid_entry(&de)){
        fat32_lfn_reset(&lst);
        continue;
      }
      has_lfn = fat32_lfn_take(&lst, &de, lname, &llen, 0, 0);
      uint fclus = fat32_first_cluster(&de);
      memset(&xde, 0, sizeof(xde));
      xde.inum = (ushort)(fclus ? fclus : ((deoff >> 5) | 1));
      if(xde.inum == 0)
        xde.inum = 1;
      if(has_lfn)
        memmove(xde.name, lname, fat32_min(llen, DIRSIZ));
      else {
        fat32_name_from83(&de, name);
        memmove(xde.name, name, fat32_min(strlen(name), DIRSIZ));
      }
      if(either_copyout(user_dst, dst + tot, (char *)&xde, sizeof(xde)) < 0)
        return tot ? (int)tot : -1;
      tot += sizeof(xde);
      *off = cur;
    }
  }
  if(tot == 0)
    *off = cur;
  return tot;
}

static int
fat32_is_dir_empty_locked(struct vnode *vp)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_dirent de;
  uint clus, next, pos, off, hops = 0;

  clus = fat32_priv(vp)->first_clus;
  while(clus >= 2){
    if(++hops > fs->nclus)
      return 0;
    for(pos = 0; pos < fs->cluster_size; pos += sizeof(de)){
      off = fat32_clus_offset(fs, clus) + pos;
      if(fat32_read_entry(fs, off, &de) < 0)
        return 0;
      if(de.name[0] == 0x00)
        return 1;
      if(!fat32_is_valid_entry(&de))
        continue;
      if(!(de.name[0] == '.' && de.name[1] == ' ') &&
         !(de.name[0] == '.' && de.name[1] == '.' && de.name[2] == ' '))
        return 0;
    }
    if(fat32_read_fat(fs, clus, &next) < 0 || fat32_is_eoc(next))
      break;
    clus = next;
  }

  return 1;
}

// ---- vnode_ops implementations (all called UNLOCKED) ----

static int
fat32_readdir(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  int r;

  vlock(vp);
  r = fat32_readdir_locked(vp, user_dst, dst, off, n);
  vunlock(vp);
  return r;
}

static int
fat32_read(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_node *fn;
  uchar buf[BSIZE];
  uint want, clus, m;

  vlock(vp);
  if(vp->type == T_DIR){
    uint cur = off;
    int r = fat32_readdir_locked(vp, user_dst, dst, &cur, n);
    vunlock(vp);
    return r;
  }

  fn = fat32_priv(vp);
  if(off > fn->size || off + n < off){
    vunlock(vp);
    return 0;
  }
  if(off + n > fn->size)
    n = fn->size - off;

  for(want = 0; want < n; want += m, off += m, dst += m){
    clus = fat32_cluster_at_locked(vp, off / fs->cluster_size, 0);
    m = fat32_min(n - want, fs->cluster_size - off % fs->cluster_size);
    m = fat32_min(m, BSIZE);
    if(clus == 0){
      memset(buf, 0, m);
    } else if(block_read_bytes(fs->dev,
                               fat32_clus_offset(fs, clus) + off % fs->cluster_size,
                               buf, m) != m){
      vunlock(vp);
      return -1;
    }
    if(either_copyout(user_dst, dst, (char *)buf, m) < 0){
      vunlock(vp);
      return -1;
    }
  }

  vunlock(vp);
  return want;
}

static int
fat32_write(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_node *fn;
  uchar buf[BSIZE];
  uint tot, m, clus;
  int err = 0;

  vlock(vp);
  fn = fat32_priv(vp);
  if(vp->type != T_FILE || off > fn->size || off + n < off){
    vunlock(vp);
    return -1;
  }

  for(tot = 0; tot < n; tot += m, off += m, src += m){
    m = fat32_min(n - tot, fs->cluster_size - off % fs->cluster_size);
    m = fat32_min(m, BSIZE);
    if(either_copyin((char *)buf, user_src, src, m) < 0){
      err = 1;
      break;
    }
    if(fn->first_clus == 0){
      clus = fat32_alloc_cluster(fs);
      if(clus == 0)
        break;
      fn->first_clus = clus;
      fn->cache_clus_idx = 0;
      fn->cache_clus_no = clus;
    }
    clus = fat32_cluster_at_locked(vp, off / fs->cluster_size, 1);
    if(clus == 0)
      break;
    if(block_write_bytes(fs->dev,
                         fat32_clus_offset(fs, clus) + off % fs->cluster_size,
                         buf, m) != m){
      err = 1;
      break;
    }
  }

  if(off > fn->size)
    fn->size = off;
  if(tot > 0 || !err){
    if(fat32_sync_node_locked(vp) < 0){
      vunlock(vp);
      return -1;
    }
  }
  vunlock(vp);
  if(err)
    return -1;
  return tot;
}

static void
fat32_stat(struct vnode *vp, struct stat *st)
{
  struct fat32_node *fn;

  vlock(vp);
  fn = fat32_priv(vp);
  st->dev = vp->dev;
  st->ino = vp->inum;
  st->type = vp->type;
  st->nlink = fn->nlink;
  st->size = fn->size;
  vunlock(vp);
}

// Pure content truncation (O_TRUNC). Retains first cluster (zeroed) for linked files.
static void
fat32_trunc(struct vnode *vp)
{
  struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
  struct fat32_node *fn;

  vlock(vp);
  fn = fat32_priv(vp);
  if(vp->type != T_FILE){
    vunlock(vp);
    return;
  }
  if(fn->first_clus >= 2){
    acquiresleep(&fs->lock);
    fat32_free_after(fs, fn->first_clus);
    releasesleep(&fs->lock);
    fat32_zero_cluster(fs, fn->first_clus);
  }
  fn->cache_clus_idx = 0;
  fn->cache_clus_no = 0;
  fn->size = 0;
  fat32_sync_node_locked(vp);
  vunlock(vp);
}

// Called by vput() when vp->ref drops to 0 on an unhashed vnode.
static void
fat32_evict(struct vnode *vp)
{
  struct fat32_node *fn = fat32_priv(vp);
  if(fn == 0)
    return;

  if(fn->nlink == 0){
    struct fat32_fs *fs = (struct fat32_fs *)vp->mnt->fs_private;
    vlock(vp);
    fat32_free_chain(fs, fn->first_clus);
    fn->first_clus = 0;
    fn->cache_clus_idx = 0;
    fn->cache_clus_no = 0;
    fn->size = 0;
    vunlock(vp);
  }

  vp->fs_private = 0;
  fat32_node_free(fn);
}

static struct vnode *
fat32_lookup(struct vnode *dp, char *name)
{
  struct fat32_fs *fs = (struct fat32_fs *)dp->mnt->fs_private;
  uchar name83[11];
  struct fat32_dirent de;
  struct fat32_entry_loc loc;
  uint entry_off;
  int found;

  if(namecmp(name, ".") == 0)
    return vdup(dp);

  if(namecmp(name, "..") == 0){
    memset(name83, ' ', sizeof(name83));
    name83[0] = '.';
    name83[1] = '.';
    vlock(dp);
    found = fat32_find_entry(fs, fat32_priv(dp)->first_clus,
                             name83, &de, &entry_off);
    vunlock(dp);
    if(found == 0){
      if(fat32_first_cluster(&de) == 0 && dp->mnt->root != 0)
        return vdup(dp->mnt->root);
      return fat32_vget(dp->mnt, &de, entry_off);
    }
    return vdup(dp);
  }

  vlock(dp);
  found = fat32_locate_entry_locked(dp, name, &loc);
  vunlock(dp);
  if(found < 0)
    return 0;
  return fat32_vget(dp->mnt, &loc.de, loc.entry_off);
}

static struct vnode *
fat32_create(struct vnode *dp, char *name, short type, short major, short minor,
             int open_existing)
{
  struct fat32_fs *fs = (struct fat32_fs *)dp->mnt->fs_private;
  struct fat32_dirent de;
  struct fat32_entry_loc loc;
  struct vnode *vp;
  uchar name83[11], dot[11], dotdot[11];
  uchar attr;
  uint clus, dir_clus, entry_off, dot_off;

  (void)major;
  (void)minor;

  vlock(dp);
  if(dp->type != T_DIR || fat32_priv(dp)->nlink < 1){
    vunlock(dp);
    return 0;
  }

  // Check existing entries (including LFN) before restricting new names to 8.3.
  if(fat32_locate_entry_locked(dp, name, &loc) == 0){
    vunlock(dp);
    if(open_existing && type == T_FILE && !(loc.de.attr & FAT32_ATTR_DIR))
      return fat32_vget(dp->mnt, &loc.de, loc.entry_off);
    return 0;
  }

  if(type != T_FILE && type != T_DIR){
    vunlock(dp);
    return 0;
  }
  if(fat32_name83(name, name83) < 0){
    vunlock(dp);
    return 0;
  }

  clus = fat32_alloc_cluster(fs);
  if(clus == 0){
    vunlock(dp);
    return 0;
  }

  dir_clus = fat32_priv(dp)->first_clus;
  attr = type == T_DIR ? FAT32_ATTR_DIR : FAT32_ATTR_ARCH;
  if(fat32_add_entry(fs, dir_clus, name83, attr, clus, 0, &entry_off) < 0){
    fat32_free_chain(fs, clus);
    vunlock(dp);
    return 0;
  }

  if(type == T_DIR){
    memset(dot, ' ', sizeof(dot));
    memset(dotdot, ' ', sizeof(dotdot));
    dot[0] = '.';
    dotdot[0] = '.';
    dotdot[1] = '.';
    if(fat32_add_entry(fs, clus, dot, FAT32_ATTR_DIR, clus, 0, &dot_off) < 0){
      fat32_remove_entry(fs, entry_off);
      fat32_free_chain(fs, clus);
      vunlock(dp);
      return 0;
    }
    uint dotdot_clus = (dir_clus == fs->root_clus) ? 0 : dir_clus;
    if(fat32_add_entry(fs, clus, dotdot, FAT32_ATTR_DIR, dotdot_clus, 0,
                       &dot_off) < 0){
      fat32_remove_entry(fs, entry_off);
      fat32_free_chain(fs, clus);
      vunlock(dp);
      return 0;
    }
  }

  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, sizeof(name83));
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = 0;

  vp = fat32_vget(dp->mnt, &de, entry_off);
  if(vp == 0){
    fat32_remove_entry(fs, entry_off);
    fat32_free_chain(fs, clus);
    vunlock(dp);
    return 0;
  }
  vunlock(dp);
  return vp;
}

static int
fat32_unlink(struct vnode *dp, char *name)
{
  struct fat32_fs *fs = (struct fat32_fs *)dp->mnt->fs_private;
  struct fat32_entry_loc loc;
  struct fat32_node *fn;
  struct vnode *vp;
  int i;

  vlock(dp);
  if(fat32_locate_entry_locked(dp, name, &loc) < 0){
    vunlock(dp);
    return -1;
  }

  vp = fat32_vget(dp->mnt, &loc.de, loc.entry_off);
  if(vp == 0 || vp == dp){
    vunlock(dp);
    if(vp)
      vput(vp);
    return -1;
  }

  vlock(vp);
  if(vp->type == T_DIR && !fat32_is_dir_empty_locked(vp)){
    vunlock(vp);
    vunlock(dp);
    vput(vp);
    return -1;
  }

  // Delete the 8.3 entry before its LFN slots so a crash never leaves
  // an orphaned short-name alias visible on disk.
  if(fat32_remove_entry(fs, loc.entry_off) < 0){
    vunlock(vp);
    vunlock(dp);
    vput(vp);
    return -1;
  }
  for(i = 0; i < loc.lfn_cnt; i++)
    fat32_remove_entry(fs, loc.lfn_offs[i]);

  // Clear dirent_off so subsequent writes to an open unlinked FD cannot
  // corrupt a reused directory slot; cluster chain release happens in
  // fat32_evict() once the last open reference goes away.
  fn = fat32_priv(vp);
  fn->dirent_off = 0;
  fn->nlink = 0;
  vunhash(vp);
  vunlock(vp);
  vunlock(dp);
  vput(vp);
  return 0;
}

static int
fat32_link(struct vnode *ip, struct vnode *dp, char *name)
{
  (void)ip;
  (void)dp;
  (void)name;
  return -1;
}

static struct vnode_ops fat32_vnode_ops = {
  .read    = fat32_read,
  .readdir = fat32_readdir,
  .write   = fat32_write,
  .stat    = fat32_stat,
  .trunc   = fat32_trunc,
  .lookup  = fat32_lookup,
  .create  = fat32_create,
  .unlink  = fat32_unlink,
  .link    = fat32_link,
  .evict   = fat32_evict,
};

static struct fs_ops fat32_fs_ops = {
  .mount   = fat32_mount,
  .unmount = fat32_unmount,
};

struct fs_ops *
fat32_get_fs_ops(void)
{
  return &fat32_fs_ops;
}

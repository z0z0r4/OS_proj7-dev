// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space FAT32 filesystem daemon (fat32d).
//
// Architecture & invariants:
//   - Single-threaded IPC server implementing kernel/fs_abi.h (FS_OP_*).
//   - Owns its private statically-allocated LRU block cache (bcache.c).
//   - Talks strictly downward to virtio_diskd via blk_cap stamped with
//     BLK_VOL_FAT32 (partition-isolated from xv6fs and ext2).
//   - Preserves LFN read/lookup/unlink, 8.3 creation, mount/unmount cache
//     invalidation, and unlink-while-open safety (clearing dirent_off on
//     unlink and assigning non-colliding generational file inums if a freed
//     directory slot is reused while an unlinked FD remains open).
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "user/srv/fs_server.h"
#include "user/lib/bcache.h"

#define FAT32_SIG0           0x55U
#define FAT32_SIG1           0xAAU
#define FAT32_ROOT_INO       2U
#define FAT32_EOC            0x0ffffff8U
#define FAT32_MASK           0x0fffffffU
#define FAT32_FILE_INO_BIT   (1ULL << 63)
#define FAT32_MAX_VOL_BYTES  (1ULL << 37)
#define FAT32_MAX_LFN_SLOTS  20

#define FAT32_ATTR_VOL       0x08U
#define FAT32_ATTR_DIR       0x10U
#define FAT32_ATTR_ARCH      0x20U
#define FAT32_ATTR_LFN       0x0fU

#define FAT32_CLN_SHUT_BIT   0x08000000U
#define FAT32_HRD_ERR_BIT    0x04000000U
#define FAT32_CLEAN_MASK     (FAT32_CLN_SHUT_BIT | FAT32_HRD_ERR_BIT)
#define FAT32_FSCK_MAX_CLUS  262144U
#define FAT32_FSCK_BMAP_SZ   (FAT32_FSCK_MAX_CLUS / 8U)

#define BPB_BYTSPERSEC       11
#define BPB_SECPERCLUS       13
#define BPB_RSVDSECCNT       14
#define BPB_NUMFATS          16
#define BPB_ROOTENTCNT       17
#define BPB_TOTSEC16         19
#define BPB_FATSZ16          22
#define BPB_TOTSEC32         32
#define BPB_FATSZ32          36
#define BPB_ROOTCLUS         44
#define BPB_FSINFO           48
#define BPB_FSTYPE           82
#define BPB_BOOTSIG          510

struct fat32_fs {
  int    used;
  int    faulted;
  uint   bytes_per_sec;
  uint   sec_per_clus;
  uint   cluster_size;
  uint   rsvd_sec;
  uint   fsinfo_sec;
  uint   num_fats;
  uint   fat_sz;
  uint   total_sec;
  uint   root_clus;
  uint   data_sec;
  uint   data_start_sec;
  uint   nclus;
  uint   next_free;
};

struct fat32_dirent {
  uchar  name[11];
  uchar  attr;
  uchar  ntres;
  uchar  crt_time_tenth;
  ushort crt_time;
  ushort crt_date;
  ushort access_date;
  ushort clus_hi;
  ushort write_time;
  ushort write_date;
  ushort clus_lo;
  uint   size;
} __attribute__((packed));

struct fat32_lfn_dirent {
  uchar  ord;
  ushort name1[5];
  uchar  attr;
  uchar  type;
  uchar  cksum;
  ushort name2[6];
  ushort first_clus_lo;
  ushort name3[2];
} __attribute__((packed));

struct fat32_node {
  int    used;
  int    unlinked;
  uint64 inum;
  uint64 vfs_refs;
  short  type;
  short  nlink;
  uint   size;
  uint   first_clus;
  uint64 dirent_off;
  uint   cache_clus_idx;
  uint   cache_clus_no;
};

struct fat32_lfn {
  int    expect;
  int    ready;
  uchar  cksum;
  int    endpos;
  char   name[FS_MAXNAME + 1];
  uint64 slot_offs[FAT32_MAX_LFN_SLOTS];
  int    slot_cnt;
};

struct fat32_entry_loc {
  struct fat32_dirent de;
  uint64 entry_off;
  uint64 lfn_offs[FAT32_MAX_LFN_SLOTS];
  int    lfn_cnt;
};

static int blk_cap = -1;

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct fat32_fs fat32fs;
static struct fat32_node ntable[NINODE];
static struct fs_server fs_srv;
static struct fat32_lfn lfn_scratch;
static char lfn_name_scratch[FS_MAXNAME + 1];
static uchar readdir_batch[BLK_BSIZE];

// ---- Little-endian & basic helpers ----

static ushort
fat32_get16(const uchar *p)
{
  return (ushort)((uint)p[0] | ((uint)p[1] << 8));
}

static uint
fat32_get32(const uchar *p)
{
  return (uint)p[0] | ((uint)p[1] << 8) |
         ((uint)p[2] << 16) | ((uint)p[3] << 24);
}

static void
fat32_put32(uchar *p, uint v)
{
  p[0] = (uchar)(v & 0xffU);
  p[1] = (uchar)((v >> 8) & 0xffU);
  p[2] = (uchar)((v >> 16) & 0xffU);
  p[3] = (uchar)((v >> 24) & 0xffU);
}

static uint
fat32_min(uint a, uint b)
{
  return (a < b) ? a : b;
}

static int
fat32_is_power2(uint n)
{
  return n != 0 && (n & (n - 1)) == 0;
}

static int
fat32_check_type(const uchar *boot)
{
  return boot[BPB_FSTYPE + 0] == 'F' &&
         boot[BPB_FSTYPE + 1] == 'A' &&
         boot[BPB_FSTYPE + 2] == 'T' &&
         boot[BPB_FSTYPE + 3] == '3' &&
         boot[BPB_FSTYPE + 4] == '2';
}

static uint64
fat32_clus_offset(uint clus)
{
  return ((uint64)fat32fs.data_start_sec +
          (uint64)(clus - 2) * fat32fs.sec_per_clus) *
         fat32fs.bytes_per_sec;
}

static uint64
fat32_fat_offset(uint fatno, uint clus)
{
  return ((uint64)fat32fs.rsvd_sec + (uint64)fatno * fat32fs.fat_sz) *
         fat32fs.bytes_per_sec + (uint64)clus * 4ULL;
}

static int
fat32_is_eoc(uint v)
{
  return (v & FAT32_MASK) >= FAT32_EOC;
}

static uint
fat32_first_cluster(const struct fat32_dirent *de)
{
  return ((uint)de->clus_hi << 16) | de->clus_lo;
}

static void
fat32_set_cluster(struct fat32_dirent *de, uint clus)
{
  de->clus_hi = (ushort)(clus >> 16);
  de->clus_lo = (ushort)(clus & 0xffffU);
}

static char
fat32_toupper(char c)
{
  if(c >= 'a' && c <= 'z')
    return (char)(c - 'a' + 'A');
  return c;
}

static char
fat32_tolower(char c)
{
  if(c >= 'A' && c <= 'Z')
    return (char)(c - 'A' + 'a');
  return c;
}

// ---- Node marshaling helper ----

static void
fat32_fill_node(const struct fat32_node *fn, struct fs_node_info *out)
{
  out->inum = fn->inum;
  out->type = fn->type;
  out->major = 0;
  out->minor = 0;
}

// ---- Node table management ----

static struct fat32_node *
fn_find(uint64 inum)
{
  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && ntable[i].inum == inum)
      return &ntable[i];
  }
  return 0;
}

static struct fat32_node *
fn_find_pinned(uint64 inum)
{
  struct fat32_node *fn = fn_find(inum);
  if(fn == 0 || fn->vfs_refs == 0)
    return 0;
  return fn;
}

static struct fat32_node *
fn_find_file_by_off(uint64 entry_off)
{
  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && !ntable[i].unlinked &&
       ntable[i].type == T_FILE && ntable[i].dirent_off == entry_off)
      return &ntable[i];
  }
  return 0;
}

static struct fat32_node *
fn_alloc_slot(void)
{
  for(int i = 0; i < NINODE; i++){
    if(!ntable[i].used){
      memset(&ntable[i], 0, sizeof(ntable[i]));
      ntable[i].used = 1;
      return &ntable[i];
    }
  }
  return 0;
}

static int
fn_has_free_slot(void)
{
  for(int i = 0; i < NINODE; i++){
    if(!ntable[i].used)
      return 1;
  }
  return 0;
}

static void
fn_free_slot(struct fat32_node *fn)
{
  if(fn == 0)
    return;
  memset(fn, 0, sizeof(*fn));
}

static void
fn_release_temp(struct fat32_node *fn)
{
  if(fn != 0 && fn->vfs_refs == 0)
    fn_free_slot(fn);
}

static uint64
fn_mint_file_inum(uint64 entry_off)
{
  uint64 base = (entry_off >> 5) & 0xffffffffULL;
  for(uint64 gen = 0; gen <= (uint64)NINODE; gen++){
    uint64 cand = FAT32_FILE_INO_BIT | (gen << 32) | base;
    if(fn_find(cand) == 0)
      return cand;
  }
  return 0;
}

static int
fn_get_entry(const struct fat32_dirent *de, uint64 entry_off, int pin,
             struct fat32_node **out)
{
  uint clus = fat32_first_cluster(de);

  if(de->attr & FAT32_ATTR_DIR){
    if(clus < 2 || clus > fat32fs.nclus + 1)
      return FS_ERR_IO;
    for(int i = 0; i < NINODE; i++){
      if(ntable[i].used && !ntable[i].unlinked &&
         ntable[i].type == T_DIR && ntable[i].inum == (uint64)clus){
        if(pin)
          ntable[i].vfs_refs++;
        *out = &ntable[i];
        return FS_OK;
      }
    }
    struct fat32_node *fn = fn_alloc_slot();
    if(fn == 0)
      return FS_ERR_NOMEM;
    fn->inum = (uint64)clus;
    fn->vfs_refs = pin ? 1 : 0;
    fn->type = T_DIR;
    fn->nlink = 1;
    fn->size = 0;
    fn->first_clus = clus;
    fn->dirent_off = (clus == fat32fs.root_clus) ? 0 : entry_off;
    *out = fn;
    return FS_OK;
  }

  if(entry_off == 0 || (clus != 0 && (clus < 2 || clus > fat32fs.nclus + 1)))
    return FS_ERR_IO;

  struct fat32_node *existing = fn_find_file_by_off(entry_off);
  if(existing != 0){
    if(pin)
      existing->vfs_refs++;
    *out = existing;
    return FS_OK;
  }

  uint64 inum = fn_mint_file_inum(entry_off);
  if(inum == 0)
    return FS_ERR_NOMEM;
  struct fat32_node *fn = fn_alloc_slot();
  if(fn == 0)
    return FS_ERR_NOMEM;
  fn->inum = inum;
  fn->vfs_refs = pin ? 1 : 0;
  fn->type = T_FILE;
  fn->nlink = 1;
  fn->size = de->size;
  fn->first_clus = clus;
  fn->dirent_off = entry_off;
  *out = fn;
  return FS_OK;
}

// ---- FAT chain & directory entry disk I/O ----

static int
fat32_read_fat(uint clus, uint *val)
{
  uchar buf[4];
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return -1;
  if(bcache_read_bytes(&bc, fat32_fat_offset(0, clus), buf, sizeof(buf)) !=
     (int)sizeof(buf))
    return -1;
  *val = fat32_get32(buf) & FAT32_MASK;
  return 0;
}

static int
fat32_read_fat_try(uint clus, uint *val)
{
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;
  uint64 foff = fat32_fat_offset(0, clus);
  int st = 0;
  struct bbuf *bp = bcache_try_read(&bc, foff / BLK_BSIZE, &st);
  if(bp == 0)
    return (st > 0) ? FS_ERR_AGAIN : FS_ERR_IO;
  *val = fat32_get32(bp->data + (foff % BLK_BSIZE)) & FAT32_MASK;
  bcache_relse(&bc, bp);
  return FS_OK;
}

static int
fat32_get_clean_state(int *clean_out)
{
  int all_clean = 1;
  uchar buf[4];
  for(uint i = 0; i < fat32fs.num_fats; i++){
    if(bcache_read_bytes(&bc, fat32_fat_offset(i, 1), buf, sizeof(buf)) !=
       (int)sizeof(buf))
      return -1;
    if((fat32_get32(buf) & FAT32_CLEAN_MASK) != FAT32_CLEAN_MASK)
      all_clean = 0;
  }
  *clean_out = all_clean;
  return 0;
}

static int
fat32_set_clean_state(int clean, int io_ok)
{
  uchar buf[4];
  for(uint i = 0; i < fat32fs.num_fats; i++){
    uint64 off = fat32_fat_offset(i, 1);
    if(bcache_read_bytes(&bc, off, buf, sizeof(buf)) != (int)sizeof(buf))
      return -1;
    uint orig = fat32_get32(buf);
    uint raw = orig;
    if(clean)
      raw |= FAT32_CLN_SHUT_BIT;
    else
      raw &= ~FAT32_CLN_SHUT_BIT;
    if(io_ok)
      raw |= FAT32_HRD_ERR_BIT;
    else
      raw &= ~FAT32_HRD_ERR_BIT;
    if(raw != orig){
      fat32_put32(buf, raw);
      if(bcache_write_bytes_dirty(&bc, off, buf, sizeof(buf)) !=
         (int)sizeof(buf))
        return -1;
    }
  }
  return 0;
}

static void
fat32_fail_metadata_io(void)
{
  if(fat32fs.faulted)
    return;
  fat32fs.faulted = 1;
  if(fat32fs.used)
    (void)fat32_set_clean_state(0, 0);
}

static int
fat32_commit_flush(void)
{
  if(bcache_flush(&bc) < 0){
    fat32_fail_metadata_io();
    return -1;
  }
  return 0;
}

static int
fat32_write_fat(uint clus, uint val)
{
  uchar buf[4];
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return -1;
  for(uint i = 0; i < fat32fs.num_fats; i++){
    uint64 off = fat32_fat_offset(i, clus);
    // Preserve reserved high 4 bits of each FAT32 entry per FAT32 spec.
    if(bcache_read_bytes(&bc, off, buf, sizeof(buf)) != (int)sizeof(buf)){
      if(i > 0)
        fat32_fail_metadata_io();
      return -1;
    }
    uint cur = fat32_get32(buf);
    fat32_put32(buf, (cur & ~FAT32_MASK) | (val & FAT32_MASK));
    if(bcache_write_bytes_dirty(&bc, off, buf, sizeof(buf)) !=
       (int)sizeof(buf)){
      if(i > 0)
        fat32_fail_metadata_io();
      return -1;
    }
  }
  return 0;
}

static int
fat32_zero_cluster(uint clus)
{
  uchar zero[BLK_BSIZE];
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return -1;
  memset(zero, 0, sizeof(zero));
  for(uint off = 0; off < fat32fs.cluster_size; ){
    uint n = fat32_min(BLK_BSIZE, fat32fs.cluster_size - off);
    if(bcache_write_bytes_dirty(&bc, fat32_clus_offset(clus) + off, zero, n) != (int)n)
      return -1;
    off += n;
  }
  return 0;
}

static int
fat32_find_free_clus(uint *clus_out)
{
  *clus_out = 0;
  uint start = fat32fs.next_free;
  if(start < 2 || start > fat32fs.nclus + 1)
    start = 2;
  uint clus = start;

  for(;;){
    uint val = 0;
    if(fat32_read_fat(clus, &val) < 0)
      return FS_ERR_IO;
    if(val == 0){
      *clus_out = clus;
      return FS_OK;
    }
    clus++;
    if(clus > fat32fs.nclus + 1)
      clus = 2;
    if(clus == start)
      return FS_ERR_NOSPC;
  }
}

static int
fat32_alloc_cluster_opt(int zero_data, uint *clus_out)
{
  *clus_out = 0;
  uint clus = 0;
  int rc = fat32_find_free_clus(&clus);
  if(rc != FS_OK)
    return rc;
  if(zero_data && fat32_zero_cluster(clus) < 0)
    return FS_ERR_IO;
  if(fat32_write_fat(clus, FAT32_EOC) < 0)
    return FS_ERR_IO;
  fat32fs.next_free = clus + 1;
  *clus_out = clus;
  return FS_OK;
}

static int
fat32_alloc_cluster(uint *clus_out)
{
  return fat32_alloc_cluster_opt(1, clus_out);
}

static int
fat32_link_fat_pair(uint prev_clus, uint newclus)
{
  for(uint i = 0; i < fat32fs.num_fats; i++){
    uint64 off_prev = fat32_fat_offset(i, prev_clus);
    uint64 off_new = fat32_fat_offset(i, newclus);
    if(off_prev / BLK_BSIZE == off_new / BLK_BSIZE){
      struct bbuf *bp = bcache_read(&bc, off_new / BLK_BSIZE);
      if(bp == 0)
        return -1;
      uchar *p_new = bp->data + (off_new % BLK_BSIZE);
      uchar *p_prev = bp->data + (off_prev % BLK_BSIZE);
      fat32_put32(p_new, (fat32_get32(p_new) & ~FAT32_MASK) | (FAT32_EOC & FAT32_MASK));
      fat32_put32(p_prev, (fat32_get32(p_prev) & ~FAT32_MASK) | (newclus & FAT32_MASK));
      int rc = bcache_mark_dirty(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0){
        if(i > 0)
          fat32_fail_metadata_io();
        return -1;
      }
    } else {
      uchar b_eoc[4], b_lnk[4];
      if(bcache_read_bytes(&bc, off_new, b_eoc, 4) != 4 ||
         bcache_read_bytes(&bc, off_prev, b_lnk, 4) != 4){
        if(i > 0)
          fat32_fail_metadata_io();
        return -1;
      }
      fat32_put32(b_eoc, (fat32_get32(b_eoc) & ~FAT32_MASK) | (FAT32_EOC & FAT32_MASK));
      fat32_put32(b_lnk, (fat32_get32(b_lnk) & ~FAT32_MASK) | (newclus & FAT32_MASK));
      if(bcache_write_bytes_dirty(&bc, off_new, b_eoc, 4) != 4){
        if(i > 0)
          fat32_fail_metadata_io();
        return -1;
      }
      if(bcache_write_bytes_dirty(&bc, off_prev, b_lnk, 4) != 4){
        fat32_fail_metadata_io();
        return -1;
      }
    }
  }
  return 0;
}

static int
fat32_append_cluster_opt(uint prev_clus, int zero_data, uint *clus_out)
{
  *clus_out = 0;
  uint newclus = 0;
  int rc = fat32_find_free_clus(&newclus);
  if(rc != FS_OK)
    return rc;
  if(zero_data && fat32_zero_cluster(newclus) < 0)
    return FS_ERR_IO;
  if(fat32_link_fat_pair(prev_clus, newclus) < 0)
    return FS_ERR_IO;
  fat32fs.next_free = newclus + 1;
  *clus_out = newclus;
  return FS_OK;
}

static int
fat32_append_cluster(uint prev_clus, uint *clus_out)
{
  return fat32_append_cluster_opt(prev_clus, 1, clus_out);
}

static int
fat32_free_after(uint first)
{
  if(first < 2)
    return 0;
  uint cur = 0;
  if(fat32_read_fat(first, &cur) < 0){
    fat32_fail_metadata_io();
    return -1;
  }
  if(fat32_write_fat(first, FAT32_EOC) < 0){
    fat32_fail_metadata_io();
    return -1;
  }

  uint hops = 0;
  while(!fat32_is_eoc(cur)){
    if(cur < 2 || cur > fat32fs.nclus + 1 || ++hops > fat32fs.nclus){
      fat32_fail_metadata_io();
      return -1;
    }
    uint next = 0;
    if(fat32_read_fat(cur, &next) < 0){
      fat32_fail_metadata_io();
      return -1;
    }
    if(fat32_write_fat(cur, 0) < 0){
      fat32_fail_metadata_io();
      return -1;
    }
    if(cur < fat32fs.next_free)
      fat32fs.next_free = cur;
    cur = next;
  }
  return 0;
}

static int
fat32_free_chain(uint first)
{
  if(first < 2)
    return 0;
  if(fat32_free_after(first) < 0)
    return -1;
  if(fat32_write_fat(first, 0) < 0){
    fat32_fail_metadata_io();
    return -1;
  }
  if(first < fat32fs.next_free)
    fat32fs.next_free = first;
  return 0;
}

static int
fat32_cluster_at_opt(struct fat32_node *fn, uint index, int alloc,
                     int zero_data, uint *clus_out, int *allocated_out)
{
  *clus_out = 0;
  uint clus, cur, hops = 0;
  if(fn->cache_clus_no >= 2 && fn->cache_clus_idx <= index){
    clus = fn->cache_clus_no;
    cur = fn->cache_clus_idx;
  } else {
    clus = fn->first_clus;
    cur = 0;
  }
  if(clus == 0)
    return alloc ? FS_ERR_INVAL : FS_OK;
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  while(cur < index){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return FS_ERR_IO;
    if(fat32_is_eoc(next)){
      if(!alloc)
        return FS_OK;
      int arc = fat32_append_cluster_opt(clus,
                                         (cur + 1 == index) ? zero_data : 1,
                                         &next);
      if(arc != FS_OK)
        return arc;
      if(allocated_out)
        *allocated_out = 1;
    } else if(next < 2 || next > fat32fs.nclus + 1){
      return FS_ERR_IO;
    }
    clus = next;
    cur++;
  }

  fn->cache_clus_idx = cur;
  fn->cache_clus_no = clus;
  *clus_out = clus;
  return FS_OK;
}

static int
fat32_cluster_at(struct fat32_node *fn, uint index, int alloc, uint *clus_out)
{
  return fat32_cluster_at_opt(fn, index, alloc, 1, clus_out, 0);
}

static int
fat32_cluster_at_try(struct fat32_node *fn, uint index, uint *clus_out)
{
  *clus_out = 0;
  uint clus, cur, hops = 0;
  if(fn->cache_clus_no >= 2 && fn->cache_clus_idx <= index){
    clus = fn->cache_clus_no;
    cur = fn->cache_clus_idx;
  } else {
    clus = fn->first_clus;
    cur = 0;
  }
  if(clus == 0)
    return FS_OK;
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  while(cur < index){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    uint next = 0;
    int frc = fat32_read_fat_try(clus, &next);
    if(frc != FS_OK)
      return frc;
    if(fat32_is_eoc(next))
      return FS_OK;
    if(next < 2 || next > fat32fs.nclus + 1)
      return FS_ERR_IO;
    clus = next;
    cur++;
    fn->cache_clus_idx = cur;
    fn->cache_clus_no = clus;
  }

  fn->cache_clus_idx = cur;
  fn->cache_clus_no = clus;
  *clus_out = clus;
  return FS_OK;
}

static int
fat32_read_entry(uint64 off, struct fat32_dirent *de)
{
  return bcache_read_bytes(&bc, off, (uchar *)de, sizeof(*de)) ==
         (int)sizeof(*de) ? 0 : -1;
}

static int
fat32_write_entry(uint64 off, const struct fat32_dirent *de)
{
  return bcache_write_bytes_dirty(&bc, off, (const uchar *)de, sizeof(*de)) ==
         (int)sizeof(*de) ? 0 : -1;
}

static int
fat32_sync_node(const struct fat32_node *fn)
{
  if(fn->dirent_off == 0 || fn->nlink == 0 || fn->unlinked)
    return 0;
  struct fat32_dirent de;
  if(fat32_read_entry(fn->dirent_off, &de) < 0)
    return -1;
  de.size = (fn->type == T_DIR) ? 0 : fn->size;
  fat32_set_cluster(&de, fn->first_clus);
  return fat32_write_entry(fn->dirent_off, &de);
}

// ---- 8.3 & LFN directory helpers ----

static int
fat32_is_valid_entry(const struct fat32_dirent *de)
{
  if(de->name[0] == 0x00 || de->name[0] == 0xe5)
    return 0;
  if((de->attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN)
    return 0;
  if(de->attr & FAT32_ATTR_VOL)
    return 0;
  return 1;
}

static int
fat32_name83(const char *name, uint nlen, uchar out[11])
{
  memset(out, ' ', 11);
  if(nlen == 0)
    return -1;

  uint i = 0;
  for(; i < nlen && name[i] != '.'; i++){
    uchar u = (uchar)name[i];
    // Reject non-ASCII bytes (including 0xE5 deleted-slot marker) from 8.3 so
    // they take the LFN path with a safe ASCII short alias.
    if(i >= 8 || u >= 0x80 || name[i] == '/' || name[i] == ' ')
      return -1;
    out[i] = (uchar)fat32_toupper(name[i]);
  }
  if(i == 0)
    return -1;

  if(i < nlen && name[i] == '.'){
    i++;
    uint j = 0;
    for(; i < nlen; i++, j++){
      uchar u = (uchar)name[i];
      if(j >= 3 || u >= 0x80 || name[i] == '/' || name[i] == '.' || name[i] == ' ')
        return -1;
      out[8 + j] = (uchar)fat32_toupper(name[i]);
    }
    if(j == 0)
      return -1;
  }
  return 0;
}

static void
fat32_name_from83(const struct fat32_dirent *de, char *name)
{
  int n = 0;
  for(int i = 0; i < 8 && de->name[i] != ' '; i++)
    name[n++] = fat32_tolower((char)de->name[i]);
  if(de->name[8] != ' '){
    name[n++] = '.';
    for(int i = 8; i < 11 && de->name[i] != ' '; i++)
      name[n++] = fat32_tolower((char)de->name[i]);
  }
  name[n] = '\0';
}

static uchar
fat32_lfn_checksum(const uchar *name83)
{
  uchar sum = 0;
  for(int i = 0; i < 11; i++)
    sum = (uchar)(((sum & 1U) << 7) + (sum >> 1) + name83[i]);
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
fat32_lfn_feed(struct fat32_lfn *st, const struct fat32_dirent *de, uint64 slot_off)
{
  const struct fat32_lfn_dirent *lde = (const struct fat32_lfn_dirent *)de;
  int seq = lde->ord & 0x3F;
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

  for(int i = 0; i < 13; i++){
    int pos = (seq - 1) * 13 + i;
    ushort w = fat32_lfn_char(lde, i);
    if(w == 0x0000 || w == 0xFFFF){
      if(pos < st->endpos)
        st->endpos = pos;
      continue;
    }
    if(pos < (int)FS_MAXNAME && pos < st->endpos)
      st->name[pos] = (w <= 0xff) ? (char)(uchar)w : '?';
  }

  if(seq == 1){
    st->expect = 0;
    st->ready = 1;
  } else {
    st->expect = seq - 1;
  }
}

static int
fat32_lfn_take(struct fat32_lfn *st, const struct fat32_dirent *de,
               char *name, int *len, uint64 *lfn_offs, int *lfn_cnt)
{
  int ok = st->ready && st->cksum == fat32_lfn_checksum(de->name);
  if(ok){
    int copy_len = st->endpos;
    if(copy_len > (int)FS_MAXNAME)
      copy_len = (int)FS_MAXNAME;
    memmove(name, st->name, (uint)copy_len);
    name[copy_len] = '\0';
    *len = copy_len;
    if(lfn_offs && lfn_cnt){
      memmove(lfn_offs, st->slot_offs, (uint)st->slot_cnt * sizeof(uint64));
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
fat32_lfn_match(const char *query, int qlen, const char *lname, int llen)
{
  if(qlen != llen)
    return 0;
  for(int i = 0; i < llen; i++){
    if(fat32_tolower(query[i]) != fat32_tolower(lname[i]))
      return 0;
  }
  return 1;
}

static int
fat32_find_entry(uint dir_clus, const uchar name83[11],
                 struct fat32_dirent *out, uint64 *entry_off)
{
  struct fat32_dirent de;
  uint clus = dir_clus;
  uint hops = 0;

  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint64 off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
        return FS_ERR_IO;
      if(de.name[0] == 0x00)
        return FS_ERR_NOENT;
      if(fat32_is_valid_entry(&de) && memcmp(de.name, name83, 11) == 0){
        if(out)
          *out = de;
        if(entry_off)
          *entry_off = off;
        return FS_OK;
      }
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return FS_ERR_IO;
    if(fat32_is_eoc(next))
      break;
    if(next < 2 || next > fat32fs.nclus + 1)
      return FS_ERR_IO;
    clus = next;
  }
  return FS_ERR_NOENT;
}

static int
fat32_locate_entry(struct fat32_node *dp, const char *name, uint qlen,
                   struct fat32_entry_loc *out)
{
  if(dp->type != T_DIR || qlen == 0)
    return FS_ERR_INVAL;

  uchar name83[11];
  int has_name83 = (fat32_name83(name, qlen, name83) == 0);
  memset(&lfn_scratch, 0, sizeof(lfn_scratch));

  struct fat32_dirent de;
  uint64 lfn_offs[FAT32_MAX_LFN_SLOTS];
  int lfn_cnt = 0, llen = 0;

  uint clus = dp->first_clus;
  uint hops = 0;
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint64 off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
        return FS_ERR_IO;
      if(de.name[0] == 0x00)
        return FS_ERR_NOENT;
      if(de.name[0] == 0xe5){
        fat32_lfn_reset(&lfn_scratch);
        continue;
      }
      if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN){
        fat32_lfn_feed(&lfn_scratch, &de, off);
        continue;
      }
      if(de.attr & FAT32_ATTR_VOL){
        fat32_lfn_reset(&lfn_scratch);
        continue;
      }
      int has_lfn = fat32_lfn_take(&lfn_scratch, &de, lfn_name_scratch,
                                   &llen, lfn_offs, &lfn_cnt);
      if((has_name83 && memcmp(de.name, name83, 11) == 0) ||
         (has_lfn && fat32_lfn_match(name, (int)qlen, lfn_name_scratch, llen))){
        if(out){
          out->de = de;
          out->entry_off = off;
          out->lfn_cnt = lfn_cnt;
          if(lfn_cnt > 0)
            memmove(out->lfn_offs, lfn_offs, (uint)lfn_cnt * sizeof(uint64));
        }
        return FS_OK;
      }
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return FS_ERR_IO;
    if(fat32_is_eoc(next))
      break;
    if(next < 2 || next > fat32fs.nclus + 1)
      return FS_ERR_IO;
    clus = next;
  }

  return FS_ERR_NOENT;
}

static int
fat32_stamp_end_marker(uint64 off)
{
  struct fat32_dirent z;
  memset(&z, 0, sizeof(z));
  return (fat32_write_entry(off, &z) < 0) ? FS_ERR_IO : FS_OK;
}

static int
fat32_alloc_dir_slots(uint dir_clus, uint count, uint64 *offs_out)
{
  if(count == 0 || count > FAT32_MAX_LFN_SLOTS + 1)
    return FS_ERR_INVAL;
  if(dir_clus < 2 || dir_clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  struct fat32_dirent de;
  uint clus = dir_clus;
  uint last_clus = dir_clus;
  uint hops = 0;
  uint run = 0;
  int at_end = 0;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    last_clus = clus;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint64 off = fat32_clus_offset(clus) + pos;
      if(!at_end){
        if(fat32_read_entry(off, &de) < 0)
          return FS_ERR_IO;
        if(de.name[0] == 0x00){
          // 0x00 marks the logical end of directory; consume sequential slots
          // from here regardless of any stale non-zero bytes past 0x00.
          at_end = 1;
        } else if(de.name[0] == 0xe5){
          offs_out[run++] = off;
          if(run == count)
            return FS_OK;
          continue;
        } else {
          run = 0;
          continue;
        }
      }

      offs_out[run++] = off;
      if(run == count){
        // Preserve the 0x00 directory terminator immediately after our last
        // slot so stale trailing bytes (in this or an existing next cluster)
        // never surface as phantom entries.
        uint next_pos = pos + (uint)sizeof(de);
        if(next_pos < fat32fs.cluster_size)
          return fat32_stamp_end_marker(fat32_clus_offset(clus) + next_pos);
        uint next = 0;
        if(fat32_read_fat(clus, &next) < 0)
          return FS_ERR_IO;
        if(!fat32_is_eoc(next)){
          if(next < 2 || next > fat32fs.nclus + 1)
            return FS_ERR_IO;
          return fat32_stamp_end_marker(fat32_clus_offset(next));
        }
        return FS_OK;
      }
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return FS_ERR_IO;
    if(fat32_is_eoc(next)){
      uint newclus = 0;
      int arc = fat32_append_cluster(last_clus, &newclus);
      if(arc != FS_OK)
        return arc;
      clus = newclus;
      at_end = 1;
    } else if(next < 2 || next > fat32fs.nclus + 1){
      return FS_ERR_IO;
    } else {
      clus = next;
    }
  }
  return FS_ERR_IO;
}

static int
fat32_valid_lfn_name(const char *name, uint nlen)
{
  if(nlen == 0 || nlen > FS_MAXNAME || nlen > FAT32_MAX_LFN_SLOTS * 13U)
    return 0;
  for(uint i = 0; i < nlen; i++){
    uchar c = (uchar)name[i];
    if(c < 0x20 || c == '/' || c == '\\')
      return 0;
  }
  return 1;
}

static int
fat32_is_plain_lower83(const char *name, uint nlen, uchar out[11])
{
  if(fat32_name83(name, nlen, out) < 0)
    return -1;
  for(uint i = 0; i < nlen; i++){
    char c = name[i];
    if(c >= 'A' && c <= 'Z')
      return -1;
    if(c == '+' || c == ',' || c == ';' || c == '=' || c == '[' || c == ']')
      return -1;
  }
  return 0;
}

static uchar
fat32_short_char(char c)
{
  uchar u = (uchar)fat32_toupper(c);
  if((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
     u == '_' || u == '-' || u == '$' || u == '%' || u == '\'' ||
     u == '@' || u == '~' || u == '`' || u == '!' || u == '(' ||
     u == ')' || u == '{' || u == '}' || u == '^' || u == '#' || u == '&')
    return u;
  return '_';
}

static int
fat32_gen_short_alias(uint dir_clus, const char *name, uint nlen, uchar alias[11])
{
  int last_dot = -1;
  for(uint i = 1; i < nlen; i++){
    if(name[i] == '.')
      last_dot = (int)i;
  }

  uchar base[6];
  uint blen = 0;
  uint base_lim = (last_dot > 0) ? (uint)last_dot : nlen;
  for(uint i = 0; i < base_lim && blen < 6; i++){
    if(name[i] == '.' || name[i] == ' ')
      continue;
    base[blen++] = fat32_short_char(name[i]);
  }
  if(blen == 0)
    base[blen++] = '_';

  uchar ext[3];
  uint elen = 0;
  if(last_dot > 0){
    for(uint i = (uint)last_dot + 1; i < nlen && elen < 3; i++){
      if(name[i] == '.' || name[i] == ' ')
        continue;
      ext[elen++] = fat32_short_char(name[i]);
    }
  }

  for(uint seq = 1; seq <= 999U; seq++){
    char suf[8];
    uint slen = 0;
    suf[slen++] = '~';
    if(seq >= 100U)
      suf[slen++] = (char)('0' + (seq / 100U));
    if(seq >= 10U)
      suf[slen++] = (char)('0' + ((seq / 10U) % 10U));
    suf[slen++] = (char)('0' + (seq % 10U));

    memset(alias, ' ', 11);
    uint keep = blen;
    if(keep + slen > 8U)
      keep = 8U - slen;
    memmove(alias, base, keep);
    memmove(alias + keep, suf, slen);
    if(elen > 0)
      memmove(alias + 8, ext, elen);

    int frc = fat32_find_entry(dir_clus, alias, 0, 0);
    if(frc == FS_ERR_NOENT)
      return FS_OK;
    if(frc != FS_OK)
      return frc;
  }
  return FS_ERR_NOSPC;
}

static void
fat32_lfn_put_char(struct fat32_lfn_dirent *lde, int idx, ushort w)
{
  if(idx < 5)
    lde->name1[idx] = w;
  else if(idx < 11)
    lde->name2[idx - 5] = w;
  else
    lde->name3[idx - 11] = w;
}

static int
fat32_remove_entry(uint64 entry_off)
{
  if(entry_off == 0)
    return -1;
  struct fat32_dirent de;
  if(fat32_read_entry(entry_off, &de) < 0)
    return -1;
  de.name[0] = 0xe5;
  return fat32_write_entry(entry_off, &de);
}

static int
fat32_add_entry(uint dir_clus, const uchar name83[11],
                uchar attr, uint clus, uint size, uint64 *entry_off)
{
  int src = fat32_alloc_dir_slots(dir_clus, 1, entry_off);
  if(src != FS_OK)
    return src;
  struct fat32_dirent de;
  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, 11);
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = size;
  return (fat32_write_entry(*entry_off, &de) < 0) ? FS_ERR_IO : FS_OK;
}

static int
fat32_add_named_entry(uint dir_clus, const char *name, uint nlen,
                      uchar attr, uint clus, uint size,
                      uchar name83_out[11], uint64 *entry_off_out,
                      uint64 *lfn_offs_out, int *lfn_cnt_out)
{
  if(!fat32_valid_lfn_name(name, nlen))
    return FS_ERR_INVAL;

  *lfn_cnt_out = 0;
  if(fat32_is_plain_lower83(name, nlen, name83_out) == 0)
    return fat32_add_entry(dir_clus, name83_out, attr, clus, size, entry_off_out);

  int arc = fat32_gen_short_alias(dir_clus, name, nlen, name83_out);
  if(arc != FS_OK)
    return arc;

  uint lfn_slots = (nlen + 12U) / 13U;
  uint64 slot_offs[FAT32_MAX_LFN_SLOTS + 1];
  int src = fat32_alloc_dir_slots(dir_clus, lfn_slots + 1U, slot_offs);
  if(src != FS_OK)
    return src;

  uchar cksum = fat32_lfn_checksum(name83_out);
  for(uint idx = 0; idx < lfn_slots; idx++){
    uint seq = lfn_slots - idx;
    struct fat32_lfn_dirent lde;
    memset(&lde, 0, sizeof(lde));
    lde.ord = (uchar)(seq | ((idx == 0) ? 0x40U : 0U));
    lde.attr = FAT32_ATTR_LFN;
    lde.type = 0;
    lde.cksum = cksum;
    lde.first_clus_lo = 0;
    for(int c = 0; c < 13; c++){
      uint pos = (seq - 1U) * 13U + (uint)c;
      ushort w;
      if(pos < nlen)
        w = (ushort)(uchar)name[pos];
      else if(pos == nlen)
        w = 0x0000U;
      else
        w = 0xFFFFU;
      fat32_lfn_put_char(&lde, c, w);
    }
    if(fat32_write_entry(slot_offs[idx], (const struct fat32_dirent *)&lde) < 0){
      for(uint r = 0; r < idx; r++)
        (void)fat32_remove_entry(slot_offs[r]);
      return FS_ERR_IO;
    }
    lfn_offs_out[idx] = slot_offs[idx];
  }

  struct fat32_dirent de;
  memset(&de, 0, sizeof(de));
  memmove(de.name, name83_out, 11);
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = size;
  if(fat32_write_entry(slot_offs[lfn_slots], &de) < 0){
    for(uint r = 0; r < lfn_slots; r++)
      (void)fat32_remove_entry(slot_offs[r]);
    return FS_ERR_IO;
  }

  *lfn_cnt_out = (int)lfn_slots;
  *entry_off_out = slot_offs[lfn_slots];
  return FS_OK;
}

static int
fat32_check_dir_empty(struct fat32_node *fn)
{
  struct fat32_dirent de;
  uint clus = fn->first_clus;
  uint hops = 0;

  if(clus < 2 || clus > fat32fs.nclus + 1)
    return FS_ERR_IO;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return FS_ERR_IO;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint64 off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
        return FS_ERR_IO;
      if(de.name[0] == 0x00)
        return FS_OK;
      if(!fat32_is_valid_entry(&de))
        continue;
      if(!(de.name[0] == '.' && de.name[1] == ' ') &&
         !(de.name[0] == '.' && de.name[1] == '.' && de.name[2] == ' '))
        return FS_ERR_NOTEMPTY;
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return FS_ERR_IO;
    if(fat32_is_eoc(next))
      break;
    if(next < 2 || next > fat32fs.nclus + 1)
      return FS_ERR_IO;
    clus = next;
  }
  return FS_OK;
}

// ---- BPB validation ----

static int
fat32_parse_bpb(const uchar *boot, uint64 vol_blocks, struct fat32_fs *fs)
{
  if(boot[BPB_BOOTSIG] != FAT32_SIG0 || boot[BPB_BOOTSIG + 1] != FAT32_SIG1)
    return -1;
  if(!fat32_check_type(boot))
    return -1;

  memset(fs, 0, sizeof(*fs));
  fs->bytes_per_sec = fat32_get16(boot + BPB_BYTSPERSEC);
  fs->sec_per_clus = boot[BPB_SECPERCLUS];
  fs->rsvd_sec = fat32_get16(boot + BPB_RSVDSECCNT);
  fs->fsinfo_sec = fat32_get16(boot + BPB_FSINFO);
  fs->num_fats = boot[BPB_NUMFATS];
  fs->total_sec = fat32_get32(boot + BPB_TOTSEC32);
  fs->fat_sz = fat32_get32(boot + BPB_FATSZ32);
  fs->root_clus = fat32_get32(boot + BPB_ROOTCLUS);

  uint root_entries = fat32_get16(boot + BPB_ROOTENTCNT);
  uint total16 = fat32_get16(boot + BPB_TOTSEC16);
  uint fat16 = fat32_get16(boot + BPB_FATSZ16);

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

  uint64 total_bytes = (uint64)fs->total_sec * fs->bytes_per_sec;
  if(total_bytes > FAT32_MAX_VOL_BYTES || total_bytes > vol_blocks * BLK_BSIZE)
    return -1;

  uint64 data_start = (uint64)fs->rsvd_sec + (uint64)fs->num_fats * fs->fat_sz;
  if(data_start >= fs->total_sec)
    return -1;

  fs->data_start_sec = (uint)data_start;
  fs->data_sec = fs->total_sec - fs->data_start_sec;
  fs->cluster_size = fs->bytes_per_sec * fs->sec_per_clus;
  fs->nclus = fs->data_sec / fs->sec_per_clus;
  // Valid FAT32 cluster numbers stay below 0x0ffffff7 (BAD/EOC); cap nclus < 0x0ffffff5.
  if(fs->cluster_size == 0 || fs->nclus == 0 || fs->nclus >= 0x0ffffff5U ||
     fs->root_clus > fs->nclus + 1)
    return -1;

  uint64 fat_bytes = (uint64)fs->fat_sz * fs->bytes_per_sec;
  uint64 needed = ((uint64)fs->nclus + 2) * 4ULL;
  if(fat_bytes < needed)
    return -1;
  return 0;
}

// ---- FAT32 cluster-chain fsck & repair engine ----

static uchar fsck_reach[FAT32_FSCK_BMAP_SZ];
static uchar fsck_dir_todo[FAT32_FSCK_BMAP_SZ];
static uchar fsck_dir_done[FAT32_FSCK_BMAP_SZ];
static uchar fsck_fat0_sec[512];
static uchar fsck_fatm_sec[512];
static uchar fsck_fsinfo_sec[512];
static struct fat32_lfn fsck_lfn;

static int
fat32_bmap_test(const uchar *bm, uint idx)
{
  return (bm[idx / 8U] & (1U << (idx % 8U))) != 0;
}

static void
fat32_bmap_set(uchar *bm, uint idx)
{
  bm[idx / 8U] |= (uchar)(1U << (idx % 8U));
}

static void
fat32_bmap_clear(uchar *bm, uint idx)
{
  bm[idx / 8U] &= (uchar)~(1U << (idx % 8U));
}

static int
fat32_update_fsinfo_hint(uint free_clusters, uint next_free)
{
  if(fat32fs.fsinfo_sec == 0 || fat32fs.fsinfo_sec >= fat32fs.rsvd_sec)
    return 0;
  uint64 off = (uint64)fat32fs.fsinfo_sec * fat32fs.bytes_per_sec;
  if(bcache_read_bytes(&bc, off, fsck_fsinfo_sec, sizeof(fsck_fsinfo_sec)) !=
     (int)sizeof(fsck_fsinfo_sec))
    return -1;
  if(fat32_get32(fsck_fsinfo_sec + 0) != 0x41615252U ||
     fat32_get32(fsck_fsinfo_sec + 484) != 0x61417272U ||
     fat32_get32(fsck_fsinfo_sec + 508) != 0xaa550000U)
    return 0;
  if(fat32_get32(fsck_fsinfo_sec + 488) == free_clusters &&
     fat32_get32(fsck_fsinfo_sec + 492) == next_free)
    return 0;
  fat32_put32(fsck_fsinfo_sec + 488, free_clusters);
  fat32_put32(fsck_fsinfo_sec + 492, next_free);
  return bcache_write_bytes_dirty(&bc, off, fsck_fsinfo_sec,
                                  sizeof(fsck_fsinfo_sec)) ==
         (int)sizeof(fsck_fsinfo_sec) ? 0 : -1;
}

static int
fat32_fsck_clear_lfn_slots(const uint64 *offs, int cnt, uint *repairs)
{
  for(int i = 0; i < cnt; i++){
    if(fat32_remove_entry(offs[i]) < 0)
      return -1;
    (*repairs)++;
  }
  return 0;
}

static int
fat32_fsck_walk_chain(uint first_clus, uint *len_out, uint *repairs)
{
  uint max_clus = fat32fs.nclus + 1;
  uint cur = first_clus;
  uint prev = 0;
  uint len = 0;

  while(cur >= 2 && cur <= max_clus){
    if(fat32_bmap_test(fsck_reach, cur)){
      if(prev >= 2){
        if(fat32_write_fat(prev, 0x0fffffffU) < 0)
          return -1;
      }
      (*repairs)++;
      break;
    }

    fat32_bmap_set(fsck_reach, cur);
    len++;

    uint next = 0;
    if(fat32_read_fat(cur, &next) < 0)
      return -1;
    if(fat32_is_eoc(next))
      break;
    if(next < 2 || next > max_clus){
      if(fat32_write_fat(cur, 0x0fffffffU) < 0)
        return -1;
      (*repairs)++;
      break;
    }
    prev = cur;
    cur = next;
  }

  *len_out = len;
  return 0;
}

static int
fat32_fsck_unmark_chain(uint first_clus)
{
  uint max_clus = fat32fs.nclus + 1;
  uint cur = first_clus;
  uint hops = 0;

  while(cur >= 2 && cur <= max_clus && fat32_bmap_test(fsck_reach, cur)){
    if(++hops > fat32fs.nclus)
      break;
    uint next = 0;
    if(fat32_read_fat(cur, &next) < 0)
      return -1;
    fat32_bmap_clear(fsck_reach, cur);
    if(fat32_is_eoc(next))
      break;
    cur = next;
  }
  return 0;
}

static int
fat32_fsck_trim_chain(uint first_clus, uint keep_cnt)
{
  uint max_clus = fat32fs.nclus + 1;
  if(keep_cnt == 0 || first_clus < 2)
    return -1;
  uint cur = first_clus;
  for(uint i = 1; i < keep_cnt; i++){
    uint next = 0;
    if(fat32_read_fat(cur, &next) < 0)
      return -1;
    if(fat32_is_eoc(next) || next < 2 || next > max_clus)
      return 0;
    cur = next;
  }

  uint tail = 0;
  if(fat32_read_fat(cur, &tail) < 0)
    return -1;
  if(fat32_is_eoc(tail))
    return 0;
  if(fat32_write_fat(cur, 0x0fffffffU) < 0)
    return -1;

  return fat32_fsck_unmark_chain(tail);
}

static int
fat32_fsck_volume(uint *repairs_out)
{
  uint max_clus = fat32fs.nclus + 1;
  if(max_clus >= FAT32_FSCK_MAX_CLUS)
    return FS_ERR_INVAL;

  uint repairs = 0;
  memset(fsck_reach, 0, (max_clus + 8U) / 8U);
  memset(fsck_dir_todo, 0, (max_clus + 8U) / 8U);
  memset(fsck_dir_done, 0, (max_clus + 8U) / 8U);

  uint root_fat = 0;
  if(fat32_read_fat(fat32fs.root_clus, &root_fat) < 0)
    return FS_ERR_IO;
  if((root_fat & FAT32_MASK) == 0){
    if(fat32_write_fat(fat32fs.root_clus, 0x0fffffffU) < 0)
      return FS_ERR_IO;
    repairs++;
  }

  uint root_len = 0;
  if(fat32_fsck_walk_chain(fat32fs.root_clus, &root_len, &repairs) < 0)
    return FS_ERR_IO;
  if(root_len == 0)
    return FS_ERR_INVAL;
  fat32_bmap_set(fsck_dir_todo, fat32fs.root_clus);

  // Pass 1: Walk directory hierarchy, validate VFAT LFN chains, reconcile
  // zero-length & oversized files, and break cross-linked cluster chains.
  for(;;){
    uint dhead = 0;
    for(uint c = 2; c <= max_clus; c++){
      if(fat32_bmap_test(fsck_dir_todo, c) && !fat32_bmap_test(fsck_dir_done, c)){
        dhead = c;
        break;
      }
    }
    if(dhead == 0)
      break;

    fat32_bmap_clear(fsck_dir_todo, dhead);
    fat32_bmap_set(fsck_dir_done, dhead);
    memset(&fsck_lfn, 0, sizeof(fsck_lfn));

    uint clus = dhead;
    uint hops = 0;
    int end_of_dir = 0;
    while(clus >= 2 && clus <= max_clus && !end_of_dir){
      if(++hops > fat32fs.nclus)
        break;
      for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(struct fat32_dirent)){
        uint64 off = fat32_clus_offset(clus) + pos;
        struct fat32_dirent de;
        if(fat32_read_entry(off, &de) < 0)
          return FS_ERR_IO;

        if(de.name[0] == 0x00){
          if(fsck_lfn.slot_cnt > 0 &&
             fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
            return FS_ERR_IO;
          fat32_lfn_reset(&fsck_lfn);
          end_of_dir = 1;
          break;
        }
        if(de.name[0] == 0xe5){
          if(fsck_lfn.slot_cnt > 0 &&
             fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
            return FS_ERR_IO;
          fat32_lfn_reset(&fsck_lfn);
          continue;
        }
        if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN){
          const struct fat32_lfn_dirent *lde = (const struct fat32_lfn_dirent *)&de;
          int seq = lde->ord & 0x3F;
          int starts = (lde->ord & 0x40) != 0;
          int valid_seq = (lde->type == 0 && lde->first_clus_lo == 0) &&
                          (seq >= 1 && seq <= FAT32_MAX_LFN_SLOTS) &&
                          (starts || (fsck_lfn.expect != 0 &&
                                      seq == fsck_lfn.expect &&
                                      lde->cksum == fsck_lfn.cksum));
          if(starts && fsck_lfn.slot_cnt > 0){
            if(fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
              return FS_ERR_IO;
            fat32_lfn_reset(&fsck_lfn);
          }
          if(!valid_seq){
            if(fsck_lfn.slot_cnt > 0 &&
               fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
              return FS_ERR_IO;
            fat32_lfn_reset(&fsck_lfn);
            if(fat32_remove_entry(off) < 0)
              return FS_ERR_IO;
            repairs++;
            continue;
          }
          fat32_lfn_feed(&fsck_lfn, &de, off);
          continue;
        }
        if(de.attr & FAT32_ATTR_VOL){
          if(fsck_lfn.slot_cnt > 0 &&
             fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
            return FS_ERR_IO;
          fat32_lfn_reset(&fsck_lfn);
          continue;
        }

        int is_dot = (memcmp(de.name, ".          ", 11) == 0);
        int is_dotdot = (memcmp(de.name, "..         ", 11) == 0);
        if(is_dot || is_dotdot){
          if(fsck_lfn.slot_cnt > 0 &&
             fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
            return FS_ERR_IO;
          fat32_lfn_reset(&fsck_lfn);
          if(is_dot && dhead != fat32fs.root_clus &&
             (fat32_first_cluster(&de) != dhead || de.size != 0)){
            fat32_set_cluster(&de, dhead);
            de.size = 0;
            if(fat32_write_entry(off, &de) < 0)
              return FS_ERR_IO;
            repairs++;
          }
          continue;
        }

        if(fsck_lfn.slot_cnt > 0 &&
           (!fsck_lfn.ready || fsck_lfn.cksum != fat32_lfn_checksum(de.name))){
          if(fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
            return FS_ERR_IO;
          fat32_lfn_reset(&fsck_lfn);
        }

        uint fclus = fat32_first_cluster(&de);
        if(de.attr & FAT32_ATTR_DIR){
          if(fclus < 2 || fclus > max_clus || fat32_bmap_test(fsck_reach, fclus)){
            if(fat32_remove_entry(off) < 0)
              return FS_ERR_IO;
            repairs++;
            if(fsck_lfn.slot_cnt > 0 &&
               fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
              return FS_ERR_IO;
            fat32_lfn_reset(&fsck_lfn);
            continue;
          }
          fat32_lfn_reset(&fsck_lfn);
          if(de.size != 0){
            de.size = 0;
            if(fat32_write_entry(off, &de) < 0)
              return FS_ERR_IO;
            repairs++;
          }
          uint clen = 0;
          if(fat32_fsck_walk_chain(fclus, &clen, &repairs) < 0)
            return FS_ERR_IO;
          // Verify and repair child directory's '..' pointer directly without
          // allocating a per-cluster parent table in BSS.
          uint exp_parent = (dhead == fat32fs.root_clus) ? 0U : dhead;
          for(uint cpos = 0; cpos < fat32fs.cluster_size; cpos += sizeof(de)){
            uint64 coff = fat32_clus_offset(fclus) + cpos;
            struct fat32_dirent cde;
            if(fat32_read_entry(coff, &cde) < 0)
              return FS_ERR_IO;
            if(cde.name[0] == 0x00)
              break;
            if(cde.name[0] == 0xe5 || (cde.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN)
              continue;
            if(memcmp(cde.name, "..         ", 11) == 0){
              if(fat32_first_cluster(&cde) != exp_parent || cde.size != 0){
                fat32_set_cluster(&cde, exp_parent);
                cde.size = 0;
                if(fat32_write_entry(coff, &cde) < 0)
                  return FS_ERR_IO;
                repairs++;
              }
              break;
            }
          }
          if(!fat32_bmap_test(fsck_dir_done, fclus))
            fat32_bmap_set(fsck_dir_todo, fclus);
        } else {
          fat32_lfn_reset(&fsck_lfn);
          if(fclus == 0){
            if(de.size != 0){
              de.size = 0;
              if(fat32_write_entry(off, &de) < 0)
                return FS_ERR_IO;
              repairs++;
            }
          } else if(fclus < 2 || fclus > max_clus || fat32_bmap_test(fsck_reach, fclus)){
            fat32_set_cluster(&de, 0);
            de.size = 0;
            if(fat32_write_entry(off, &de) < 0)
              return FS_ERR_IO;
            repairs++;
          } else {
            uint clen = 0;
            if(fat32_fsck_walk_chain(fclus, &clen, &repairs) < 0)
              return FS_ERR_IO;
            if(de.size == 0){
              if(fat32_fsck_unmark_chain(fclus) < 0)
                return FS_ERR_IO;
              fat32_set_cluster(&de, 0);
              if(fat32_write_entry(off, &de) < 0)
                return FS_ERR_IO;
              repairs++;
            } else {
              uint64 cap_bytes = (uint64)clen * fat32fs.cluster_size;
              if((uint64)de.size > cap_bytes){
                de.size = (uint)cap_bytes;
                if(fat32_write_entry(off, &de) < 0)
                  return FS_ERR_IO;
                repairs++;
              } else {
                uint needed = (uint)(((uint64)de.size + fat32fs.cluster_size - 1U) /
                                     fat32fs.cluster_size);
                if(clen > needed && fat32_fsck_trim_chain(fclus, needed) < 0)
                  return FS_ERR_IO;
              }
            }
          }
        }
      }
      if(end_of_dir)
        break;
      uint next = 0;
      if(fat32_read_fat(clus, &next) < 0)
        return FS_ERR_IO;
      if(fat32_is_eoc(next))
        break;
      clus = next;
    }

    if(fsck_lfn.slot_cnt > 0 &&
       fat32_fsck_clear_lfn_slots(fsck_lfn.slot_offs, fsck_lfn.slot_cnt, &repairs) < 0)
      return FS_ERR_IO;
    fat32_lfn_reset(&fsck_lfn);
  }

  // Pass 2: Reclaim unreachable orphan clusters in FAT0 and mirror FAT0 -> FAT1..N.
  uint entries_per_sec = fat32fs.bytes_per_sec / 4U;
  uint total_entries = max_clus + 1U;
  uint nsec = (total_entries + entries_per_sec - 1U) / entries_per_sec;
  uint free_clusters = 0;
  uint first_free = 0;
  uint dirty_secs = 0;

  for(uint s = 0; s < nsec; s++){
    uint64 fat0_off = ((uint64)fat32fs.rsvd_sec + s) * fat32fs.bytes_per_sec;
    if(bcache_read_bytes(&bc, fat0_off, fsck_fat0_sec, 512) != 512)
      return FS_ERR_IO;

    int fat0_dirty = 0;
    uint base_clus = s * entries_per_sec;
    for(uint i = 0; i < entries_per_sec; i++){
      uint clus = base_clus + i;
      if(clus < 2 || clus > max_clus)
        continue;
      uint raw = fat32_get32(fsck_fat0_sec + i * 4U);
      if(!fat32_bmap_test(fsck_reach, clus)){
        free_clusters++;
        if(first_free == 0)
          first_free = clus;
        if((raw & FAT32_MASK) != 0){
          fat32_put32(fsck_fat0_sec + i * 4U, raw & ~FAT32_MASK);
          fat0_dirty = 1;
          repairs++;
        }
      }
    }

    if(fat0_dirty){
      if(bcache_write_bytes_dirty(&bc, fat0_off, fsck_fat0_sec, 512) != 512)
        return FS_ERR_IO;
      dirty_secs++;
    }

    for(uint fatno = 1; fatno < fat32fs.num_fats; fatno++){
      uint64 fatm_off = ((uint64)fat32fs.rsvd_sec +
                         (uint64)fatno * fat32fs.fat_sz + s) *
                        fat32fs.bytes_per_sec;
      if(bcache_read_bytes(&bc, fatm_off, fsck_fatm_sec, 512) != 512)
        return FS_ERR_IO;
      int fatm_dirty = 0;
      for(uint i = 0; i < entries_per_sec; i++){
        uint clus = base_clus + i;
        if(clus < 2 || clus > max_clus)
          continue;
        uint v0 = fat32_get32(fsck_fat0_sec + i * 4U);
        uint vm = fat32_get32(fsck_fatm_sec + i * 4U);
        if((vm & FAT32_MASK) != (v0 & FAT32_MASK)){
          fat32_put32(fsck_fatm_sec + i * 4U, (vm & ~FAT32_MASK) | (v0 & FAT32_MASK));
          fatm_dirty = 1;
          if(!fat0_dirty)
            repairs++;
        }
      }
      if(fatm_dirty){
        if(bcache_write_bytes_dirty(&bc, fatm_off, fsck_fatm_sec, 512) != 512)
          return FS_ERR_IO;
        dirty_secs++;
      }
    }

    if(dirty_secs >= 64U){
      if(bcache_flush(&bc) < 0)
        return FS_ERR_IO;
      dirty_secs = 0;
    }
  }

  if(first_free >= 2)
    fat32fs.next_free = first_free;
  if(fat32_update_fsinfo_hint(free_clusters, first_free ? first_free : 2U) < 0)
    return FS_ERR_IO;

  if(repairs_out)
    *repairs_out = repairs;
  return FS_OK;
}

static int
fat32_load_volume_meta(uint64 vol_blocks)
{
  if(bcache_init(&bc, bbufs, NBUF, blk_cap) < 0)
    return FS_ERR_IO;
  fs_server_attach_bcache(&fs_srv, &bc);

  uchar boot[BLK_BSIZE];
  struct fat32_fs fs;
  if(bcache_read_bytes(&bc, 0, boot, sizeof(boot)) != (int)sizeof(boot))
    return FS_ERR_IO;
  if(fat32_parse_bpb(boot, vol_blocks, &fs) < 0)
    return FS_ERR_INVAL;

  fat32fs = fs;
  fat32fs.next_free = 2;
  return FS_OK;
}

// ---- FS_OP_* backend callbacks ----

static void
fat32_teardown_session(void)
{
  if(fat32fs.used){
    if(!fat32fs.faulted){
      for(int i = 0; i < NINODE; i++){
        if(ntable[i].used && ntable[i].nlink == 0 &&
           fat32_free_chain(ntable[i].first_clus) < 0)
          fat32_fail_metadata_io();
      }
      (void)fat32_commit_flush();
    } else {
      bcache_invalidate(&bc);
      if(fat32_set_clean_state(0, 0) == 0)
        (void)bcache_flush(&bc);
    }
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    memset(ntable, 0, sizeof(ntable));
  }
}

static void
fat32_op_teardown(void *ctx)
{
  (void)ctx;
  fat32_teardown_session();
}

static int
fat32_op_mount(void *ctx, uint dev, uint64 vol_blocks, struct fs_node_info *root_out)
{
  (void)ctx;
  (void)dev;

  memset(ntable, 0, sizeof(ntable));
  int mrc = fat32_load_volume_meta(vol_blocks);
  if(mrc != FS_OK){
    memset(&fat32fs, 0, sizeof(fat32fs));
    return mrc;
  }

  int clean = 0;
  if(fat32_get_clean_state(&clean) < 0){
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    return FS_ERR_IO;
  }
  if(!clean){
    int frc = fat32_fsck_volume(0);
    if(frc != FS_OK){
      bcache_invalidate(&bc);
      memset(&fat32fs, 0, sizeof(fat32fs));
      return frc;
    }
  }

  struct fat32_node *root = fn_alloc_slot();
  if(root == 0){
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    return FS_ERR_NOMEM;
  }
  root->inum = fat32fs.root_clus;
  root->vfs_refs = 1;
  root->type = T_DIR;
  root->nlink = 1;
  root->size = 0;
  root->first_clus = fat32fs.root_clus;
  root->dirent_off = 0;

  if(fat32_set_clean_state(0, 1) < 0 || bcache_flush(&bc) < 0){
    fn_free_slot(root);
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    return FS_ERR_IO;
  }
  bcache_invalidate(&bc);
  fat32fs.used = 1;

  fat32_fill_node(root, root_out);
  return FS_OK;
}

static int
fat32_op_unmount(void *ctx)
{
  (void)ctx;
  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && ntable[i].vfs_refs > 0)
      return FS_ERR_BUSY;
  }

  int rc = FS_OK;
  if(fat32fs.used){
    int was_faulted = fat32fs.faulted;
    if(!fat32fs.faulted){
      for(int i = 0; i < NINODE; i++){
        if(ntable[i].used && ntable[i].nlink == 0 &&
           fat32_free_chain(ntable[i].first_clus) < 0)
          fat32_fail_metadata_io();
      }
    }
    if(!fat32fs.faulted){
      if(fat32_set_clean_state(1, 1) < 0 || fat32_commit_flush() < 0)
        rc = FS_ERR_IO;
    } else {
      if(!was_faulted)
        rc = FS_ERR_IO;
      bcache_invalidate(&bc);
      if(fat32_set_clean_state(0, 0) == 0)
        (void)bcache_flush(&bc);
    }
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    memset(ntable, 0, sizeof(ntable));
  }
  return rc;
}

static int
fat32_op_fsck(void *ctx, uint dev, uint64 vol_blocks)
{
  (void)ctx;
  (void)dev;

  int mrc = fat32_load_volume_meta(vol_blocks);
  if(mrc != FS_OK){
    memset(&fat32fs, 0, sizeof(fat32fs));
    return mrc;
  }

  uint repairs = 0;
  int frc = fat32_fsck_volume(&repairs);
  if(frc != FS_OK){
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    return frc;
  }

  if(fat32_set_clean_state(1, 1) < 0 || bcache_flush(&bc) < 0){
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    return FS_ERR_IO;
  }

  bcache_invalidate(&bc);
  memset(&fat32fs, 0, sizeof(fat32fs));
  return (int)(repairs > 0x7fffffffU ? 0x7fffffffU : repairs);
}

static int
fat32_op_lookup(void *ctx, uint64 dir_inum, const char *name, uint nlen,
                struct fs_node_info *out)
{
  (void)ctx;
  struct fat32_node *dp = fn_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  if(nlen == 1 && name[0] == '.'){
    dp->vfs_refs++;
    fat32_fill_node(dp, out);
    return FS_OK;
  }

  if(nlen == 2 && name[0] == '.' && name[1] == '.'){
    uchar dotdot[11];
    memset(dotdot, ' ', sizeof(dotdot));
    dotdot[0] = '.';
    dotdot[1] = '.';
    struct fat32_dirent de;
    uint64 entry_off = 0;
    int frc = fat32_find_entry(dp->first_clus, dotdot, &de, &entry_off);
    if(frc == FS_OK){
      if(fat32_first_cluster(&de) == 0){
        struct fat32_node *root = fn_find(fat32fs.root_clus);
        if(root == 0)
          return FS_ERR_BADF;
        root->vfs_refs++;
        fat32_fill_node(root, out);
        return FS_OK;
      }
      struct fat32_node *parent = 0;
      int grc = fn_get_entry(&de, entry_off, 1, &parent);
      if(grc != FS_OK)
        return grc;
      fat32_fill_node(parent, out);
      return FS_OK;
    }
    if(frc != FS_ERR_NOENT)
      return frc;
    dp->vfs_refs++;
    fat32_fill_node(dp, out);
    return FS_OK;
  }

  struct fat32_entry_loc loc;
  int lrc = fat32_locate_entry(dp, name, nlen, &loc);
  if(lrc != FS_OK)
    return lrc;

  struct fat32_node *fn = 0;
  int grc = fn_get_entry(&loc.de, loc.entry_off, 1, &fn);
  if(grc != FS_OK)
    return grc;
  fat32_fill_node(fn, out);
  return FS_OK;
}

static int
fat32_op_create(void *ctx, uint64 dir_inum, const char *name, uint nlen,
                short type, int open_existing, struct fs_node_info *out)
{
  (void)ctx;
  if(fat32fs.faulted)
    return FS_ERR_ROFS;
  struct fat32_node *dp = fn_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  // Check existing entries (including LFN) before restricting new names to 8.3.
  struct fat32_entry_loc loc;
  int lrc = fat32_locate_entry(dp, name, nlen, &loc);
  if(lrc == FS_OK){
    if(open_existing && type == T_FILE && !(loc.de.attr & FAT32_ATTR_DIR)){
      struct fat32_node *ex = 0;
      int grc = fn_get_entry(&loc.de, loc.entry_off, 1, &ex);
      if(grc != FS_OK)
        return grc;
      fat32_fill_node(ex, out);
      return FS_OK;
    }
    return FS_ERR_EXIST;
  }
  if(lrc != FS_ERR_NOENT)
    return lrc;

  if((type != T_FILE && type != T_DIR) || !fat32_valid_lfn_name(name, nlen))
    return FS_ERR_INVAL;
  if(!fn_has_free_slot())
    return FS_ERR_NOMEM;

  uint clus = 0;
  if(type == T_DIR){
    int arc = fat32_alloc_cluster(&clus);
    if(arc != FS_OK)
      return arc;
  }

  uchar attr = (type == T_DIR) ? FAT32_ATTR_DIR : FAT32_ATTR_ARCH;
  uchar name83[11];
  uint64 entry_off = 0;
  uint64 lfn_offs[FAT32_MAX_LFN_SLOTS];
  int lfn_cnt = 0;
  int nrc = fat32_add_named_entry(dp->first_clus, name, nlen, attr, clus, 0,
                                  name83, &entry_off, lfn_offs, &lfn_cnt);
  if(nrc != FS_OK){
    if(clus != 0 && fat32_free_chain(clus) < 0)
      fat32_fail_metadata_io();
    (void)fat32_commit_flush();
    return nrc;
  }

  if(type == T_DIR){
    uchar dot[11], dotdot[11];
    uint64 dot_off = 0;
    memset(dot, ' ', sizeof(dot));
    memset(dotdot, ' ', sizeof(dotdot));
    dot[0] = '.';
    dotdot[0] = '.';
    dotdot[1] = '.';
    uint dotdot_clus = (dp->first_clus == fat32fs.root_clus) ? 0 : dp->first_clus;
    int drc = fat32_add_entry(clus, dot, FAT32_ATTR_DIR, clus, 0, &dot_off);
    if(drc == FS_OK)
      drc = fat32_add_entry(clus, dotdot, FAT32_ATTR_DIR, dotdot_clus, 0, &dot_off);
    if(drc != FS_OK){
      if(fat32_remove_entry(entry_off) < 0)
        fat32_fail_metadata_io();
      for(int i = 0; i < lfn_cnt; i++){
        if(fat32_remove_entry(lfn_offs[i]) < 0)
          fat32_fail_metadata_io();
      }
      if(fat32_free_chain(clus) < 0)
        fat32_fail_metadata_io();
      (void)fat32_commit_flush();
      return drc;
    }
  }

  struct fat32_dirent de;
  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, sizeof(name83));
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = 0;

  struct fat32_node *fn = 0;
  int grc = fn_get_entry(&de, entry_off, 1, &fn);
  if(grc != FS_OK){
    if(fat32_remove_entry(entry_off) < 0)
      fat32_fail_metadata_io();
    for(int i = 0; i < lfn_cnt; i++){
      if(fat32_remove_entry(lfn_offs[i]) < 0)
        fat32_fail_metadata_io();
    }
    if(clus != 0 && fat32_free_chain(clus) < 0)
      fat32_fail_metadata_io();
    (void)fat32_commit_flush();
    return grc;
  }

  if(fat32_commit_flush() < 0){
    fn_free_slot(fn);
    return FS_ERR_IO;
  }

  fat32_fill_node(fn, out);
  return FS_OK;
}

static int
fat32_op_unlink(void *ctx, uint64 dir_inum, const char *name, uint nlen)
{
  (void)ctx;
  if(fat32fs.faulted)
    return FS_ERR_ROFS;
  struct fat32_node *dp = fn_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;

  struct fat32_entry_loc loc;
  int lrc = fat32_locate_entry(dp, name, nlen, &loc);
  if(lrc != FS_OK)
    return lrc;

  struct fat32_node *target = 0;
  int grc = fn_get_entry(&loc.de, loc.entry_off, 0, &target);
  if(grc != FS_OK)
    return grc;
  if(target == dp){
    fn_release_temp(target);
    return FS_ERR_INVAL;
  }

  if(target->type == T_DIR){
    int erc = fat32_check_dir_empty(target);
    if(erc != FS_OK){
      fn_release_temp(target);
      return erc;
    }
  }

  // Delete 8.3 entry before LFN slots so an interrupted unlink never leaves
  // an orphaned short-name alias visible on disk.
  if(fat32_remove_entry(loc.entry_off) < 0){
    fn_release_temp(target);
    return FS_ERR_IO;
  }
  for(int i = 0; i < loc.lfn_cnt; i++){
    if(fat32_remove_entry(loc.lfn_offs[i]) < 0)
      fat32_fail_metadata_io();
  }

  target->dirent_off = 0;
  target->nlink = 0;
  target->unlinked = 1;

  if(target->vfs_refs == 0){
    int frc = fat32_free_chain(target->first_clus);
    fn_free_slot(target);
    if(frc < 0){
      fat32_fail_metadata_io();
      return FS_ERR_IO;
    }
  }

  if(fat32_commit_flush() < 0)
    return FS_ERR_IO;
  return FS_OK;
}

static int
fat32_readdir_flush(uint64 rcvid, uint *tot_io, uint *blen_io)
{
  uint blen = *blen_io;
  if(blen == 0)
    return FS_OK;
  if(ipc_grant_write(rcvid, 0, *tot_io, readdir_batch, blen) != EIPC_OK)
    return FS_ERR_INVAL;
  *tot_io += blen;
  *blen_io = 0;
  return FS_OK;
}

static int
fat32_readdir_to_grant(struct fat32_node *fn, uint64 rcvid, uint *off, uint n)
{
  struct fat32_dirent de;
  char name83_str[16];
  uint tot = 0;
  uint blen = 0;

  if(n == 0)
    return 0;

  uint cur = *off;
  if(cur % sizeof(de) != 0)
    return FS_ERR_INVAL;
  uint staged_off = cur;

  memset(&lfn_scratch, 0, sizeof(lfn_scratch));
  for(;;){
    uint clus = 0;
    int crc = fat32_cluster_at(fn, cur / fat32fs.cluster_size, 0, &clus);
    if(crc != FS_OK){
      if(blen > 0 && fat32_readdir_flush(rcvid, &tot, &blen) == FS_OK)
        *off = staged_off;
      return tot ? (int)tot : crc;
    }
    if(clus < 2)
      break;
    uint pos = cur % fat32fs.cluster_size;
    int stop = 0;
    int err_rc = 0;
    for(; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint64 deoff = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(deoff, &de) < 0){
        if(blen > 0 && fat32_readdir_flush(rcvid, &tot, &blen) == FS_OK)
          *off = staged_off;
        return tot ? (int)tot : FS_ERR_IO;
      }
      if(de.name[0] == 0x00){
        if(blen > 0){
          if(fat32_readdir_flush(rcvid, &tot, &blen) != FS_OK)
            return tot ? (int)tot : FS_ERR_INVAL;
        }
        *off = cur;
        return (int)tot;
      }
      uint next_cur = cur + (uint)sizeof(de);
      if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN && de.name[0] != 0xe5){
        fat32_lfn_feed(&lfn_scratch, &de, deoff);
        cur = next_cur;
        continue;
      }
      if(!fat32_is_valid_entry(&de)){
        fat32_lfn_reset(&lfn_scratch);
        cur = next_cur;
        if(blen == 0 && tot == 0)
          *off = cur;
        continue;
      }

      int llen = 0;
      int has_lfn = fat32_lfn_take(&lfn_scratch, &de, lfn_name_scratch, &llen, 0, 0);
      const char *ename;
      uint nlen;
      if(has_lfn && llen > 0){
        ename = lfn_name_scratch;
        nlen = (uint)llen;
      } else {
        fat32_name_from83(&de, name83_str);
        ename = name83_str;
        nlen = strlen(name83_str);
      }
      if(nlen == 0){
        cur = next_cur;
        continue;
      }

      uint reclen = FS_DIRENT_RECLEN(nlen);
      if(tot + blen + reclen > n){
        stop = 1;
        if(tot == 0 && blen == 0)
          err_rc = FS_ERR_INVAL;
        break;
      }

      if(blen + reclen > sizeof(readdir_batch)){
        if(fat32_readdir_flush(rcvid, &tot, &blen) != FS_OK)
          return tot ? (int)tot : FS_ERR_INVAL;
        *off = staged_off;
      }

      uint fclus = fat32_first_cluster(&de);
      uint8 etype = (de.attr & FAT32_ATTR_DIR) ? T_DIR : T_FILE;
      uint64 ino;
      if(etype == T_DIR){
        ino = (uint64)(fclus ? fclus : fat32fs.root_clus);
      } else {
        struct fat32_node *live = fn_find_file_by_off(deoff);
        ino = (live != 0) ? live->inum : fn_mint_file_inum(deoff);
      }
      blen += fs_dirent_pack(readdir_batch + blen, ino, etype, ename, nlen);
      cur = next_cur;
      staged_off = cur;
    }
    if(err_rc < 0)
      return err_rc;
    if(stop)
      break;
  }

  if(blen > 0){
    if(fat32_readdir_flush(rcvid, &tot, &blen) != FS_OK)
      return tot ? (int)tot : FS_ERR_INVAL;
    *off = staged_off;
  } else if(tot == 0){
    *off = cur;
  }
  return (int)tot;
}

static uchar fat32_zero_blk[BLK_BSIZE];

static int
fat32_op_read(void *ctx, uint64 rcvid, uint64 inum,
              uint *off_io, uint *tot_io, uint n)
{
  (void)ctx;
  struct fat32_node *fn = fn_find_pinned(inum);
  if(fn == 0)
    return FS_ERR_BADF;
  if(fn->type == T_DIR)
    return FS_ERR_ISDIR;

  uint tot = *tot_io;
  uint off = *off_io;
  if(tot >= n || off >= fn->size)
    return (int)tot;
  uint rem = n - tot;
  if(rem > fn->size - off)
    rem = fn->size - off;
  uint end_tot = tot + rem;

  while(tot < end_tot){
    uint clus = 0;
    int crc = fat32_cluster_at_try(fn, off / fat32fs.cluster_size, &clus);
    if(crc != FS_OK){
      *off_io = off;
      *tot_io = tot;
      return crc;
    }
    uint coff = off % fat32fs.cluster_size;
    uint m = fat32_min(end_tot - tot, fat32fs.cluster_size - coff);
    if(clus == 0){
      m = fat32_min(m, BLK_BSIZE);
      if(ipc_grant_write(rcvid, 0, tot, fat32_zero_blk, m) != EIPC_OK)
        return FS_ERR_INVAL;
    } else {
      uint64 byte_off = fat32_clus_offset(clus) + coff;
      uint64 blk = byte_off / BLK_BSIZE;
      uint boff = (uint)(byte_off % BLK_BSIZE);
      m = fat32_min(m, BLK_BSIZE - boff);

      int st = 0;
      struct bbuf *bp = bcache_try_read(&bc, blk, &st);
      if(bp == 0){
        if(st > 0){
          uint clus_rem = fat32_min(end_tot - tot, fat32fs.cluster_size - coff);
          uint64 last_blk = (byte_off + clus_rem - 1) / BLK_BSIZE;
          for(uint64 pblk = blk + 1;
              pblk <= last_blk && pblk < blk + BCACHE_PIPE_SLOTS;
              pblk++){
            bcache_prefetch(&bc, pblk);
          }
          *off_io = off;
          *tot_io = tot;
          return FS_ERR_AGAIN;
        }
        return FS_ERR_IO;
      }
      int rc = ipc_grant_write(rcvid, 0, tot, bp->data + boff, m);
      bcache_relse(&bc, bp);
      if(rc != EIPC_OK)
        return FS_ERR_INVAL;
    }
    tot += m;
    off += m;
  }

  *off_io = off;
  *tot_io = tot;
  return (int)tot;
}

static int
fat32_op_readdir(void *ctx, uint64 rcvid, uint64 inum, uint *off_io, uint n)
{
  (void)ctx;
  struct fat32_node *fn = fn_find_pinned(inum);
  if(fn == 0)
    return FS_ERR_BADF;
  if(fn->type != T_DIR)
    return FS_ERR_NOTDIR;
  return fat32_readdir_to_grant(fn, rcvid, off_io, n);
}

static int
fat32_op_write(void *ctx, uint64 rcvid, uint64 inum, uint off, uint n)
{
  (void)ctx;
  if(fat32fs.faulted)
    return FS_ERR_ROFS;
  struct fat32_node *fn = fn_find_pinned(inum);
  if(fn == 0)
    return FS_ERR_BADF;
  if(fn->type != T_FILE)
    return FS_ERR_ISDIR;

  if(off > fn->size || off + n < off)
    return FS_ERR_INVAL;
  if(n == 0)
    return 0;

  uchar buf[BLK_BSIZE];
  uint old_size = fn->size;
  uint tot = 0;
  int err = 0;
  int allocated = 0;

  while(tot < n){
    uint m = fat32_min(n - tot, fat32fs.cluster_size - (off % fat32fs.cluster_size));
    m = fat32_min(m, BLK_BSIZE);
    if(ipc_grant_read(rcvid, 0, buf, tot, m) != EIPC_OK){
      err = FS_ERR_INVAL;
      break;
    }
    int full_clus = ((off % fat32fs.cluster_size) == 0 &&
                     m == fat32fs.cluster_size);
    if(fn->first_clus == 0){
      uint clus = 0;
      int arc = fat32_alloc_cluster_opt((off == 0 && full_clus) ? 0 : 1, &clus);
      if(arc != FS_OK){
        err = arc;
        break;
      }
      fn->first_clus = clus;
      fn->cache_clus_idx = 0;
      fn->cache_clus_no = clus;
      allocated = 1;
    }
    uint clus = 0;
    int crc = fat32_cluster_at_opt(fn, off / fat32fs.cluster_size, 1,
                                   full_clus ? 0 : 1, &clus, &allocated);
    if(crc != FS_OK){
      err = crc;
      break;
    }
    if(bcache_write_bytes_dirty(&bc,
                                fat32_clus_offset(clus) + (off % fat32fs.cluster_size),
                                buf, m) != (int)m){
      err = FS_ERR_IO;
      break;
    }
    tot += m;
    off += m;
  }

  if(tot > 0){
    if(off > fn->size)
      fn->size = off;
    if(fat32_sync_node(fn) < 0 || fat32_commit_flush() < 0){
      fn->size = old_size;
      fat32_fail_metadata_io();
      return FS_ERR_IO;
    }
    return (int)tot;
  }
  if(allocated)
    fat32_fail_metadata_io();
  return err ? err : FS_ERR_IO;
}

static int
fat32_op_stat(void *ctx, uint64 inum, struct fs_stat_info *out)
{
  (void)ctx;
  struct fat32_node *fn = fn_find_pinned(inum);
  if(fn == 0)
    return FS_ERR_BADF;

  out->type = fn->type;
  out->nlink = fn->nlink;
  out->size = (uint64)fn->size;
  return FS_OK;
}

static int
fat32_op_trunc(void *ctx, uint64 inum)
{
  (void)ctx;
  if(fat32fs.faulted)
    return FS_ERR_ROFS;
  struct fat32_node *fn = fn_find_pinned(inum);
  if(fn == 0)
    return FS_ERR_BADF;
  if(fn->type != T_FILE)
    return FS_ERR_ISDIR;

  if(fn->first_clus >= 2){
    if(fat32_free_chain(fn->first_clus) < 0){
      fat32_fail_metadata_io();
      (void)fat32_commit_flush();
      return FS_ERR_IO;
    }
    fn->first_clus = 0;
    fn->cache_clus_idx = 0;
    fn->cache_clus_no = 0;
  }
  fn->size = 0;
  if(fat32_sync_node(fn) < 0){
    // Keep fn->size == 0 since clusters were already freed; restoring old_size
    // would fabricate zero-filled reads for freed data.
    fat32_fail_metadata_io();
    (void)fat32_commit_flush();
    return FS_ERR_IO;
  }
  if(fat32_commit_flush() < 0){
    fat32_fail_metadata_io();
    return FS_ERR_IO;
  }
  return FS_OK;
}

static void
fat32_op_forget(void *ctx, uint64 inum, uint64 nlookup)
{
  (void)ctx;
  struct fat32_node *fn = fn_find(inum);
  if(fn != 0 && nlookup > 0){
    if(nlookup >= fn->vfs_refs)
      fn->vfs_refs = 0;
    else
      fn->vfs_refs -= nlookup;

    if(fn->vfs_refs == 0){
      if(fn->nlink == 0 && !fat32fs.faulted){
        if(fat32_free_chain(fn->first_clus) < 0)
          fat32_fail_metadata_io();
        (void)fat32_commit_flush();
      }
      fn_free_slot(fn);
    }
  }
}

static const struct fs_ops fat32_ops = {
  .teardown = fat32_op_teardown,
  .mount    = fat32_op_mount,
  .unmount  = fat32_op_unmount,
  .fsck     = fat32_op_fsck,
  .lookup   = fat32_op_lookup,
  .create   = fat32_op_create,
  .mknod    = 0,
  .unlink   = fat32_op_unlink,
  .link     = 0,
  .read     = fat32_op_read,
  .readdir  = fat32_op_readdir,
  .write    = fat32_op_write,
  .stat     = fat32_op_stat,
  .trunc    = fat32_op_trunc,
  .forget   = fat32_op_forget,
};

int
main(void)
{
  int recv_cap = ipc_cap_find(CAP_NAME_SELF);
  blk_cap = ipc_cap_find(CAP_NAME_BLKD);
  if(recv_cap < 0 || blk_cap < 0)
    exit(1);

  if(fs_server_init(&fs_srv, recv_cap, blk_cap, &fat32_ops, 0) < 0)
    exit(1);
  fs_server_run(&fs_srv);
  exit(0);
}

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

#include "kernel/types.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fs.h"
#include "kernel/ipc.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/user.h"
#include "user/ipc_loop.h"
#include "user/bcache.h"

#define FAT32_SIG0           0x55U
#define FAT32_SIG1           0xAAU
#define FAT32_ROOT_INO       2U
#define FAT32_EOC            0x0ffffff8U
#define FAT32_MASK           0x0fffffffU
#define FAT32_FILE_INO_BIT   0x40000000U
#define FAT32_MAX_LFN_SLOTS  20

#define FAT32_ATTR_VOL       0x08U
#define FAT32_ATTR_DIR       0x10U
#define FAT32_ATTR_ARCH      0x20U
#define FAT32_ATTR_LFN       0x0fU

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
#define BPB_FSTYPE           82
#define BPB_BOOTSIG          510

struct fat32_fs {
  int    used;
  uint   bytes_per_sec;
  uint   sec_per_clus;
  uint   cluster_size;
  uint   rsvd_sec;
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
  uint   inum;
  uint64 vfs_refs;
  short  type;
  short  nlink;
  uint   size;
  uint   first_clus;
  uint   dirent_off;
  uint   cache_clus_idx;
  uint   cache_clus_no;
};

struct fat32_lfn {
  int   expect;
  int   ready;
  uchar cksum;
  int   endpos;
  char  name[DIRSIZ];
  uint  slot_offs[FAT32_MAX_LFN_SLOTS];
  int   slot_cnt;
};

struct fat32_entry_loc {
  struct fat32_dirent de;
  uint entry_off;
  uint lfn_offs[FAT32_MAX_LFN_SLOTS];
  int  lfn_cnt;
};

static int recv_cap = -1;
static int blk_cap = -1;
static uint64 client_badge;       // Capability badge of the VFS session owning this mount

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct fat32_fs fat32fs;
static struct fat32_node ntable[NINODE];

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

static uint
fat32_clus_offset(uint clus)
{
  return (fat32fs.data_start_sec + (clus - 2) * fat32fs.sec_per_clus) *
         fat32fs.bytes_per_sec;
}

static uint
fat32_fat_offset(uint fatno, uint clus)
{
  return (fat32fs.rsvd_sec + fatno * fat32fs.fat_sz) * fat32fs.bytes_per_sec +
         clus * 4U;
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

// ---- IPC helpers ----

static struct ipc_loop srv_loop;

static void
reply_status(uint64 rcvid, int status)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  ipc_loop_reply(&srv_loop, rcvid, &rep);
}

static void
reply_node(uint64 rcvid, const struct fat32_node *fn)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)fn->inum;
  rep.data[1] = (uint64)(ushort)fn->type;
  rep.data[2] = 0;
  rep.data[3] = 0;
  ipc_loop_reply(&srv_loop, rcvid, &rep);
}

static int
read_name_grant(const struct ipc_request_msg *req, char out[FS_MAXNAME + 1], uint *len_out)
{
  uint32 glen = req->grant_len[0];
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 ||
     glen == 0 || glen > FS_MAXNAME)
    return -1;

  if(ipc_grant_read(req->rcvid, 0, out, 0, glen) != EIPC_OK)
    return -1;

  for(uint32 i = 0; i < glen; i++){
    if(out[i] == '\0' || out[i] == '/')
      return -1;
  }
  out[glen] = '\0';
  *len_out = glen;
  return 0;
}

// ---- Node table management ----

static struct fat32_node *
fn_find(uint inum)
{
  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && ntable[i].inum == inum)
      return &ntable[i];
  }
  return 0;
}

static struct fat32_node *
fn_find_pinned(uint inum)
{
  struct fat32_node *fn = fn_find(inum);
  if(fn == 0 || fn->vfs_refs == 0)
    return 0;
  return fn;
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

static uint
fn_mint_file_inum(uint entry_off)
{
  uint base = (entry_off >> 5) & 0x000fffffU;
  for(uint gen = 0; gen < 1024U; gen++){
    uint cand = FAT32_FILE_INO_BIT | (gen << 20) | base;
    if(fn_find(cand) == 0)
      return cand;
  }
  return 0;
}

static struct fat32_node *
fn_get_entry(const struct fat32_dirent *de, uint entry_off, int pin)
{
  uint clus = fat32_first_cluster(de);

  if(de->attr & FAT32_ATTR_DIR){
    if(clus < 2 || clus > fat32fs.nclus + 1)
      return 0;
    for(int i = 0; i < NINODE; i++){
      if(ntable[i].used && !ntable[i].unlinked &&
         ntable[i].type == T_DIR && ntable[i].inum == clus){
        if(pin)
          ntable[i].vfs_refs++;
        return &ntable[i];
      }
    }
    struct fat32_node *fn = fn_alloc_slot();
    if(fn == 0)
      return 0;
    fn->inum = clus;
    fn->vfs_refs = pin ? 1 : 0;
    fn->type = T_DIR;
    fn->nlink = 1;
    fn->size = 0;
    fn->first_clus = clus;
    fn->dirent_off = (clus == fat32fs.root_clus) ? 0 : entry_off;
    return fn;
  }

  if(entry_off == 0 || (clus != 0 && (clus < 2 || clus > fat32fs.nclus + 1)))
    return 0;

  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && !ntable[i].unlinked &&
       ntable[i].type == T_FILE && ntable[i].dirent_off == entry_off){
      if(pin)
        ntable[i].vfs_refs++;
      return &ntable[i];
    }
  }

  uint inum = fn_mint_file_inum(entry_off);
  if(inum == 0)
    return 0;
  struct fat32_node *fn = fn_alloc_slot();
  if(fn == 0)
    return 0;
  fn->inum = inum;
  fn->vfs_refs = pin ? 1 : 0;
  fn->type = T_FILE;
  fn->nlink = 1;
  fn->size = de->size;
  fn->first_clus = clus;
  fn->dirent_off = entry_off;
  return fn;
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
fat32_write_fat(uint clus, uint val)
{
  uchar buf[4];
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return -1;
  fat32_put32(buf, val & FAT32_MASK);
  for(uint i = 0; i < fat32fs.num_fats; i++){
    if(bcache_write_bytes(&bc, fat32_fat_offset(i, clus), buf, sizeof(buf)) !=
       (int)sizeof(buf))
      return -1;
  }
  return 0;
}

static int
fat32_zero_cluster(uint clus)
{
  uchar zero[BSIZE];
  if(clus < 2 || clus > fat32fs.nclus + 1)
    return -1;
  memset(zero, 0, sizeof(zero));
  for(uint off = 0; off < fat32fs.cluster_size; ){
    uint n = fat32_min(BSIZE, fat32fs.cluster_size - off);
    if(bcache_write_bytes(&bc, fat32_clus_offset(clus) + off, zero, n) != (int)n)
      return -1;
    off += n;
  }
  return 0;
}

static uint
fat32_find_free_clus(void)
{
  uint start = fat32fs.next_free;
  if(start < 2 || start > fat32fs.nclus + 1)
    start = 2;
  uint clus = start;

  for(;;){
    uint val = 0;
    if(fat32_read_fat(clus, &val) < 0)
      return 0;
    if(val == 0)
      return clus;
    clus++;
    if(clus > fat32fs.nclus + 1)
      clus = 2;
    if(clus == start)
      return 0;
  }
}

static uint
fat32_alloc_cluster_opt(int zero_data)
{
  uint clus = fat32_find_free_clus();
  if(clus == 0)
    return 0;
  if(zero_data && fat32_zero_cluster(clus) < 0)
    return 0;
  if(fat32_write_fat(clus, FAT32_EOC) < 0)
    return 0;
  fat32fs.next_free = clus + 1;
  return clus;
}

static uint
fat32_alloc_cluster(void)
{
  return fat32_alloc_cluster_opt(1);
}

static int
fat32_link_fat_pair(uint prev_clus, uint newclus)
{
  for(uint i = 0; i < fat32fs.num_fats; i++){
    uint off_prev = fat32_fat_offset(i, prev_clus);
    uint off_new = fat32_fat_offset(i, newclus);
    if(off_prev / BSIZE == off_new / BSIZE){
      struct bbuf *bp = bcache_read(&bc, off_new / BSIZE);
      if(bp == 0)
        return -1;
      fat32_put32(bp->data + (off_new % BSIZE), FAT32_EOC);
      fat32_put32(bp->data + (off_prev % BSIZE), newclus & FAT32_MASK);
      int rc = bcache_write(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0)
        return -1;
    } else {
      uchar b_eoc[4], b_lnk[4];
      fat32_put32(b_eoc, FAT32_EOC);
      fat32_put32(b_lnk, newclus & FAT32_MASK);
      if(bcache_write_bytes(&bc, off_new, b_eoc, 4) != 4 ||
         bcache_write_bytes(&bc, off_prev, b_lnk, 4) != 4)
        return -1;
    }
  }
  return 0;
}

static uint
fat32_append_cluster_opt(uint prev_clus, int zero_data)
{
  uint newclus = fat32_find_free_clus();
  if(newclus == 0)
    return 0;
  if(zero_data && fat32_zero_cluster(newclus) < 0)
    return 0;
  if(fat32_link_fat_pair(prev_clus, newclus) < 0)
    return 0;
  fat32fs.next_free = newclus + 1;
  return newclus;
}

static uint
fat32_append_cluster(uint prev_clus)
{
  return fat32_append_cluster_opt(prev_clus, 1);
}

static void
fat32_free_after(uint first)
{
  if(first < 2)
    return;
  uint cur = 0;
  if(fat32_read_fat(first, &cur) < 0)
    return;
  fat32_write_fat(first, FAT32_EOC);

  uint hops = 0;
  while(!fat32_is_eoc(cur) && cur >= 2){
    if(++hops > fat32fs.nclus)
      break;
    uint next = 0;
    if(fat32_read_fat(cur, &next) < 0)
      break;
    fat32_write_fat(cur, 0);
    if(cur < fat32fs.next_free)
      fat32fs.next_free = cur;
    cur = next;
  }
}

static void
fat32_free_chain(uint first)
{
  fat32_free_after(first);
  if(first >= 2){
    fat32_write_fat(first, 0);
    if(first < fat32fs.next_free)
      fat32fs.next_free = first;
  }
}

static uint
fat32_cluster_at_opt(struct fat32_node *fn, uint index, int alloc, int zero_data)
{
  uint clus, cur, hops = 0;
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
    if(++hops > fat32fs.nclus)
      return 0;
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return 0;
    if(fat32_is_eoc(next)){
      if(!alloc)
        return 0;
      next = fat32_append_cluster_opt(clus, (cur + 1 == index) ? zero_data : 1);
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

static uint
fat32_cluster_at(struct fat32_node *fn, uint index, int alloc)
{
  return fat32_cluster_at_opt(fn, index, alloc, 1);
}

static int
fat32_read_entry(uint off, struct fat32_dirent *de)
{
  return bcache_read_bytes(&bc, off, (uchar *)de, sizeof(*de)) ==
         (int)sizeof(*de) ? 0 : -1;
}

static int
fat32_write_entry(uint off, const struct fat32_dirent *de)
{
  return bcache_write_bytes(&bc, off, (const uchar *)de, sizeof(*de)) ==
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
    if(i >= 8 || name[i] == '/' || name[i] == ' ')
      return -1;
    out[i] = (uchar)fat32_toupper(name[i]);
  }
  if(i == 0)
    return -1;

  if(i < nlen && name[i] == '.'){
    i++;
    uint j = 0;
    for(; i < nlen; i++, j++){
      if(j >= 3 || name[i] == '/' || name[i] == '.' || name[i] == ' ')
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
fat32_lfn_feed(struct fat32_lfn *st, const struct fat32_dirent *de, uint slot_off)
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
    if(pos < DIRSIZ && pos < st->endpos)
      st->name[pos] = (w < 0x80) ? (char)w : '?';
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
               char *name, int *len, uint *lfn_offs, int *lfn_cnt)
{
  int ok = st->ready && st->cksum == fat32_lfn_checksum(de->name);
  if(ok){
    memmove(name, st->name, DIRSIZ);
    *len = st->endpos;
    if(lfn_offs && lfn_cnt){
      memmove(lfn_offs, st->slot_offs, (uint)st->slot_cnt * sizeof(uint));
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
  if(llen <= DIRSIZ){
    if(qlen != llen)
      return 0;
  } else {
    if(qlen != DIRSIZ)
      return 0;
    llen = DIRSIZ;
  }
  for(int i = 0; i < llen; i++){
    if(fat32_tolower(query[i]) != fat32_tolower(lname[i]))
      return 0;
  }
  return 1;
}

static int
fat32_find_entry(uint dir_clus, const uchar name83[11],
                 struct fat32_dirent *out, uint *entry_off)
{
  struct fat32_dirent de;
  uint clus = dir_clus;
  uint hops = 0;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return -1;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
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
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0 || fat32_is_eoc(next))
      break;
    clus = next;
  }
  return -1;
}

static int
fat32_locate_entry(struct fat32_node *dp, const char *name, uint qlen,
                   struct fat32_entry_loc *out)
{
  if(dp->type != T_DIR || qlen == 0)
    return -1;

  uchar name83[11];
  int has_name83 = (fat32_name83(name, qlen, name83) == 0);
  struct fat32_lfn st;
  memset(&st, 0, sizeof(st));

  struct fat32_dirent de;
  struct fat32_entry_loc alias_loc;
  int has_alias = 0;
  char lname[DIRSIZ];
  uint lfn_offs[FAT32_MAX_LFN_SLOTS];
  int lfn_cnt = 0, llen = 0;

  uint clus = dp->first_clus;
  uint hops = 0;
  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return -1;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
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
      int has_lfn = fat32_lfn_take(&st, &de, lname, &llen, lfn_offs, &lfn_cnt);
      if((has_name83 && memcmp(de.name, name83, 11) == 0) ||
         (has_lfn && llen <= DIRSIZ &&
          fat32_lfn_match(name, (int)qlen, lname, llen))){
        if(out){
          out->de = de;
          out->entry_off = off;
          out->lfn_cnt = lfn_cnt;
          if(lfn_cnt > 0)
            memmove(out->lfn_offs, lfn_offs, (uint)lfn_cnt * sizeof(uint));
        }
        return 0;
      }
      if(!has_alias && has_lfn && llen > DIRSIZ &&
         fat32_lfn_match(name, (int)qlen, lname, llen)){
        has_alias = 1;
        alias_loc.de = de;
        alias_loc.entry_off = off;
        alias_loc.lfn_cnt = lfn_cnt;
        if(lfn_cnt > 0)
          memmove(alias_loc.lfn_offs, lfn_offs, (uint)lfn_cnt * sizeof(uint));
      }
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0 || fat32_is_eoc(next))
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
fat32_find_free_entry(uint dir_clus, uint *entry_off)
{
  struct fat32_dirent de;
  uint clus = dir_clus;
  uint hops = 0;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return -1;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
        return -1;
      if(de.name[0] == 0x00 || de.name[0] == 0xe5){
        *entry_off = off;
        return 0;
      }
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0)
      return -1;
    if(fat32_is_eoc(next))
      break;
    clus = next;
  }

  uint newclus = fat32_append_cluster(clus);
  if(newclus == 0)
    return -1;
  *entry_off = fat32_clus_offset(newclus);
  return 0;
}

static int
fat32_remove_entry(uint entry_off)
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
                uchar attr, uint clus, uint size, uint *entry_off)
{
  if(fat32_find_free_entry(dir_clus, entry_off) < 0)
    return -1;
  struct fat32_dirent de;
  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, 11);
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = size;
  return fat32_write_entry(*entry_off, &de);
}

static int
fat32_is_dir_empty(struct fat32_node *fn)
{
  struct fat32_dirent de;
  uint clus = fn->first_clus;
  uint hops = 0;

  while(clus >= 2){
    if(++hops > fat32fs.nclus)
      return 0;
    for(uint pos = 0; pos < fat32fs.cluster_size; pos += sizeof(de)){
      uint off = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(off, &de) < 0)
        return 0;
      if(de.name[0] == 0x00)
        return 1;
      if(!fat32_is_valid_entry(&de))
        continue;
      if(!(de.name[0] == '.' && de.name[1] == ' ') &&
         !(de.name[0] == '.' && de.name[1] == '.' && de.name[2] == ' '))
        return 0;
    }
    uint next = 0;
    if(fat32_read_fat(clus, &next) < 0 || fat32_is_eoc(next))
      break;
    clus = next;
  }
  return 1;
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
  if(total_bytes > 0xffffffffULL || total_bytes > vol_blocks * BSIZE)
    return -1;

  uint64 data_start = (uint64)fs->rsvd_sec + (uint64)fs->num_fats * fs->fat_sz;
  if(data_start >= fs->total_sec)
    return -1;

  fs->data_start_sec = (uint)data_start;
  fs->data_sec = fs->total_sec - fs->data_start_sec;
  fs->cluster_size = fs->bytes_per_sec * fs->sec_per_clus;
  fs->nclus = fs->data_sec / fs->sec_per_clus;
  if(fs->cluster_size == 0 || fs->nclus == 0 || fs->root_clus > fs->nclus + 1)
    return -1;

  uint64 fat_bytes = (uint64)fs->fat_sz * fs->bytes_per_sec;
  uint64 needed = ((uint64)fs->nclus + 2) * 4ULL;
  if(fat_bytes < needed)
    return -1;
  return 0;
}

// ---- FS_OP_* RPC handlers ----

static int
active_session_ok(const struct ipc_request_msg *req)
{
  return fat32fs.used && req->badge != 0 && req->badge == client_badge;
}

static void
fat32_teardown_session(uint64 next_badge)
{
  if(fat32fs.used){
    for(int i = 0; i < NINODE; i++){
      if(ntable[i].used && ntable[i].nlink == 0)
        fat32_free_chain(ntable[i].first_clus);
    }
    bcache_invalidate(&bc);
    memset(&fat32fs, 0, sizeof(fat32fs));
    memset(ntable, 0, sizeof(ntable));
  }
  client_badge = next_badge;
}

static void
handle_mount(const struct ipc_request_msg *req)
{
  if(req->badge == 0 || req->badge < client_badge){
    reply_status(req->rcvid, -1);
    return;
  }
  if(fat32fs.used){
    if(req->badge == client_badge){
      reply_status(req->rcvid, -1);
      return;
    }
    // Replacement vfsd session (strictly newer CAP_W badge minted by init):
    // reclaim FAT cluster chains of any open-but-unlinked (nlink == 0) nodes
    // pinned by the dead VFS instance before resetting mount state.
    fat32_teardown_session(req->badge);
  }

  struct ipc_request_msg breq;
  struct ipc_reply_msg brep;
  memset(&breq, 0, sizeof(breq));
  memset(&brep, 0, sizeof(brep));
  breq.tag = BLK_OP_INFO;
  if(ipc_call(blk_cap, &breq, &brep) != EIPC_OK || brep.status < 0 ||
     brep.data[1] != BSIZE || brep.data[3] != req->data[0]){
    reply_status(req->rcvid, -1);
    return;
  }
  uint64 vol_blocks = brep.data[0];

  if(bcache_init(&bc, bbufs, NBUF, blk_cap) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  memset(ntable, 0, sizeof(ntable));

  uchar boot[BSIZE];
  struct fat32_fs fs;
  if(bcache_read_bytes(&bc, 0, boot, sizeof(boot)) != (int)sizeof(boot) ||
     fat32_parse_bpb(boot, vol_blocks, &fs) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  fat32fs = fs;
  fat32fs.used = 1;
  fat32fs.next_free = 2;

  struct fat32_node *root = fn_alloc_slot();
  if(root == 0){
    memset(&fat32fs, 0, sizeof(fat32fs));
    reply_status(req->rcvid, -1);
    return;
  }
  root->inum = fat32fs.root_clus;
  root->vfs_refs = 1;
  root->type = T_DIR;
  root->nlink = 1;
  root->size = 0;
  root->first_clus = fat32fs.root_clus;
  root->dirent_off = 0;

  client_badge = req->badge;
  reply_node(req->rcvid, root);
}

static void
handle_unmount(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }
  for(int i = 0; i < NINODE; i++){
    if(ntable[i].used && ntable[i].vfs_refs > 0){
      reply_status(req->rcvid, -1);
      return;
    }
  }
  fat32_teardown_session(client_badge);
  reply_status(req->rcvid, 0);
}

static void
handle_lookup(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *dp = fn_find_pinned((uint)req->data[0]);
  if(dp == 0 || dp->type != T_DIR){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[FS_MAXNAME + 1];
  uint nlen = 0;
  if(read_name_grant(req, name, &nlen) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(nlen == 1 && name[0] == '.'){
    dp->vfs_refs++;
    reply_node(req->rcvid, dp);
    return;
  }

  if(nlen == 2 && name[0] == '.' && name[1] == '.'){
    uchar dotdot[11];
    memset(dotdot, ' ', sizeof(dotdot));
    dotdot[0] = '.';
    dotdot[1] = '.';
    struct fat32_dirent de;
    uint entry_off = 0;
    if(fat32_find_entry(dp->first_clus, dotdot, &de, &entry_off) == 0){
      if(fat32_first_cluster(&de) == 0){
        struct fat32_node *root = fn_find(fat32fs.root_clus);
        if(root == 0){
          reply_status(req->rcvid, -1);
          return;
        }
        root->vfs_refs++;
        reply_node(req->rcvid, root);
        return;
      }
      struct fat32_node *parent = fn_get_entry(&de, entry_off, 1);
      if(parent == 0){
        reply_status(req->rcvid, -1);
        return;
      }
      reply_node(req->rcvid, parent);
      return;
    }
    dp->vfs_refs++;
    reply_node(req->rcvid, dp);
    return;
  }

  struct fat32_entry_loc loc;
  if(fat32_locate_entry(dp, name, nlen, &loc) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *fn = fn_get_entry(&loc.de, loc.entry_off, 1);
  if(fn == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  reply_node(req->rcvid, fn);
}

static void
handle_create(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *dp = fn_find_pinned((uint)req->data[0]);
  short type = (short)req->data[1];
  int open_existing = (int)req->data[2];
  if(dp == 0 || dp->type != T_DIR || dp->nlink < 1){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[FS_MAXNAME + 1];
  uint nlen = 0;
  if(read_name_grant(req, name, &nlen) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  if((nlen == 1 && name[0] == '.') ||
     (nlen == 2 && name[0] == '.' && name[1] == '.')){
    reply_status(req->rcvid, -1);
    return;
  }

  // Check existing entries (including LFN) before restricting new names to 8.3.
  struct fat32_entry_loc loc;
  if(fat32_locate_entry(dp, name, nlen, &loc) == 0){
    if(open_existing && type == T_FILE && !(loc.de.attr & FAT32_ATTR_DIR)){
      struct fat32_node *ex = fn_get_entry(&loc.de, loc.entry_off, 1);
      if(ex == 0){
        reply_status(req->rcvid, -1);
        return;
      }
      reply_node(req->rcvid, ex);
      return;
    }
    reply_status(req->rcvid, -1);
    return;
  }

  uchar name83[11];
  if((type != T_FILE && type != T_DIR) ||
     fat32_name83(name, nlen, name83) < 0 ||
     !fn_has_free_slot()){
    reply_status(req->rcvid, -1);
    return;
  }

  uint clus = fat32_alloc_cluster();
  if(clus == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uchar attr = (type == T_DIR) ? FAT32_ATTR_DIR : FAT32_ATTR_ARCH;
  uint entry_off = 0;
  if(fat32_add_entry(dp->first_clus, name83, attr, clus, 0, &entry_off) < 0){
    fat32_free_chain(clus);
    reply_status(req->rcvid, -1);
    return;
  }

  if(type == T_DIR){
    uchar dot[11], dotdot[11];
    uint dot_off = 0;
    memset(dot, ' ', sizeof(dot));
    memset(dotdot, ' ', sizeof(dotdot));
    dot[0] = '.';
    dotdot[0] = '.';
    dotdot[1] = '.';
    uint dotdot_clus = (dp->first_clus == fat32fs.root_clus) ? 0 : dp->first_clus;
    if(fat32_add_entry(clus, dot, FAT32_ATTR_DIR, clus, 0, &dot_off) < 0 ||
       fat32_add_entry(clus, dotdot, FAT32_ATTR_DIR, dotdot_clus, 0, &dot_off) < 0){
      fat32_remove_entry(entry_off);
      fat32_free_chain(clus);
      reply_status(req->rcvid, -1);
      return;
    }
  }

  struct fat32_dirent de;
  memset(&de, 0, sizeof(de));
  memmove(de.name, name83, sizeof(name83));
  de.attr = attr;
  fat32_set_cluster(&de, clus);
  de.size = 0;

  struct fat32_node *fn = fn_get_entry(&de, entry_off, 1);
  if(fn == 0){
    fat32_remove_entry(entry_off);
    fat32_free_chain(clus);
    reply_status(req->rcvid, -1);
    return;
  }

  reply_node(req->rcvid, fn);
}

static void
handle_unlink(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *dp = fn_find_pinned((uint)req->data[0]);
  if(dp == 0 || dp->type != T_DIR){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[FS_MAXNAME + 1];
  uint nlen = 0;
  if(read_name_grant(req, name, &nlen) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  if((nlen == 1 && name[0] == '.') ||
     (nlen == 2 && name[0] == '.' && name[1] == '.')){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_entry_loc loc;
  if(fat32_locate_entry(dp, name, nlen, &loc) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *target = fn_get_entry(&loc.de, loc.entry_off, 0);
  if(target == 0 || target == dp){
    fn_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(target->type == T_DIR && !fat32_is_dir_empty(target)){
    fn_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  // Delete 8.3 entry before LFN slots so an interrupted unlink never leaves
  // an orphaned short-name alias visible on disk.
  if(fat32_remove_entry(loc.entry_off) < 0){
    fn_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }
  for(int i = 0; i < loc.lfn_cnt; i++)
    fat32_remove_entry(loc.lfn_offs[i]);

  target->dirent_off = 0;
  target->nlink = 0;
  target->unlinked = 1;

  if(target->vfs_refs == 0){
    fat32_free_chain(target->first_clus);
    fn_free_slot(target);
  }

  reply_status(req->rcvid, 0);
}

static int
fat32_readdir_to_grant(struct fat32_node *fn, uint64 rcvid, uint *off, uint n)
{
  struct dirent xde;
  struct fat32_dirent de;
  struct fat32_lfn lst;
  char name[DIRSIZ];
  char lname[DIRSIZ];
  uint tot = 0;

  if(n < sizeof(xde))
    return 0;

  uint cur = *off;
  if(cur % sizeof(de) != 0)
    return 0;

  memset(&lst, 0, sizeof(lst));
  while(tot + sizeof(xde) <= n){
    uint clus = fat32_cluster_at(fn, cur / fat32fs.cluster_size, 0);
    if(clus < 2)
      break;
    uint pos = cur % fat32fs.cluster_size;
    for(; pos < fat32fs.cluster_size && tot + sizeof(xde) <= n; pos += sizeof(de)){
      uint deoff = fat32_clus_offset(clus) + pos;
      if(fat32_read_entry(deoff, &de) < 0)
        return tot ? (int)tot : -1;
      if(de.name[0] == 0x00){
        *off = cur;
        return (int)tot;
      }
      cur += sizeof(de);
      if((de.attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN && de.name[0] != 0xe5){
        fat32_lfn_feed(&lst, &de, deoff);
        continue;
      }
      if(!fat32_is_valid_entry(&de)){
        fat32_lfn_reset(&lst);
        continue;
      }
      int llen = 0;
      int has_lfn = fat32_lfn_take(&lst, &de, lname, &llen, 0, 0);
      uint fclus = fat32_first_cluster(&de);
      memset(&xde, 0, sizeof(xde));
      xde.inum = (ushort)(fclus ? fclus : ((deoff >> 5) | 1U));
      if(xde.inum == 0)
        xde.inum = 1;
      if(has_lfn){
        memmove(xde.name, lname, fat32_min((uint)llen, DIRSIZ));
      } else {
        fat32_name_from83(&de, name);
        memmove(xde.name, name, fat32_min(strlen(name), DIRSIZ));
      }
      if(ipc_grant_write(rcvid, 0, tot, &xde, sizeof(xde)) != EIPC_OK)
        return tot ? (int)tot : -1;
      tot += sizeof(xde);
      *off = cur;
    }
  }
  if(tot == 0)
    *off = cur;
  return (int)tot;
}

static void
handle_read_common(const struct ipc_request_msg *req, int is_readdir)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *fn = fn_find_pinned((uint)req->data[0]);
  if(fn == 0 || (is_readdir && fn->type != T_DIR)){
    reply_status(req->rcvid, -1);
    return;
  }

  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(req->rcvid, -1);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];

  if(n > 0 && ((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < n)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  if(fn->type == T_DIR){
    uint cur = off;
    int r = fat32_readdir_to_grant(fn, req->rcvid, &cur, n);
    rep.status = r;
    rep.data[0] = (uint64)cur;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  if(off > fn->size || off + n < off){
    rep.status = 0;
    rep.data[0] = (uint64)off;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(off + n > fn->size)
    n = fn->size - off;

  uchar buf[BSIZE];
  uint tot = 0;
  while(tot < n){
    uint clus = fat32_cluster_at(fn, off / fat32fs.cluster_size, 0);
    uint m = fat32_min(n - tot, fat32fs.cluster_size - (off % fat32fs.cluster_size));
    m = fat32_min(m, BSIZE);
    if(clus == 0){
      memset(buf, 0, m);
    } else if(bcache_read_bytes(&bc,
                                fat32_clus_offset(clus) + (off % fat32fs.cluster_size),
                                buf, m) != (int)m){
      reply_status(req->rcvid, -1);
      return;
    }
    if(ipc_grant_write(req->rcvid, 0, tot, buf, m) != EIPC_OK){
      reply_status(req->rcvid, -1);
      return;
    }
    tot += m;
    off += m;
  }

  rep.status = (int)tot;
  rep.data[0] = (uint64)off;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_write(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *fn = fn_find_pinned((uint)req->data[0]);
  if(fn == 0 || fn->type != T_FILE){
    reply_status(req->rcvid, -1);
    return;
  }

  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(req->rcvid, -1);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];

  if(off > fn->size || off + n < off){
    reply_status(req->rcvid, -1);
    return;
  }
  if(n == 0){
    reply_status(req->rcvid, 0);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < n){
    reply_status(req->rcvid, -1);
    return;
  }

  uchar buf[BSIZE];
  uint tot = 0;
  int err = 0;

  while(tot < n){
    uint m = fat32_min(n - tot, fat32fs.cluster_size - (off % fat32fs.cluster_size));
    m = fat32_min(m, BSIZE);
    if(ipc_grant_read(req->rcvid, 0, buf, tot, m) != EIPC_OK){
      err = 1;
      break;
    }
    int full_clus = ((off % fat32fs.cluster_size) == 0 &&
                     m == fat32fs.cluster_size);
    if(fn->first_clus == 0){
      uint clus = fat32_alloc_cluster_opt((off == 0 && full_clus) ? 0 : 1);
      if(clus == 0)
        break;
      fn->first_clus = clus;
      fn->cache_clus_idx = 0;
      fn->cache_clus_no = clus;
    }
    uint clus = fat32_cluster_at_opt(fn, off / fat32fs.cluster_size, 1,
                                     full_clus ? 0 : 1);
    if(clus == 0)
      break;
    if(bcache_write_bytes(&bc,
                          fat32_clus_offset(clus) + (off % fat32fs.cluster_size),
                          buf, m) != (int)m){
      err = 1;
      break;
    }
    tot += m;
    off += m;
  }

  if(off > fn->size)
    fn->size = off;
  if(tot > 0 || !err){
    if(fat32_sync_node(fn) < 0){
      reply_status(req->rcvid, -1);
      return;
    }
  }
  if(err){
    reply_status(req->rcvid, -1);
    return;
  }
  reply_status(req->rcvid, (int)tot);
}

static void
handle_stat(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *fn = fn_find_pinned((uint)req->data[0]);
  if(fn == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)(ushort)fn->type;
  rep.data[1] = (uint64)(ushort)fn->nlink;
  rep.data[2] = (uint64)fn->size;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_trunc(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct fat32_node *fn = fn_find_pinned((uint)req->data[0]);
  if(fn == 0 || fn->type != T_FILE){
    reply_status(req->rcvid, -1);
    return;
  }

  if(fn->first_clus >= 2){
    fat32_free_after(fn->first_clus);
    fat32_zero_cluster(fn->first_clus);
  }
  fn->cache_clus_idx = 0;
  fn->cache_clus_no = 0;
  fn->size = 0;
  fat32_sync_node(fn);
  reply_status(req->rcvid, 0);
}

static void
handle_forget(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, 0);
    return;
  }

  uint inum = (uint)req->data[0];
  uint64 nlookup = req->data[1];
  struct fat32_node *fn = fn_find(inum);
  if(fn != 0 && nlookup > 0){
    if(nlookup >= fn->vfs_refs)
      fn->vfs_refs = 0;
    else
      fn->vfs_refs -= nlookup;

    if(fn->vfs_refs == 0){
      if(fn->nlink == 0)
        fat32_free_chain(fn->first_clus);
      fn_free_slot(fn);
    }
  }
  reply_status(req->rcvid, 0);
}

int
main(int argc, char *argv[])
{
  if(argc < 3)
    exit(1);

  recv_cap = atoi(argv[1]);
  blk_cap = atoi(argv[2]);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY)
      continue;
    if(req.rcvid == 0)
      continue;

    switch(req.tag){
    case FS_OP_PING:
      reply_status(req.rcvid, 0);
      break;
    case FS_OP_MOUNT:
      handle_mount(&req);
      break;
    case FS_OP_UNMOUNT:
      handle_unmount(&req);
      break;
    case FS_OP_LOOKUP:
      handle_lookup(&req);
      break;
    case FS_OP_CREATE:
      handle_create(&req);
      break;
    case FS_OP_MKNOD:
    case FS_OP_LINK:
      reply_status(req.rcvid, -1);
      break;
    case FS_OP_UNLINK:
      handle_unlink(&req);
      break;
    case FS_OP_READ:
      handle_read_common(&req, 0);
      break;
    case FS_OP_READDIR:
      handle_read_common(&req, 1);
      break;
    case FS_OP_WRITE:
      handle_write(&req);
      break;
    case FS_OP_STAT:
      handle_stat(&req);
      break;
    case FS_OP_TRUNC:
      handle_trunc(&req);
      break;
    case FS_OP_FORGET:
      handle_forget(&req);
      break;
    default:
      reply_status(req.rcvid, EIPC_INVAL);
      break;
    }
  }

  exit(0);
}

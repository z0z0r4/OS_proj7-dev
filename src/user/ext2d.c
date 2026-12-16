// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space ext2 filesystem daemon (ext2d).
//
// Architecture & invariants:
//   - Single-threaded IPC server implementing kernel/fs_abi.h (FS_OP_*).
//   - Owns its private statically-allocated LRU block cache (bcache.c).
//   - Talks strictly downward to virtio_diskd via blk_cap stamped with
//     BLK_VOL_EXT2 (hardware/partition-isolated from xv6fs and FAT32).
//   - Supports full mount/unmount lifecycle (invalidating bcache on unmount),
//     12 direct + single/double indirect blocks, sparse holes, 14-char prefix
//     alias lookup for long host-created filenames, and exact nlookup
//     reference counting (unlink-while-open).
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

#define EXT2_SUPER_OFFSET 1024U
#define EXT2_SUPER_MAGIC  0xEF53U
#define EXT2_ROOT_INO     2U
#define EXT2_N_BLOCKS     15
#define EXT2_NAME_MAX     255U

#define EXT2_S_IFMT       0xF000U
#define EXT2_S_IFREG      0x8000U
#define EXT2_S_IFDIR      0x4000U

#define EXT2_FT_REG_FILE  1U
#define EXT2_FT_DIR       2U

struct ext2_super {
  uint   s_inodes_count;
  uint   s_blocks_count;
  uint   s_r_blocks_count;
  uint   s_free_blocks_count;
  uint   s_free_inodes_count;
  uint   s_first_data_block;
  uint   s_log_block_size;
  int    s_log_frag_size;
  uint   s_blocks_per_group;
  uint   s_frags_per_group;
  uint   s_inodes_per_group;
  uint   s_mtime;
  uint   s_wtime;
  ushort s_mnt_count;
  ushort s_max_mnt_count;
  ushort s_magic;
  ushort s_state;
  ushort s_errors;
  ushort s_minor_rev_level;
  uint   s_lastcheck;
  uint   s_checkinterval;
  uint   s_creator_os;
  uint   s_rev_level;
  ushort s_def_resuid;
  ushort s_def_resgid;
  uint   s_first_ino;
  ushort s_inode_size;
  ushort s_block_group_nr;
} __attribute__((packed));

struct ext2_group_desc {
  uint   bg_block_bitmap;
  uint   bg_inode_bitmap;
  uint   bg_inode_table;
  ushort bg_free_blocks_count;
  ushort bg_free_inodes_count;
} __attribute__((packed));

struct ext2_dinode {
  ushort i_mode;
  ushort i_uid;
  uint   i_size;
  uint   i_atime;
  uint   i_ctime;
  uint   i_mtime;
  uint   i_dtime;
  ushort i_gid;
  ushort i_links_count;
  uint   i_blocks;
  uint   i_flags;
  uint   i_osd1;
  uint   i_block[EXT2_N_BLOCKS];
  uint   i_generation;
  uint   i_file_acl;
  uint   i_dir_acl;
  uint   i_faddr;
  uchar  i_osd2[12];
} __attribute__((packed));

struct ext2_dirent {
  uint   inode;
  ushort rec_len;
  uchar  name_len;
  uchar  file_type;
  char   name[EXT2_NAME_MAX];
} __attribute__((packed));

struct ext2_fs {
  int    used;
  uint   block_size;
  uint   inode_size;
  uint64 vol_blocks;
  struct ext2_super sb;
  struct ext2_group_desc gd;
};

struct ext2_inode {
  int    used;
  uint   inum;
  uint64 vfs_refs;
  short  type;
  ushort mode;
  short  nlink;
  uint   size;
  uint   nblocks;
  uint   addrs[NDIRECT + 2];
};

static int recv_cap = -1;
static int blk_cap = -1;
static uint64 client_badge;       // Capability badge of the VFS session owning this mount

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct ext2_fs ext2fs;
static struct ext2_inode itable[NINODE];

// ---- Small utilities ----

static uint
ext2_min(uint a, uint b)
{
  return (a < b) ? a : b;
}

static uint
ext2_align4(uint n)
{
  return (n + 3U) & ~3U;
}

static uint
ext2_block_offset(uint blockno)
{
  return blockno * ext2fs.block_size;
}

static int
ext2_test_bit(const uchar *buf, uint bit)
{
  return (buf[bit / 8] & (1U << (bit % 8))) != 0;
}

static void
ext2_set_bit(uchar *buf, uint bit)
{
  buf[bit / 8] |= (uchar)(1U << (bit % 8));
}

static void
ext2_clear_bit(uchar *buf, uint bit)
{
  buf[bit / 8] &= (uchar)~(1U << (bit % 8));
}

static short
ext2_mode_to_type(ushort mode)
{
  if((mode & EXT2_S_IFMT) == EXT2_S_IFDIR)
    return T_DIR;
  return T_FILE;
}

static int
ext2_supported_mode(ushort mode)
{
  mode &= EXT2_S_IFMT;
  return mode == EXT2_S_IFDIR || mode == EXT2_S_IFREG;
}

static ushort
ext2_type_to_mode(short type)
{
  if(type == T_DIR)
    return EXT2_S_IFDIR | 0755U;
  return EXT2_S_IFREG | 0644U;
}

static int
ext2_dirent_valid(const struct ext2_dirent *de, uint pos, uint block_size)
{
  if(de->rec_len < 8 || pos + de->rec_len > block_size)
    return 0;
  if(8U + (uint)de->name_len > de->rec_len)
    return 0;
  return 1;
}

// ---- IPC reply & grant helpers ----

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
reply_node(uint64 rcvid, const struct ext2_inode *ei)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)ei->inum;
  rep.data[1] = (uint64)(ushort)ei->type;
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

// ---- Inode cache management ----

static struct ext2_inode *
ei_find(uint inum)
{
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && itable[i].inum == inum)
      return &itable[i];
  }
  return 0;
}

static struct ext2_inode *
ei_find_pinned(uint inum)
{
  struct ext2_inode *ei = ei_find(inum);
  if(ei == 0 || ei->vfs_refs == 0)
    return 0;
  return ei;
}

static struct ext2_inode *
ei_alloc_slot(void)
{
  for(int i = 0; i < NINODE; i++){
    if(!itable[i].used){
      memset(&itable[i], 0, sizeof(itable[i]));
      itable[i].used = 1;
      return &itable[i];
    }
  }
  return 0;
}

static void
ei_free_slot(struct ext2_inode *ei)
{
  if(ei == 0)
    return;
  memset(ei, 0, sizeof(*ei));
}

static void
ei_release_temp(struct ext2_inode *ei)
{
  if(ei != 0 && ei->vfs_refs == 0)
    ei_free_slot(ei);
}

static int
ext2_read_dinode(uint inum, struct ext2_dinode *di)
{
  if(inum == 0 || inum > ext2fs.sb.s_inodes_count)
    return -1;
  uint index = inum - 1;
  uint off = ext2_block_offset(ext2fs.gd.bg_inode_table) + index * ext2fs.inode_size;
  return bcache_read_bytes(&bc, off, (uchar *)di, sizeof(*di)) ==
         (int)sizeof(*di) ? 0 : -1;
}

static int
ext2_write_dinode(uint inum, const struct ext2_dinode *di)
{
  if(inum == 0 || inum > ext2fs.sb.s_inodes_count)
    return -1;
  uint index = inum - 1;
  uint off = ext2_block_offset(ext2fs.gd.bg_inode_table) + index * ext2fs.inode_size;
  return bcache_write_bytes(&bc, off, (const uchar *)di, sizeof(*di)) ==
         (int)sizeof(*di) ? 0 : -1;
}

static struct ext2_inode *
ei_load(uint inum, int pin)
{
  struct ext2_inode *ei = ei_find(inum);
  if(ei != 0){
    if(pin)
      ei->vfs_refs++;
    return ei;
  }

  ei = ei_alloc_slot();
  if(ei == 0)
    return 0;

  struct ext2_dinode di;
  if(ext2_read_dinode(inum, &di) < 0 ||
     di.i_mode == 0 ||
     !ext2_supported_mode(di.i_mode) ||
     di.i_block[14] != 0){
    ei_free_slot(ei);
    return 0;
  }

  ei->inum = inum;
  ei->vfs_refs = pin ? 1 : 0;
  ei->type = ext2_mode_to_type(di.i_mode);
  ei->mode = di.i_mode;
  ei->nlink = (short)di.i_links_count;
  ei->size = di.i_size;
  ei->nblocks = di.i_blocks / (ext2fs.block_size / 512U);
  for(int i = 0; i < NDIRECT; i++)
    ei->addrs[i] = di.i_block[i];
  ei->addrs[NDIRECT] = di.i_block[12];
  ei->addrs[NDIRECT + 1] = di.i_block[13];
  return ei;
}

static int
ext2_sync_inode(const struct ext2_inode *ei)
{
  struct ext2_dinode di;
  if(ext2_read_dinode(ei->inum, &di) < 0)
    return -1;

  ushort perm = ei->mode & 0x0FFFU;
  if(perm == 0)
    perm = (ei->type == T_DIR) ? 0755U : 0644U;
  di.i_mode = ((ei->type == T_DIR) ? EXT2_S_IFDIR : EXT2_S_IFREG) | perm;
  di.i_size = ei->size;
  di.i_links_count = (ushort)ei->nlink;
  for(int i = 0; i < NDIRECT; i++)
    di.i_block[i] = ei->addrs[i];
  di.i_block[12] = ei->addrs[NDIRECT];
  di.i_block[13] = ei->addrs[NDIRECT + 1];
  di.i_blocks = ei->nblocks * (ext2fs.block_size / 512U);

  return ext2_write_dinode(ei->inum, &di);
}

// ---- Metadata & block allocators ----

static int
ext2_write_super(void)
{
  return bcache_write_bytes(&bc, EXT2_SUPER_OFFSET,
                            (const uchar *)&ext2fs.sb, sizeof(ext2fs.sb)) ==
         (int)sizeof(ext2fs.sb) ? 0 : -1;
}

static int
ext2_write_group(void)
{
  uint gd_block = ext2fs.sb.s_first_data_block + 1;
  return bcache_write_bytes(&bc, ext2_block_offset(gd_block),
                            (const uchar *)&ext2fs.gd, sizeof(ext2fs.gd)) ==
         (int)sizeof(ext2fs.gd) ? 0 : -1;
}

static uint
ext2_read_u32(uint bno, uint idx, int *ok)
{
  struct bbuf *bp = bcache_read(&bc, bno);
  if(bp == 0){
    if(ok)
      *ok = 0;
    return 0;
  }
  uint val = ((uint *)bp->data)[idx];
  bcache_relse(&bc, bp);
  if(ok)
    *ok = 1;
  return val;
}

static int
ext2_write_u32(uint bno, uint idx, uint val)
{
  struct bbuf *bp = bcache_read(&bc, bno);
  if(bp == 0)
    return -1;
  ((uint *)bp->data)[idx] = val;
  int rc = bcache_write(&bc, bp);
  bcache_relse(&bc, bp);
  return rc;
}

static uint
ext2_alloc_block(void)
{
  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_block_bitmap);
  if(bp == 0)
    return 0;

  uchar *bitmap = bp->data;
  uint start = ext2fs.sb.s_first_data_block;
  uint nblocks = ext2_min(ext2fs.sb.s_blocks_per_group,
                          ext2fs.sb.s_blocks_count - start);
  nblocks = ext2_min(nblocks, ext2fs.block_size * 8U);

  for(uint i = 0; i < nblocks; i++){
    if(!ext2_test_bit(bitmap, i)){
      ext2_set_bit(bitmap, i);
      uint blockno = start + i;
      int rc = bcache_write(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0)
        return 0;

      if(ext2fs.sb.s_free_blocks_count)
        ext2fs.sb.s_free_blocks_count--;
      if(ext2fs.gd.bg_free_blocks_count)
        ext2fs.gd.bg_free_blocks_count--;
      ext2_write_super();
      ext2_write_group();

      struct bbuf *dbp = bcache_get(&bc, blockno);
      if(dbp == 0)
        return 0;
      memset(dbp->data, 0, BSIZE);
      rc = bcache_write(&bc, dbp);
      bcache_relse(&bc, dbp);
      if(rc < 0)
        return 0;
      return blockno;
    }
  }

  bcache_relse(&bc, bp);
  return 0;
}

static void
ext2_free_block(uint blockno)
{
  if(blockno < ext2fs.sb.s_first_data_block ||
     blockno >= ext2fs.sb.s_blocks_count)
    return;
  uint bit = blockno - ext2fs.sb.s_first_data_block;
  if(bit >= ext2fs.block_size * 8U)
    return;

  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_block_bitmap);
  if(bp == 0)
    return;

  int freed = 0;
  if(ext2_test_bit(bp->data, bit)){
    ext2_clear_bit(bp->data, bit);
    if(bcache_write(&bc, bp) == 0)
      freed = 1;
  }
  bcache_relse(&bc, bp);

  if(freed){
    ext2fs.sb.s_free_blocks_count++;
    ext2fs.gd.bg_free_blocks_count++;
    ext2_write_super();
    ext2_write_group();
  }
}

static uint
ext2_alloc_inode(void)
{
  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_inode_bitmap);
  if(bp == 0)
    return 0;

  uint first = ext2fs.sb.s_first_ino;
  if(first == 0)
    first = 11;

  uint ninodes = ext2_min(ext2fs.sb.s_inodes_per_group, ext2fs.sb.s_inodes_count);
  ninodes = ext2_min(ninodes, ext2fs.block_size * 8U);

  for(uint i = first - 1; i < ninodes; i++){
    if(!ext2_test_bit(bp->data, i)){
      ext2_set_bit(bp->data, i);
      uint inum = i + 1;
      int rc = bcache_write(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0)
        return 0;

      if(ext2fs.sb.s_free_inodes_count)
        ext2fs.sb.s_free_inodes_count--;
      if(ext2fs.gd.bg_free_inodes_count)
        ext2fs.gd.bg_free_inodes_count--;
      ext2_write_super();
      ext2_write_group();
      return inum;
    }
  }

  bcache_relse(&bc, bp);
  return 0;
}

static void
ext2_free_inode(uint inum)
{
  if(inum == 0 || inum > ext2fs.sb.s_inodes_count)
    return;
  uint bit = inum - 1;
  if(bit >= ext2fs.block_size * 8U)
    return;

  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_inode_bitmap);
  if(bp == 0)
    return;

  int freed = 0;
  if(ext2_test_bit(bp->data, bit)){
    ext2_clear_bit(bp->data, bit);
    if(bcache_write(&bc, bp) == 0)
      freed = 1;
  }
  bcache_relse(&bc, bp);

  if(freed){
    ext2fs.sb.s_free_inodes_count++;
    ext2fs.gd.bg_free_inodes_count++;
    ext2_write_super();
    ext2_write_group();
  }

  struct ext2_dinode di;
  memset(&di, 0, sizeof(di));
  ext2_write_dinode(inum, &di);
}

// ---- Block mapping & truncation ----

static uint
ext2_bmap_double(struct ext2_inode *ei, uint bn, int alloc)
{
  uint nind = ext2fs.block_size / sizeof(uint);
  if(bn >= nind * nind)
    return 0;
  uint outer_idx = bn / nind;
  uint inner_idx = bn % nind;
  int new_outer = 0, new_inner = 0;

  if(ei->addrs[NDIRECT + 1] == 0){
    if(!alloc)
      return 0;
    ei->addrs[NDIRECT + 1] = ext2_alloc_block();
    if(ei->addrs[NDIRECT + 1] == 0)
      return 0;
    ei->nblocks++;
    new_outer = 1;
  }

  int ok = 0;
  uint inner = ext2_read_u32(ei->addrs[NDIRECT + 1], outer_idx, &ok);
  if(!ok)
    return 0;
  if(inner == 0){
    if(!alloc)
      return 0;
    inner = ext2_alloc_block();
    if(inner == 0){
      if(new_outer){
        ext2_free_block(ei->addrs[NDIRECT + 1]);
        ei->addrs[NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    if(ext2_write_u32(ei->addrs[NDIRECT + 1], outer_idx, inner) < 0){
      ext2_free_block(inner);
      if(new_outer){
        ext2_free_block(ei->addrs[NDIRECT + 1]);
        ei->addrs[NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
    new_inner = 1;
  }

  uint blockno = ext2_read_u32(inner, inner_idx, &ok);
  if(!ok)
    return 0;
  if(blockno == 0 && alloc){
    blockno = ext2_alloc_block();
    if(blockno == 0 || ext2_write_u32(inner, inner_idx, blockno) < 0){
      if(blockno != 0)
        ext2_free_block(blockno);
      if(new_inner){
        ext2_write_u32(ei->addrs[NDIRECT + 1], outer_idx, 0);
        ext2_free_block(inner);
        ei->nblocks--;
      }
      if(new_outer){
        ext2_free_block(ei->addrs[NDIRECT + 1]);
        ei->addrs[NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
  }
  return blockno;
}

static uint
ext2_bmap(struct ext2_inode *ei, uint bn, int alloc)
{
  if(bn < NDIRECT){
    if(ei->addrs[bn] == 0 && alloc){
      ei->addrs[bn] = ext2_alloc_block();
      if(ei->addrs[bn])
        ei->nblocks++;
    }
    return ei->addrs[bn];
  }

  bn -= NDIRECT;
  uint nind = ext2fs.block_size / sizeof(uint);
  if(bn >= nind)
    return ext2_bmap_double(ei, bn - nind, alloc);

  int new_ind = 0;
  if(ei->addrs[NDIRECT] == 0){
    if(!alloc)
      return 0;
    ei->addrs[NDIRECT] = ext2_alloc_block();
    if(ei->addrs[NDIRECT] == 0)
      return 0;
    ei->nblocks++;
    new_ind = 1;
  }

  int ok = 0;
  uint blockno = ext2_read_u32(ei->addrs[NDIRECT], bn, &ok);
  if(!ok)
    return 0;
  if(blockno == 0 && alloc){
    blockno = ext2_alloc_block();
    if(blockno == 0 || ext2_write_u32(ei->addrs[NDIRECT], bn, blockno) < 0){
      if(blockno != 0)
        ext2_free_block(blockno);
      if(new_ind){
        ext2_free_block(ei->addrs[NDIRECT]);
        ei->addrs[NDIRECT] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
  }
  return blockno;
}

static void
ext2_free_indirect(uint ind_bno)
{
  uint batch[32];
  uint nind = ext2fs.block_size / sizeof(uint);

  for(uint i = 0; i < nind; ){
    struct bbuf *bp = bcache_read(&bc, ind_bno);
    if(bp == 0)
      break;
    uint cnt = 0;
    while(i < nind && cnt < 32){
      uint b = ((uint *)bp->data)[i++];
      if(b)
        batch[cnt++] = b;
    }
    bcache_relse(&bc, bp);
    for(uint j = 0; j < cnt; j++)
      ext2_free_block(batch[j]);
  }
  ext2_free_block(ind_bno);
}

static void
ext2_free_double_indirect(uint outer_bno)
{
  uint batch[32];
  uint nind = ext2fs.block_size / sizeof(uint);

  for(uint i = 0; i < nind; ){
    struct bbuf *bp = bcache_read(&bc, outer_bno);
    if(bp == 0)
      break;
    uint cnt = 0;
    while(i < nind && cnt < 32){
      uint b = ((uint *)bp->data)[i++];
      if(b)
        batch[cnt++] = b;
    }
    bcache_relse(&bc, bp);
    for(uint j = 0; j < cnt; j++)
      ext2_free_indirect(batch[j]);
  }
  ext2_free_block(outer_bno);
}

static void
ext2_itrunc_blocks(struct ext2_inode *ei)
{
  for(int i = 0; i < NDIRECT; i++){
    if(ei->addrs[i]){
      ext2_free_block(ei->addrs[i]);
      ei->addrs[i] = 0;
    }
  }
  if(ei->addrs[NDIRECT]){
    ext2_free_indirect(ei->addrs[NDIRECT]);
    ei->addrs[NDIRECT] = 0;
  }
  if(ei->addrs[NDIRECT + 1]){
    ext2_free_double_indirect(ei->addrs[NDIRECT + 1]);
    ei->addrs[NDIRECT + 1] = 0;
  }
  ei->nblocks = 0;
  ei->size = 0;
  ext2_sync_inode(ei);
}

static void
ext2_reclaim_inode(struct ext2_inode *ei)
{
  ext2_itrunc_blocks(ei);
  ext2_free_inode(ei->inum);
}

// ---- Directory operations ----

static int
ext2_find_dirent(struct ext2_inode *dei, const char *name, uint qlen,
                 struct ext2_dirent *out, uint *entry_off)
{
  if(dei->type != T_DIR || qlen == 0)
    return -1;

  uchar buf[BSIZE];
  uint alias_off = 0;
  int has_alias = 0;

  for(uint off = 0; off < dei->size; off += ext2fs.block_size){
    uint bno = ext2_bmap(dei, off / ext2fs.block_size, 0);
    if(bno == 0)
      continue;
    if(bcache_read_bytes(&bc, ext2_block_offset(bno), buf, ext2fs.block_size) !=
       (int)ext2fs.block_size)
      return -1;

    for(uint pos = 0; pos < ext2fs.block_size; ){
      struct ext2_dirent *de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size))
        break;
      if(de->inode != 0){
        if((uint)de->name_len == qlen && memcmp(name, de->name, qlen) == 0){
          if(out){
            memset(out, 0, sizeof(*out));
            memmove(out, de, ext2_min(de->rec_len, sizeof(*out)));
          }
          if(entry_off)
            *entry_off = ext2_block_offset(bno) + pos;
          return 0;
        }
        if(!has_alias && de->name_len > DIRSIZ && qlen == DIRSIZ &&
           memcmp(name, de->name, DIRSIZ) == 0){
          has_alias = 1;
          alias_off = ext2_block_offset(bno) + pos;
          if(out){
            memset(out, 0, sizeof(*out));
            memmove(out, de, ext2_min(de->rec_len, sizeof(*out)));
          }
        }
      }
      pos += de->rec_len;
    }
  }

  if(has_alias){
    if(entry_off)
      *entry_off = alias_off;
    return 0;
  }
  return -1;
}

static int
ext2_remove_dirent(uint entry_off)
{
  struct ext2_dirent de;
  if(bcache_read_bytes(&bc, entry_off, (uchar *)&de, 8) != 8)
    return -1;
  de.inode = 0;
  return bcache_write_bytes(&bc, entry_off, (const uchar *)&de, 8) == 8 ? 0 : -1;
}

static int
ext2_is_dir_empty(struct ext2_inode *ei)
{
  uchar buf[BSIZE];
  for(uint off = 0; off < ei->size; off += ext2fs.block_size){
    uint bno = ext2_bmap(ei, off / ext2fs.block_size, 0);
    if(bno == 0)
      continue;
    if(bcache_read_bytes(&bc, ext2_block_offset(bno), buf, ext2fs.block_size) < 0)
      return 0;
    for(uint pos = 0; pos < ext2fs.block_size; ){
      struct ext2_dirent *de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size))
        break;
      if(de->inode != 0){
        int is_dot = (de->name_len == 1 && de->name[0] == '.');
        int is_dotdot = (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.');
        if(!is_dot && !is_dotdot)
          return 0;
      }
      pos += de->rec_len;
    }
  }
  return 1;
}

static int
ext2_dir_add(struct ext2_inode *dei, const char *name, uint namelen,
             uint inum, uchar file_type)
{
  if(namelen == 0 || namelen > EXT2_NAME_MAX)
    return -1;
  uint need = ext2_align4(8U + namelen);

  for(uint off = 0; off < dei->size; off += ext2fs.block_size){
    uint bno = ext2_bmap(dei, off / ext2fs.block_size, 0);
    if(bno == 0)
      continue;
    struct bbuf *bp = bcache_read(&bc, bno);
    if(bp == 0)
      return -1;

    int bad = 0;
    for(uint pos = 0; pos < ext2fs.block_size; ){
      struct ext2_dirent *de = (struct ext2_dirent *)(bp->data + pos);
      if(de->rec_len < 8 || pos + de->rec_len > ext2fs.block_size){
        bad = 1;
        break;
      }
      uint actual = ext2_align4(8U + de->name_len);
      if(actual > de->rec_len){
        bad = 1;
        break;
      }
      if(de->inode == 0 && de->rec_len >= need){
        de->inode = inum;
        de->name_len = (uchar)namelen;
        de->file_type = file_type;
        memmove(de->name, name, namelen);
        int rc = bcache_write(&bc, bp);
        bcache_relse(&bc, bp);
        return rc;
      }
      if(de->rec_len >= actual + need){
        struct ext2_dirent *newde = (struct ext2_dirent *)(bp->data + pos + actual);
        newde->inode = inum;
        newde->rec_len = (ushort)(de->rec_len - actual);
        newde->name_len = (uchar)namelen;
        newde->file_type = file_type;
        memmove(newde->name, name, namelen);
        de->rec_len = (ushort)actual;
        int rc = bcache_write(&bc, bp);
        bcache_relse(&bc, bp);
        return rc;
      }
      pos += de->rec_len;
    }
    bcache_relse(&bc, bp);
    if(bad)
      return -1;
  }

  uint bno = ext2_bmap(dei, dei->size / ext2fs.block_size, 1);
  if(bno == 0)
    return -1;
  struct bbuf *bp = bcache_get(&bc, bno);
  if(bp == 0)
    return -1;
  memset(bp->data, 0, BSIZE);
  struct ext2_dirent *de = (struct ext2_dirent *)bp->data;
  de->inode = inum;
  de->rec_len = (ushort)ext2fs.block_size;
  de->name_len = (uchar)namelen;
  de->file_type = file_type;
  memmove(de->name, name, namelen);
  int rc = bcache_write(&bc, bp);
  bcache_relse(&bc, bp);
  if(rc < 0)
    return -1;

  dei->size += ext2fs.block_size;
  return ext2_sync_inode(dei);
}

static int
ext2_init_dir(uint inum, uint parent, uint bno)
{
  struct bbuf *bp = bcache_get(&bc, bno);
  if(bp == 0)
    return -1;
  memset(bp->data, 0, BSIZE);

  uint dotlen = ext2_align4(8U + 1U);
  struct ext2_dirent *de = (struct ext2_dirent *)bp->data;
  de->inode = inum;
  de->rec_len = (ushort)dotlen;
  de->name_len = 1;
  de->file_type = EXT2_FT_DIR;
  de->name[0] = '.';

  de = (struct ext2_dirent *)(bp->data + dotlen);
  de->inode = parent;
  de->rec_len = (ushort)(ext2fs.block_size - dotlen);
  de->name_len = 2;
  de->file_type = EXT2_FT_DIR;
  de->name[0] = '.';
  de->name[1] = '.';

  int rc = bcache_write(&bc, bp);
  bcache_relse(&bc, bp);
  return rc;
}

// ---- Superblock & group validation ----

static int
ext2_validate_super(const struct ext2_super *sb, uint64 vol_blocks,
                    uint *block_size_out, uint *inode_size_out)
{
  if(sb->s_magic != EXT2_SUPER_MAGIC)
    return -1;
  if(sb->s_log_block_size > 2)
    return -1;
  uint block_size = 1024U << sb->s_log_block_size;
  if(block_size != BSIZE)
    return -1;
  if(sb->s_blocks_count <= sb->s_first_data_block ||
     (uint64)sb->s_blocks_count > vol_blocks)
    return -1;
  if(sb->s_blocks_per_group == 0 || sb->s_inodes_per_group == 0 ||
     sb->s_inodes_count == 0)
    return -1;
  if(sb->s_blocks_count - sb->s_first_data_block > sb->s_blocks_per_group ||
     sb->s_inodes_count > sb->s_inodes_per_group)
    return -1;
  if(sb->s_blocks_per_group > block_size * 8U ||
     sb->s_inodes_per_group > block_size * 8U)
    return -1;

  uint inode_size = sb->s_inode_size;
  if(inode_size == 0)
    inode_size = 128;
  if(inode_size < sizeof(struct ext2_dinode) || inode_size > block_size ||
     (inode_size & (inode_size - 1)) != 0)
    return -1;

  *block_size_out = block_size;
  *inode_size_out = inode_size;
  return 0;
}

static int
ext2_validate_group(const struct ext2_super *sb,
                    const struct ext2_group_desc *gd,
                    uint block_size, uint inode_size)
{
  if(gd->bg_block_bitmap < sb->s_first_data_block ||
     gd->bg_block_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_bitmap < sb->s_first_data_block ||
     gd->bg_inode_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_table < sb->s_first_data_block ||
     gd->bg_inode_table >= sb->s_blocks_count)
    return -1;

  uint64 itbl_bytes = (uint64)sb->s_inodes_count * inode_size;
  uint64 itbl_blocks = (itbl_bytes + block_size - 1) / block_size;
  if((uint64)gd->bg_inode_table + itbl_blocks > sb->s_blocks_count)
    return -1;
  return 0;
}

// ---- FS_OP_* RPC handlers ----

static int
active_session_ok(const struct ipc_request_msg *req)
{
  return ext2fs.used && req->badge != 0 && req->badge == client_badge;
}

static void
ext2_teardown_session(uint64 next_badge)
{
  if(ext2fs.used){
    for(int i = 0; i < NINODE; i++){
      if(itable[i].used && itable[i].nlink == 0)
        ext2_reclaim_inode(&itable[i]);
    }
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    memset(itable, 0, sizeof(itable));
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
  if(ext2fs.used){
    if(req->badge == client_badge){
      reply_status(req->rcvid, -1);
      return;
    }
    // Replacement vfsd session (strictly newer CAP_W badge minted by init):
    // reclaim any open-but-unlinked (nlink == 0) inodes pinned by the dead
    // VFS instance before resetting in-memory mount state.
    ext2_teardown_session(req->badge);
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
  memset(itable, 0, sizeof(itable));

  struct ext2_super sb;
  struct ext2_group_desc gd;
  uint block_size = 0, inode_size = 0;

  if(bcache_read_bytes(&bc, EXT2_SUPER_OFFSET, (uchar *)&sb, sizeof(sb)) !=
     (int)sizeof(sb)){
    reply_status(req->rcvid, -1);
    return;
  }
  if(ext2_validate_super(&sb, vol_blocks, &block_size, &inode_size) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uint gd_block = sb.s_first_data_block + 1;
  if(gd_block >= sb.s_blocks_count ||
     bcache_read_bytes(&bc, (uint64)gd_block * block_size, (uchar *)&gd, sizeof(gd)) !=
     (int)sizeof(gd) ||
     ext2_validate_group(&sb, &gd, block_size, inode_size) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  memset(&ext2fs, 0, sizeof(ext2fs));
  ext2fs.used = 1;
  ext2fs.block_size = block_size;
  ext2fs.inode_size = inode_size;
  ext2fs.vol_blocks = vol_blocks;
  ext2fs.sb = sb;
  ext2fs.gd = gd;

  struct ext2_inode *root = ei_load(EXT2_ROOT_INO, 1);
  if(root == 0 || root->type != T_DIR){
    if(root != 0)
      ei_free_slot(root);
    memset(&ext2fs, 0, sizeof(ext2fs));
    reply_status(req->rcvid, -1);
    return;
  }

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
    if(itable[i].used && itable[i].vfs_refs > 0){
      reply_status(req->rcvid, -1);
      return;
    }
  }
  ext2_teardown_session(client_badge);
  reply_status(req->rcvid, 0);
}

static void
handle_lookup(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *dp = ei_find_pinned((uint)req->data[0]);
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

  struct ext2_dirent de;
  if(ext2_find_dirent(dp, name, nlen, &de, 0) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *ei = ei_load(de.inode, 1);
  if(ei == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  reply_node(req->rcvid, ei);
}

static void
handle_create(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *dp = ei_find_pinned((uint)req->data[0]);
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

  struct ext2_dirent de;
  if(ext2_find_dirent(dp, name, nlen, &de, 0) == 0){
    struct ext2_inode *ex = ei_load(de.inode, 0);
    if(ex == 0){
      reply_status(req->rcvid, -1);
      return;
    }
    if(open_existing && type == T_FILE && ex->type == T_FILE){
      ex->vfs_refs++;
      reply_node(req->rcvid, ex);
      return;
    }
    ei_release_temp(ex);
    reply_status(req->rcvid, -1);
    return;
  }

  if(type != T_FILE && type != T_DIR){
    reply_status(req->rcvid, -1);
    return;
  }

  // Reserve in-memory tracking slot BEFORE mutating on-disk state.
  struct ext2_inode *ei = ei_alloc_slot();
  if(ei == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uint inum = ext2_alloc_inode();
  if(inum == 0){
    ei_free_slot(ei);
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_dinode di;
  memset(&di, 0, sizeof(di));
  di.i_mode = ext2_type_to_mode(type);
  di.i_links_count = (type == T_DIR) ? 2 : 1;

  uint bno = 0;
  if(type == T_DIR){
    bno = ext2_alloc_block();
    if(bno == 0 || ext2_init_dir(inum, dp->inum, bno) < 0){
      if(bno != 0)
        ext2_free_block(bno);
      ext2_free_inode(inum);
      ei_free_slot(ei);
      reply_status(req->rcvid, -1);
      return;
    }
    di.i_size = ext2fs.block_size;
    di.i_blocks = ext2fs.block_size / 512U;
    di.i_block[0] = bno;
  }

  if(ext2_write_dinode(inum, &di) < 0 ||
     ext2_dir_add(dp, name, nlen, inum,
                  (type == T_DIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE) < 0){
    if(type == T_DIR)
      ext2_free_block(bno);
    ext2_free_inode(inum);
    ei_free_slot(ei);
    reply_status(req->rcvid, -1);
    return;
  }

  if(type == T_DIR){
    dp->nlink++;
    if(ext2_sync_inode(dp) < 0){
      dp->nlink--;
      uint entry_off = 0;
      if(ext2_find_dirent(dp, name, nlen, 0, &entry_off) == 0)
        ext2_remove_dirent(entry_off);
      ext2_free_block(bno);
      ext2_free_inode(inum);
      ei_free_slot(ei);
      reply_status(req->rcvid, -1);
      return;
    }
  }

  ei->inum = inum;
  ei->vfs_refs = 1;
  ei->type = type;
  ei->mode = di.i_mode;
  ei->nlink = (short)di.i_links_count;
  ei->size = di.i_size;
  ei->nblocks = (type == T_DIR) ? 1 : 0;
  ei->addrs[0] = bno;

  reply_node(req->rcvid, ei);
}

static void
handle_unlink(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *dp = ei_find_pinned((uint)req->data[0]);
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

  struct ext2_dirent de;
  uint entry_off = 0;
  if(ext2_find_dirent(dp, name, nlen, &de, &entry_off) < 0 ||
     de.inode == dp->inum){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *target = ei_load(de.inode, 0);
  if(target == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(target->type == T_DIR && !ext2_is_dir_empty(target)){
    ei_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(ext2_remove_dirent(entry_off) < 0){
    ei_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(target->type == T_DIR){
    dp->nlink--;
    if(ext2_sync_inode(dp) < 0){
      dp->nlink++;
      ei_release_temp(target);
      reply_status(req->rcvid, -1);
      return;
    }
    target->nlink = 0;
  } else if(target->nlink > 0){
    target->nlink--;
  }

  if(ext2_sync_inode(target) < 0){
    ei_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(target->vfs_refs == 0){
    if(target->nlink == 0)
      ext2_reclaim_inode(target);
    ei_free_slot(target);
  }

  reply_status(req->rcvid, 0);
}

static void
handle_link(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *target = ei_find_pinned((uint)req->data[0]);
  struct ext2_inode *dp = ei_find_pinned((uint)req->data[1]);
  if(target == 0 || dp == 0 ||
     target->type != T_FILE || target->nlink < 1 ||
     dp->type != T_DIR || dp->nlink < 1){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[FS_MAXNAME + 1];
  uint nlen = 0;
  if(read_name_grant(req, name, &nlen) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  target->nlink++;
  if(ext2_sync_inode(target) < 0){
    target->nlink--;
    reply_status(req->rcvid, -1);
    return;
  }

  if(ext2_find_dirent(dp, name, nlen, 0, 0) == 0 ||
     ext2_dir_add(dp, name, nlen, target->inum, EXT2_FT_REG_FILE) < 0){
    target->nlink--;
    ext2_sync_inode(target);
    reply_status(req->rcvid, -1);
    return;
  }

  reply_status(req->rcvid, 0);
}

static int
ext2_readdir_to_grant(struct ext2_inode *ei, uint64 rcvid, uint *off, uint n)
{
  struct dirent xde;
  uchar buf[BSIZE];
  uint tot = 0;

  if(n < sizeof(xde))
    return 0;

  uint cur = *off;
  while(cur < ei->size && tot + sizeof(xde) <= n){
    uint blk = cur / ext2fs.block_size;
    uint pos = cur % ext2fs.block_size;
    uint bno = ext2_bmap(ei, blk, 0);
    if(bno == 0){
      cur = (blk + 1) * ext2fs.block_size;
      *off = cur;
      continue;
    }
    if(bcache_read_bytes(&bc, ext2_block_offset(bno), buf, ext2fs.block_size) < 0)
      return tot ? (int)tot : -1;

    while(pos < ext2fs.block_size && tot + sizeof(xde) <= n){
      struct ext2_dirent *de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size)){
        cur = (blk + 1) * ext2fs.block_size;
        *off = cur;
        break;
      }
      pos += de->rec_len;
      cur = blk * ext2fs.block_size + pos;
      if(de->inode == 0){
        *off = cur;
        continue;
      }
      memset(&xde, 0, sizeof(xde));
      xde.inum = (ushort)de->inode;
      if(xde.inum == 0)
        xde.inum = 1;
      memmove(xde.name, de->name, ext2_min(de->name_len, DIRSIZ));
      if(ipc_grant_write(rcvid, 0, tot, &xde, sizeof(xde)) != EIPC_OK)
        return tot ? (int)tot : -1;
      tot += sizeof(xde);
      *off = cur;
    }
  }
  return (int)tot;
}

static void
handle_read_common(const struct ipc_request_msg *req, int is_readdir)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *ei = ei_find_pinned((uint)req->data[0]);
  if(ei == 0 || (is_readdir && ei->type != T_DIR)){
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

  if(ei->type == T_DIR){
    uint cur = off;
    int r = ext2_readdir_to_grant(ei, req->rcvid, &cur, n);
    rep.status = r;
    rep.data[0] = (uint64)cur;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  if(off > ei->size || off + n < off){
    rep.status = 0;
    rep.data[0] = (uint64)off;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(off + n > ei->size)
    n = ei->size - off;

  uchar buf[BSIZE];
  uint tot = 0;
  while(tot < n){
    uint bno = ext2_bmap(ei, off / ext2fs.block_size, 0);
    uint m = ext2_min(n - tot, ext2fs.block_size - (off % ext2fs.block_size));
    if(bno == 0){
      memset(buf, 0, ext2fs.block_size);
    } else if(bcache_read_bytes(&bc, ext2_block_offset(bno),
                                buf, ext2fs.block_size) < 0){
      reply_status(req->rcvid, -1);
      return;
    }
    if(ipc_grant_write(req->rcvid, 0, tot, buf + (off % ext2fs.block_size), m) != EIPC_OK){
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

  struct ext2_inode *ei = ei_find_pinned((uint)req->data[0]);
  if(ei == 0 || ei->type != T_FILE){
    reply_status(req->rcvid, -1);
    return;
  }

  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(req->rcvid, -1);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];

  if(off > ei->size || off + n < off){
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
    uint m = ext2_min(n - tot, ext2fs.block_size - (off % ext2fs.block_size));
    if(ipc_grant_read(req->rcvid, 0, buf, tot, m) != EIPC_OK){
      err = 1;
      break;
    }
    uint bno = ext2_bmap(ei, off / ext2fs.block_size, 1);
    if(bno == 0)
      break;
    struct bbuf *bp = (off % ext2fs.block_size == 0 && m == ext2fs.block_size)
                      ? bcache_get(&bc, bno)
                      : bcache_read(&bc, bno);
    if(bp == 0)
      break;
    memmove(bp->data + (off % ext2fs.block_size), buf, m);
    int wrc = bcache_write(&bc, bp);
    bcache_relse(&bc, bp);
    if(wrc < 0){
      err = 1;
      break;
    }
    tot += m;
    off += m;
  }

  if(off > ei->size)
    ei->size = off;
  if(tot > 0 || !err){
    if(ext2_sync_inode(ei) < 0){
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

  struct ext2_inode *ei = ei_find_pinned((uint)req->data[0]);
  if(ei == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)(ushort)ei->type;
  rep.data[1] = (uint64)(ushort)ei->nlink;
  rep.data[2] = (uint64)ei->size;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_trunc(const struct ipc_request_msg *req)
{
  if(!active_session_ok(req)){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ext2_inode *ei = ei_find_pinned((uint)req->data[0]);
  if(ei == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  ext2_itrunc_blocks(ei);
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
  struct ext2_inode *ei = ei_find(inum);
  if(ei != 0 && nlookup > 0){
    if(nlookup >= ei->vfs_refs)
      ei->vfs_refs = 0;
    else
      ei->vfs_refs -= nlookup;

    if(ei->vfs_refs == 0){
      if(ei->nlink == 0)
        ext2_reclaim_inode(ei);
      ei_free_slot(ei);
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
      reply_status(req.rcvid, -1);
      break;
    case FS_OP_UNLINK:
      handle_unlink(&req);
      break;
    case FS_OP_LINK:
      handle_link(&req);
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

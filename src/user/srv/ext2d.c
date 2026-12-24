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
//     12 direct + single/double indirect blocks, sparse holes, full 255-byte
//     filenames via backend-neutral struct fs_dirent, and exact nlookup
//     reference counting (unlink-while-open).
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

#define EXT2_SUPER_OFFSET 1024U
#define EXT2_SUPER_MAGIC  0xEF53U
#define EXT2_ROOT_INO     2U
#define EXT2_NDIRECT      12
#define EXT2_N_BLOCKS     15
#define EXT2_NAME_MAX     255U
#define EXT2_LINK_MAX     32000

#define EXT2_S_IFMT       0xF000U
#define EXT2_S_IFREG      0x8000U
#define EXT2_S_IFDIR      0x4000U

#define EXT2_FT_REG_FILE  1U
#define EXT2_FT_DIR       2U

#define EXT2_VALID_FS     0x0001U
#define EXT2_ERROR_FS     0x0002U
#define EXT2_FSCK_MAX_BITS (BLK_BSIZE * 8U)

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
  ushort bg_used_dirs_count;
  ushort bg_pad;
  uchar  bg_reserved[12];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_group_desc) == 32,
               "ext2_group_desc must be 32 bytes");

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
  int    faulted;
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
  uint   addrs[EXT2_NDIRECT + 2];
};

static int blk_cap = -1;

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct ext2_fs ext2fs;
static struct ext2_inode itable[NINODE];
static struct fs_server fs_srv;
static uchar readdir_batch[BLK_BSIZE];
static const uchar zero_block[BLK_BSIZE];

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
  if(de->rec_len < 8 || (de->rec_len & 3U) != 0 ||
     pos + de->rec_len > block_size)
    return 0;
  if(8U + (uint)de->name_len > de->rec_len)
    return 0;
  return 1;
}

// ---- Node marshaling helper ----

static void
ext2_fill_node(const struct ext2_inode *ei, struct fs_node_info *out)
{
  out->inum = ei->inum;
  out->type = ei->type;
  out->major = 0;
  out->minor = 0;
}

// ---- Inode cache management ----

static struct ext2_inode *
ei_find(uint64 inum)
{
  if(inum == 0 || inum > 0xffffffffULL)
    return 0;
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && (uint64)itable[i].inum == inum)
      return &itable[i];
  }
  return 0;
}

static struct ext2_inode *
ei_find_pinned(uint64 inum)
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
ext2_write_super(void)
{
  return bcache_write_bytes_dirty(&bc, EXT2_SUPER_OFFSET,
                                  (const uchar *)&ext2fs.sb, sizeof(ext2fs.sb)) ==
         (int)sizeof(ext2fs.sb) ? 0 : -1;
}

static int
ext2_write_group(void)
{
  uint gd_block = ext2fs.sb.s_first_data_block + 1;
  return bcache_write_bytes_dirty(&bc, ext2_block_offset(gd_block),
                                  (const uchar *)&ext2fs.gd, sizeof(ext2fs.gd)) ==
         (int)sizeof(ext2fs.gd) ? 0 : -1;
}

static void
ext2_fail_metadata_io(void)
{
  if(ext2fs.faulted)
    return;
  ext2fs.faulted = 1;
  if(ext2fs.used){
    ext2fs.sb.s_state = EXT2_ERROR_FS;
    (void)ext2_write_super();
  }
}

static int
ext2_commit_flush(void)
{
  if(bcache_flush(&bc) < 0){
    ext2_fail_metadata_io();
    return -1;
  }
  return 0;
}

static int
ext2_write_dinode(uint inum, const struct ext2_dinode *di)
{
  if(inum == 0 || inum > ext2fs.sb.s_inodes_count)
    return -1;
  uint index = inum - 1;
  uint off = ext2_block_offset(ext2fs.gd.bg_inode_table) + index * ext2fs.inode_size;
  return bcache_write_bytes_dirty(&bc, off, (const uchar *)di, sizeof(*di)) ==
         (int)sizeof(*di) ? 0 : -1;
}

static int
ei_load(uint inum, int pin, struct ext2_inode **out)
{
  struct ext2_inode *ei = ei_find(inum);
  if(ei != 0){
    if(pin)
      ei->vfs_refs++;
    *out = ei;
    return FS_OK;
  }

  ei = ei_alloc_slot();
  if(ei == 0)
    return FS_ERR_NOMEM;

  struct ext2_dinode di;
  if(ext2_read_dinode(inum, &di) < 0 ||
     di.i_mode == 0 ||
     !ext2_supported_mode(di.i_mode) ||
     di.i_block[14] != 0){
    ei_free_slot(ei);
    return FS_ERR_IO;
  }

  ei->inum = inum;
  ei->vfs_refs = pin ? 1 : 0;
  ei->type = ext2_mode_to_type(di.i_mode);
  ei->mode = di.i_mode;
  ei->nlink = (short)di.i_links_count;
  ei->size = di.i_size;
  ei->nblocks = di.i_blocks / (ext2fs.block_size / 512U);
  for(int i = 0; i < EXT2_NDIRECT; i++)
    ei->addrs[i] = di.i_block[i];
  ei->addrs[EXT2_NDIRECT] = di.i_block[12];
  ei->addrs[EXT2_NDIRECT + 1] = di.i_block[13];
  *out = ei;
  return FS_OK;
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
  for(int i = 0; i < EXT2_NDIRECT; i++)
    di.i_block[i] = ei->addrs[i];
  di.i_block[12] = ei->addrs[EXT2_NDIRECT];
  di.i_block[13] = ei->addrs[EXT2_NDIRECT + 1];
  di.i_blocks = ei->nblocks * (ext2fs.block_size / 512U);

  return ext2_write_dinode(ei->inum, &di);
}

// ---- Metadata & block allocators ----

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
  int rc = bcache_mark_dirty(&bc, bp);
  bcache_relse(&bc, bp);
  return rc;
}

static int
ext2_alloc_block_opt(int zero_data, uint *bno_out)
{
  *bno_out = 0;
  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_block_bitmap);
  if(bp == 0)
    return FS_ERR_IO;

  uchar *bitmap = bp->data;
  uint start = ext2fs.sb.s_first_data_block;
  uint nblocks = ext2_min(ext2fs.sb.s_blocks_per_group,
                          ext2fs.sb.s_blocks_count - start);
  nblocks = ext2_min(nblocks, ext2fs.block_size * 8U);

  for(uint i = 0; i < nblocks; i++){
    if(!ext2_test_bit(bitmap, i)){
      ext2_set_bit(bitmap, i);
      uint blockno = start + i;
      int rc = bcache_mark_dirty(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0)
        return FS_ERR_IO;

      if(ext2fs.sb.s_free_blocks_count)
        ext2fs.sb.s_free_blocks_count--;
      if(ext2fs.gd.bg_free_blocks_count)
        ext2fs.gd.bg_free_blocks_count--;
      if(ext2_write_super() < 0 || ext2_write_group() < 0){
        ext2_fail_metadata_io();
        return FS_ERR_IO;
      }

      if(zero_data){
        struct bbuf *dbp = bcache_get(&bc, blockno);
        if(dbp == 0){
          ext2_fail_metadata_io();
          return FS_ERR_IO;
        }
        memset(dbp->data, 0, BLK_BSIZE);
        rc = bcache_mark_dirty(&bc, dbp);
        bcache_relse(&bc, dbp);
        if(rc < 0){
          ext2_fail_metadata_io();
          return FS_ERR_IO;
        }
      }
      *bno_out = blockno;
      return FS_OK;
    }
  }

  bcache_relse(&bc, bp);
  return FS_ERR_NOSPC;
}

static int
ext2_alloc_block(uint *bno_out)
{
  return ext2_alloc_block_opt(1, bno_out);
}

static int
ext2_free_block(uint blockno)
{
  if(blockno < ext2fs.sb.s_first_data_block ||
     blockno >= ext2fs.sb.s_blocks_count)
    return 0;
  uint bit = blockno - ext2fs.sb.s_first_data_block;
  if(bit >= ext2fs.block_size * 8U)
    return 0;

  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_block_bitmap);
  if(bp == 0)
    return -1;

  int freed = 0;
  if(ext2_test_bit(bp->data, bit)){
    ext2_clear_bit(bp->data, bit);
    if(bcache_mark_dirty(&bc, bp) < 0){
      bcache_relse(&bc, bp);
      return -1;
    }
    freed = 1;
  }
  bcache_relse(&bc, bp);

  if(freed){
    ext2fs.sb.s_free_blocks_count++;
    ext2fs.gd.bg_free_blocks_count++;
    if(ext2_write_super() < 0 || ext2_write_group() < 0){
      ext2_fail_metadata_io();
      return -1;
    }
  }
  return 0;
}

static int
ext2_alloc_inode(uint *inum_out)
{
  *inum_out = 0;
  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_inode_bitmap);
  if(bp == 0)
    return FS_ERR_IO;

  uint first = ext2fs.sb.s_first_ino;
  if(first == 0)
    first = 11;

  uint ninodes = ext2_min(ext2fs.sb.s_inodes_per_group, ext2fs.sb.s_inodes_count);
  ninodes = ext2_min(ninodes, ext2fs.block_size * 8U);

  for(uint i = first - 1; i < ninodes; i++){
    if(!ext2_test_bit(bp->data, i)){
      ext2_set_bit(bp->data, i);
      uint inum = i + 1;
      int rc = bcache_mark_dirty(&bc, bp);
      bcache_relse(&bc, bp);
      if(rc < 0)
        return FS_ERR_IO;

      if(ext2fs.sb.s_free_inodes_count)
        ext2fs.sb.s_free_inodes_count--;
      if(ext2fs.gd.bg_free_inodes_count)
        ext2fs.gd.bg_free_inodes_count--;
      if(ext2_write_super() < 0 || ext2_write_group() < 0){
        ext2_fail_metadata_io();
        return FS_ERR_IO;
      }
      *inum_out = inum;
      return FS_OK;
    }
  }

  bcache_relse(&bc, bp);
  return FS_ERR_NOSPC;
}

static int
ext2_free_inode(uint inum)
{
  if(inum == 0 || inum > ext2fs.sb.s_inodes_count)
    return 0;
  uint bit = inum - 1;
  if(bit >= ext2fs.block_size * 8U)
    return 0;

  struct bbuf *bp = bcache_read(&bc, ext2fs.gd.bg_inode_bitmap);
  if(bp == 0)
    return -1;

  int freed = 0;
  if(ext2_test_bit(bp->data, bit)){
    ext2_clear_bit(bp->data, bit);
    if(bcache_mark_dirty(&bc, bp) < 0){
      bcache_relse(&bc, bp);
      return -1;
    }
    freed = 1;
  }
  bcache_relse(&bc, bp);

  int rc = 0;
  if(freed){
    ext2fs.sb.s_free_inodes_count++;
    ext2fs.gd.bg_free_inodes_count++;
    if(ext2_write_super() < 0 || ext2_write_group() < 0){
      ext2_fail_metadata_io();
      rc = -1;
    }
  }

  struct ext2_dinode di;
  memset(&di, 0, sizeof(di));
  if(ext2_write_dinode(inum, &di) < 0){
    ext2_fail_metadata_io();
    rc = -1;
  }
  return rc;
}

// ---- Block mapping & truncation ----

static int
ext2_bmap_double(struct ext2_inode *ei, uint bn, int alloc, int zero_data,
                 uint *bno_out)
{
  *bno_out = 0;
  uint nind = ext2fs.block_size / sizeof(uint);
  if(bn >= nind * nind)
    return alloc ? FS_ERR_NOSPC : FS_OK;
  uint outer_idx = bn / nind;
  uint inner_idx = bn % nind;
  int new_outer = 0, new_inner = 0;

  if(ei->addrs[EXT2_NDIRECT + 1] == 0){
    if(!alloc)
      return FS_OK;
    uint outer_bno = 0;
    int arc = ext2_alloc_block(&outer_bno);
    if(arc != FS_OK)
      return arc;
    ei->addrs[EXT2_NDIRECT + 1] = outer_bno;
    ei->nblocks++;
    new_outer = 1;
  }

  int ok = 0;
  uint inner = ext2_read_u32(ei->addrs[EXT2_NDIRECT + 1], outer_idx, &ok);
  if(!ok){
    if(new_outer){
      if(ext2_free_block(ei->addrs[EXT2_NDIRECT + 1]) < 0)
        ext2_fail_metadata_io();
      ei->addrs[EXT2_NDIRECT + 1] = 0;
      ei->nblocks--;
    }
    return FS_ERR_IO;
  }
  if(inner == 0){
    if(!alloc)
      return FS_OK;
    int arc = ext2_alloc_block(&inner);
    if(arc != FS_OK ||
       ext2_write_u32(ei->addrs[EXT2_NDIRECT + 1], outer_idx, inner) < 0){
      if(arc == FS_OK){
        if(ext2_free_block(inner) < 0)
          ext2_fail_metadata_io();
        arc = FS_ERR_IO;
      }
      if(new_outer){
        if(ext2_free_block(ei->addrs[EXT2_NDIRECT + 1]) < 0)
          ext2_fail_metadata_io();
        ei->addrs[EXT2_NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return arc;
    }
    ei->nblocks++;
    new_inner = 1;
  }

  uint blockno = ext2_read_u32(inner, inner_idx, &ok);
  if(!ok){
    if(new_inner){
      if(ext2_write_u32(ei->addrs[EXT2_NDIRECT + 1], outer_idx, 0) < 0)
        ext2_fail_metadata_io();
      if(ext2_free_block(inner) < 0)
        ext2_fail_metadata_io();
      ei->nblocks--;
    }
    if(new_outer){
      if(ext2_free_block(ei->addrs[EXT2_NDIRECT + 1]) < 0)
        ext2_fail_metadata_io();
      ei->addrs[EXT2_NDIRECT + 1] = 0;
      ei->nblocks--;
    }
    return FS_ERR_IO;
  }
  if(blockno == 0 && alloc){
    int arc = ext2_alloc_block_opt(zero_data, &blockno);
    if(arc != FS_OK || ext2_write_u32(inner, inner_idx, blockno) < 0){
      if(arc == FS_OK){
        if(ext2_free_block(blockno) < 0)
          ext2_fail_metadata_io();
        arc = FS_ERR_IO;
      }
      if(new_inner){
        if(ext2_write_u32(ei->addrs[EXT2_NDIRECT + 1], outer_idx, 0) < 0)
          ext2_fail_metadata_io();
        if(ext2_free_block(inner) < 0)
          ext2_fail_metadata_io();
        ei->nblocks--;
      }
      if(new_outer){
        if(ext2_free_block(ei->addrs[EXT2_NDIRECT + 1]) < 0)
          ext2_fail_metadata_io();
        ei->addrs[EXT2_NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return arc;
    }
    ei->nblocks++;
  }
  *bno_out = blockno;
  return FS_OK;
}

static int
ext2_bmap_opt(struct ext2_inode *ei, uint bn, int alloc, int zero_data,
              uint *bno_out)
{
  *bno_out = 0;
  if(bn < EXT2_NDIRECT){
    if(ei->addrs[bn] == 0 && alloc){
      uint blockno = 0;
      int arc = ext2_alloc_block_opt(zero_data, &blockno);
      if(arc != FS_OK)
        return arc;
      ei->addrs[bn] = blockno;
      ei->nblocks++;
    }
    *bno_out = ei->addrs[bn];
    return FS_OK;
  }

  bn -= EXT2_NDIRECT;
  uint nind = ext2fs.block_size / sizeof(uint);
  if(bn >= nind)
    return ext2_bmap_double(ei, bn - nind, alloc, zero_data, bno_out);

  int new_ind = 0;
  if(ei->addrs[EXT2_NDIRECT] == 0){
    if(!alloc)
      return FS_OK;
    uint ind_bno = 0;
    int arc = ext2_alloc_block(&ind_bno);
    if(arc != FS_OK)
      return arc;
    ei->addrs[EXT2_NDIRECT] = ind_bno;
    ei->nblocks++;
    new_ind = 1;
  }

  int ok = 0;
  uint blockno = ext2_read_u32(ei->addrs[EXT2_NDIRECT], bn, &ok);
  if(!ok){
    if(new_ind){
      if(ext2_free_block(ei->addrs[EXT2_NDIRECT]) < 0)
        ext2_fail_metadata_io();
      ei->addrs[EXT2_NDIRECT] = 0;
      ei->nblocks--;
    }
    return FS_ERR_IO;
  }
  if(blockno == 0 && alloc){
    int arc = ext2_alloc_block_opt(zero_data, &blockno);
    if(arc != FS_OK || ext2_write_u32(ei->addrs[EXT2_NDIRECT], bn, blockno) < 0){
      if(arc == FS_OK){
        if(ext2_free_block(blockno) < 0)
          ext2_fail_metadata_io();
        arc = FS_ERR_IO;
      }
      if(new_ind){
        if(ext2_free_block(ei->addrs[EXT2_NDIRECT]) < 0)
          ext2_fail_metadata_io();
        ei->addrs[EXT2_NDIRECT] = 0;
        ei->nblocks--;
      }
      return arc;
    }
    ei->nblocks++;
  }
  *bno_out = blockno;
  return FS_OK;
}

static int
ext2_bmap(struct ext2_inode *ei, uint bn, int alloc, uint *bno_out)
{
  return ext2_bmap_opt(ei, bn, alloc, 1, bno_out);
}

static int
ext2_read_u32_try(uint bno, uint idx, uint *val_out)
{
  int st = 0;
  struct bbuf *bp = bcache_try_read(&bc, bno, &st);
  if(bp == 0)
    return (st > 0) ? FS_ERR_AGAIN : FS_ERR_IO;
  *val_out = ((uint *)bp->data)[idx];
  bcache_relse(&bc, bp);
  return FS_OK;
}

static int
ext2_bmap_try(struct ext2_inode *ei, uint bn, uint *bno_out)
{
  *bno_out = 0;
  if(bn < EXT2_NDIRECT){
    *bno_out = ei->addrs[bn];
    return FS_OK;
  }

  bn -= EXT2_NDIRECT;
  uint nind = ext2fs.block_size / sizeof(uint);
  if(bn < nind){
    if(ei->addrs[EXT2_NDIRECT] == 0)
      return FS_OK;
    return ext2_read_u32_try(ei->addrs[EXT2_NDIRECT], bn, bno_out);
  }

  bn -= nind;
  uint outer_idx = bn / nind;
  uint inner_idx = bn % nind;
  if(outer_idx >= nind)
    return FS_OK;
  if(ei->addrs[EXT2_NDIRECT + 1] == 0)
    return FS_OK;
  uint inner = 0;
  int rc = ext2_read_u32_try(ei->addrs[EXT2_NDIRECT + 1], outer_idx, &inner);
  if(rc != FS_OK || inner == 0)
    return rc;
  return ext2_read_u32_try(inner, inner_idx, bno_out);
}

static int
ext2_free_indirect(uint ind_bno)
{
  uint nind = ext2fs.block_size / sizeof(uint);
  struct bbuf *bp = bcache_read(&bc, ind_bno);
  if(bp == 0)
    return -1;

  int rc = 0;
  uint *addrs = (uint *)bp->data;
  for(uint i = 0; i < nind; i++){
    if(addrs[i] != 0 && ext2_free_block(addrs[i]) < 0)
      rc = -1;
  }
  bcache_relse(&bc, bp);
  if(ext2_free_block(ind_bno) < 0)
    rc = -1;
  return rc;
}

static int
ext2_free_double_indirect(uint outer_bno)
{
  uint nind = ext2fs.block_size / sizeof(uint);
  struct bbuf *bp = bcache_read(&bc, outer_bno);
  if(bp == 0)
    return -1;

  int rc = 0;
  uint *addrs = (uint *)bp->data;
  for(uint i = 0; i < nind; i++){
    if(addrs[i] != 0 && ext2_free_indirect(addrs[i]) < 0)
      rc = -1;
  }
  bcache_relse(&bc, bp);
  if(ext2_free_block(outer_bno) < 0)
    rc = -1;
  return rc;
}

static int
ext2_itrunc_blocks(struct ext2_inode *ei)
{
  int rc = 0;
  for(int i = 0; i < EXT2_NDIRECT; i++){
    if(ei->addrs[i]){
      if(ext2_free_block(ei->addrs[i]) < 0){
        rc = -1;
      } else {
        ei->addrs[i] = 0;
        if(ei->nblocks > 0)
          ei->nblocks--;
      }
    }
  }
  if(ei->addrs[EXT2_NDIRECT]){
    if(ext2_free_indirect(ei->addrs[EXT2_NDIRECT]) < 0)
      rc = -1;
    else
      ei->addrs[EXT2_NDIRECT] = 0;
  }
  if(ei->addrs[EXT2_NDIRECT + 1]){
    if(ext2_free_double_indirect(ei->addrs[EXT2_NDIRECT + 1]) < 0)
      rc = -1;
    else
      ei->addrs[EXT2_NDIRECT + 1] = 0;
  }
  if(rc < 0){
    ext2_fail_metadata_io();
    return -1;
  }
  uint old_nblocks = ei->nblocks;
  uint old_size = ei->size;
  ei->nblocks = 0;
  ei->size = 0;
  if(ext2_sync_inode(ei) < 0){
    ei->nblocks = old_nblocks;
    ei->size = old_size;
    ext2_fail_metadata_io();
    return -1;
  }
  return 0;
}

static void
ext2_reclaim_inode(struct ext2_inode *ei)
{
  if(ei->type == T_DIR && ext2fs.gd.bg_used_dirs_count > 0){
    ext2fs.gd.bg_used_dirs_count--;
    if(ext2_write_group() < 0)
      ext2_fail_metadata_io();
  }
  ext2_itrunc_blocks(ei);
  if(ext2_free_inode(ei->inum) < 0)
    ext2_fail_metadata_io();
}

// ---- Directory operations ----

static uint64
ext2_max_file_blocks(uint block_size)
{
  uint64 nind = block_size / 4U;
  return (uint64)EXT2_NDIRECT + nind + nind * nind;
}

static uint
ext2_dir_nblks(uint size)
{
  uint64 max_blks = ext2_max_file_blocks(ext2fs.block_size);
  uint64 nblks = ((uint64)size + ext2fs.block_size - 1ULL) / ext2fs.block_size;
  return (nblks > max_blks) ? (uint)max_blks : (uint)nblks;
}

static int
ext2_find_dirent(struct ext2_inode *dei, const char *name, uint qlen,
                 struct ext2_dirent *out, uint *entry_off)
{
  if(dei->type != T_DIR || qlen == 0)
    return FS_ERR_INVAL;

  uint nblks = ext2_dir_nblks(dei->size);
  for(uint blk = 0; blk < nblks; blk++){
    uint bno = 0;
    int brc = ext2_bmap(dei, blk, 0, &bno);
    if(brc != FS_OK)
      return brc;
    if(bno == 0)
      continue;
    struct bbuf *bp = bcache_read(&bc, bno);
    if(bp == 0)
      return FS_ERR_IO;

    for(uint pos = 0; pos < ext2fs.block_size; ){
      struct ext2_dirent *de = (struct ext2_dirent *)(bp->data + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size)){
        bcache_relse(&bc, bp);
        return FS_ERR_IO;
      }
      if(de->inode != 0 &&
         (uint)de->name_len == qlen && memcmp(name, de->name, qlen) == 0){
        if(out){
          memset(out, 0, sizeof(*out));
          memmove(out, de, ext2_min(de->rec_len, sizeof(*out)));
        }
        if(entry_off)
          *entry_off = ext2_block_offset(bno) + pos;
        bcache_relse(&bc, bp);
        return FS_OK;
      }
      pos += de->rec_len;
    }
    bcache_relse(&bc, bp);
  }

  return FS_ERR_NOENT;
}

static int
ext2_remove_dirent(uint entry_off)
{
  uint bno = entry_off / ext2fs.block_size;
  uint target_pos = entry_off % ext2fs.block_size;
  struct bbuf *bp = bcache_read(&bc, bno);
  if(bp == 0)
    return -1;

  struct ext2_dirent *prev = 0;
  for(uint pos = 0; pos < ext2fs.block_size; ){
    struct ext2_dirent *de = (struct ext2_dirent *)(bp->data + pos);
    if(de->rec_len < 8 || pos + de->rec_len > ext2fs.block_size)
      break;
    if(pos == target_pos){
      de->inode = 0;
      uint next_pos = pos + de->rec_len;
      if(next_pos < ext2fs.block_size){
        struct ext2_dirent *nxt = (struct ext2_dirent *)(bp->data + next_pos);
        if(nxt->rec_len >= 8 && next_pos + nxt->rec_len <= ext2fs.block_size &&
           nxt->inode == 0)
          de->rec_len = (ushort)(de->rec_len + nxt->rec_len);
      }
      if(prev != 0)
        prev->rec_len = (ushort)(prev->rec_len + de->rec_len);
      int rc = bcache_mark_dirty(&bc, bp);
      bcache_relse(&bc, bp);
      return rc;
    }
    prev = de;
    pos += de->rec_len;
  }

  bcache_relse(&bc, bp);
  return -1;
}

static int
ext2_check_dir_empty(struct ext2_inode *ei)
{
  uint nblks = ext2_dir_nblks(ei->size);
  for(uint blk = 0; blk < nblks; blk++){
    uint bno = 0;
    int brc = ext2_bmap(ei, blk, 0, &bno);
    if(brc != FS_OK)
      return brc;
    if(bno == 0)
      continue;
    struct bbuf *bp = bcache_read(&bc, bno);
    if(bp == 0)
      return FS_ERR_IO;
    for(uint pos = 0; pos < ext2fs.block_size; ){
      struct ext2_dirent *de = (struct ext2_dirent *)(bp->data + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size)){
        bcache_relse(&bc, bp);
        return FS_ERR_IO;
      }
      if(de->inode != 0){
        int is_dot = (de->name_len == 1 && de->name[0] == '.');
        int is_dotdot = (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.');
        if(!is_dot && !is_dotdot){
          bcache_relse(&bc, bp);
          return FS_ERR_NOTEMPTY;
        }
      }
      pos += de->rec_len;
    }
    bcache_relse(&bc, bp);
  }
  return FS_OK;
}

static int
ext2_dir_add(struct ext2_inode *dei, const char *name, uint namelen,
             uint inum, uchar file_type)
{
  if(namelen == 0 || namelen > EXT2_NAME_MAX)
    return FS_ERR_INVAL;
  uint need = ext2_align4(8U + namelen);

  uint nblks = ext2_dir_nblks(dei->size);
  for(uint blk = 0; blk < nblks; blk++){
    uint bno = 0;
    int brc = ext2_bmap(dei, blk, 0, &bno);
    if(brc != FS_OK)
      return brc;
    if(bno == 0)
      continue;
    struct bbuf *bp = bcache_read(&bc, bno);
    if(bp == 0)
      return FS_ERR_IO;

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
        int rc = bcache_mark_dirty(&bc, bp);
        bcache_relse(&bc, bp);
        return (rc < 0) ? FS_ERR_IO : FS_OK;
      }
      if(de->rec_len >= actual + need){
        struct ext2_dirent *newde = (struct ext2_dirent *)(bp->data + pos + actual);
        newde->inode = inum;
        newde->rec_len = (ushort)(de->rec_len - actual);
        newde->name_len = (uchar)namelen;
        newde->file_type = file_type;
        memmove(newde->name, name, namelen);
        de->rec_len = (ushort)actual;
        int rc = bcache_mark_dirty(&bc, bp);
        bcache_relse(&bc, bp);
        return (rc < 0) ? FS_ERR_IO : FS_OK;
      }
      pos += de->rec_len;
    }
    bcache_relse(&bc, bp);
    if(bad)
      return FS_ERR_IO;
  }

  // Round up before appending so an unaligned dir i_size never overwrites an
  // existing block (e.g. block 0) and guard 32-bit size against wraparound.
  uint64 new_blk = ((uint64)dei->size + ext2fs.block_size - 1ULL) / ext2fs.block_size;
  uint64 new_size = (new_blk + 1ULL) * ext2fs.block_size;
  if(new_blk >= ext2_max_file_blocks(ext2fs.block_size) || new_size > 0xffffffffULL)
    return FS_ERR_NOSPC;

  uint bno = 0;
  int brc = ext2_bmap(dei, (uint)new_blk, 1, &bno);
  if(brc != FS_OK)
    return brc;
  struct bbuf *bp = bcache_get(&bc, bno);
  if(bp == 0){
    ext2_fail_metadata_io();
    return FS_ERR_IO;
  }
  memset(bp->data, 0, BLK_BSIZE);
  struct ext2_dirent *de = (struct ext2_dirent *)bp->data;
  de->inode = inum;
  de->rec_len = (ushort)ext2fs.block_size;
  de->name_len = (uchar)namelen;
  de->file_type = file_type;
  memmove(de->name, name, namelen);
  int rc = bcache_mark_dirty(&bc, bp);
  bcache_relse(&bc, bp);
  if(rc < 0){
    ext2_fail_metadata_io();
    return FS_ERR_IO;
  }

  uint old_size = dei->size;
  dei->size = (uint)new_size;
  if(ext2_sync_inode(dei) < 0){
    dei->size = old_size;
    ext2_fail_metadata_io();
    return FS_ERR_IO;
  }
  return FS_OK;
}

static int
ext2_init_dir(uint inum, uint parent, uint bno)
{
  struct bbuf *bp = bcache_get(&bc, bno);
  if(bp == 0)
    return -1;
  memset(bp->data, 0, BLK_BSIZE);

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

  int rc = bcache_mark_dirty(&bc, bp);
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
  if(block_size != BLK_BSIZE)
    return -1;
  // For 1024-byte ext2 blocks, block 1 holds the superblock and block 2 holds
  // the group descriptor table; s_first_data_block == 0 would alias them.
  if(sb->s_first_data_block != 1U)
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
  // Block 1 = superblock, block 2 = group descriptor table; group metadata
  // must lie strictly beyond them and be mutually disjoint.
  uint min_meta_bno = sb->s_first_data_block + 2U;
  if(gd->bg_block_bitmap < min_meta_bno ||
     gd->bg_block_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_bitmap < min_meta_bno ||
     gd->bg_inode_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_table < min_meta_bno ||
     gd->bg_inode_table >= sb->s_blocks_count)
    return -1;

  uint64 itbl_bytes = (uint64)sb->s_inodes_count * inode_size;
  uint64 itbl_blocks = (itbl_bytes + block_size - 1) / block_size;
  if((uint64)gd->bg_inode_table + itbl_blocks > sb->s_blocks_count)
    return -1;
  if(gd->bg_block_bitmap == gd->bg_inode_bitmap)
    return -1;
  if((uint64)gd->bg_block_bitmap >= gd->bg_inode_table &&
     (uint64)gd->bg_block_bitmap < (uint64)gd->bg_inode_table + itbl_blocks)
    return -1;
  if((uint64)gd->bg_inode_bitmap >= gd->bg_inode_table &&
     (uint64)gd->bg_inode_bitmap < (uint64)gd->bg_inode_table + itbl_blocks)
    return -1;
  return 0;
}

// ---- Single-group ext2 fsck & repair engine ----

static uchar  fsck_bmap[BLK_BSIZE];
static uchar  fsck_imap[BLK_BSIZE];
static uchar  fsck_dir_bmap[BLK_BSIZE];
static uchar  fsck_dir_todo[BLK_BSIZE];
static uchar  fsck_dir_done[BLK_BSIZE];
static ushort fsck_nlink[EXT2_FSCK_MAX_BITS + 1];
static ushort fsck_dir_parent[EXT2_FSCK_MAX_BITS + 1];
static uchar  fsck_dir_buf[BLK_BSIZE];
static uchar  fsck_outer_buf[BLK_BSIZE];
static uchar  fsck_inner_buf[BLK_BSIZE];

static void
ext2_fsck_mark_bno(uint bno)
{
  if(bno >= ext2fs.sb.s_first_data_block && bno < ext2fs.sb.s_blocks_count)
    ext2_set_bit(fsck_bmap, bno - ext2fs.sb.s_first_data_block);
}

static int
ext2_fsck_valid_user_bno(uint bno, uint first_user_bno)
{
  return bno >= first_user_bno &&
         bno < ext2fs.sb.s_blocks_count &&
         bno != ext2fs.gd.bg_block_bitmap &&
         bno != ext2fs.gd.bg_inode_bitmap;
}

static int
ext2_fsck_claim_user_bno(uint bno, uint first_user_bno)
{
  if(!ext2_fsck_valid_user_bno(bno, first_user_bno))
    return 0;
  uint bit = bno - ext2fs.sb.s_first_data_block;
  if(ext2_test_bit(fsck_bmap, bit))
    return 0;
  ext2_set_bit(fsck_bmap, bit);
  return 1;
}

static int
ext2_fsck_dinode_bmap(const struct ext2_dinode *di, uint bn,
                      uint first_user_bno, uint *bno_out)
{
  *bno_out = 0;
  if(bn < EXT2_NDIRECT){
    uint b = di->i_block[bn];
    if(ext2_fsck_valid_user_bno(b, first_user_bno))
      *bno_out = b;
    return FS_OK;
  }

  bn -= EXT2_NDIRECT;
  uint nind = ext2fs.block_size / sizeof(uint);
  int ok = 0;
  if(bn < nind){
    uint ind = di->i_block[EXT2_NDIRECT];
    if(!ext2_fsck_valid_user_bno(ind, first_user_bno))
      return FS_OK;
    uint b = ext2_read_u32(ind, bn, &ok);
    if(!ok)
      return FS_ERR_IO;
    if(ext2_fsck_valid_user_bno(b, first_user_bno))
      *bno_out = b;
    return FS_OK;
  }

  bn -= nind;
  if(bn >= nind * nind)
    return FS_OK;
  uint dind = di->i_block[EXT2_NDIRECT + 1];
  if(!ext2_fsck_valid_user_bno(dind, first_user_bno))
    return FS_OK;
  uint inner = ext2_read_u32(dind, bn / nind, &ok);
  if(!ok)
    return FS_ERR_IO;
  if(!ext2_fsck_valid_user_bno(inner, first_user_bno))
    return FS_OK;
  uint b = ext2_read_u32(inner, bn % nind, &ok);
  if(!ok)
    return FS_ERR_IO;
  if(ext2_fsck_valid_user_bno(b, first_user_bno))
    *bno_out = b;
  return FS_OK;
}

static int
ext2_fsck_mark_reserved_inode(const struct ext2_dinode *di, uint first_user_bno)
{
  uint nind = ext2fs.block_size / sizeof(uint);
  for(int i = 0; i < EXT2_N_BLOCKS; i++){
    uint b = di->i_block[i];
    if(ext2_fsck_valid_user_bno(b, first_user_bno))
      ext2_fsck_mark_bno(b);
  }
  if(ext2_fsck_valid_user_bno(di->i_file_acl, first_user_bno))
    ext2_fsck_mark_bno(di->i_file_acl);

  uint ind = di->i_block[EXT2_NDIRECT];
  if(ext2_fsck_valid_user_bno(ind, first_user_bno)){
    if(bcache_read_bytes(&bc, ext2_block_offset(ind),
                         fsck_inner_buf, ext2fs.block_size) !=
       (int)ext2fs.block_size)
      return -1;
    uint *ents = (uint *)fsck_inner_buf;
    for(uint j = 0; j < nind; j++){
      if(ext2_fsck_valid_user_bno(ents[j], first_user_bno))
        ext2_fsck_mark_bno(ents[j]);
    }
  }

  uint dind = di->i_block[EXT2_NDIRECT + 1];
  if(ext2_fsck_valid_user_bno(dind, first_user_bno)){
    if(bcache_read_bytes(&bc, ext2_block_offset(dind),
                         fsck_outer_buf, ext2fs.block_size) !=
       (int)ext2fs.block_size)
      return -1;
    uint *outer = (uint *)fsck_outer_buf;
    for(uint j = 0; j < nind; j++){
      uint ib = outer[j];
      if(ext2_fsck_valid_user_bno(ib, first_user_bno)){
        ext2_fsck_mark_bno(ib);
        if(bcache_read_bytes(&bc, ext2_block_offset(ib),
                             fsck_inner_buf, ext2fs.block_size) !=
           (int)ext2fs.block_size)
          return -1;
        uint *inner = (uint *)fsck_inner_buf;
        for(uint k = 0; k < nind; k++){
          if(ext2_fsck_valid_user_bno(inner[k], first_user_bno))
            ext2_fsck_mark_bno(inner[k]);
        }
      }
    }
  }
  return 0;
}

static int
ext2_fsck_claim_inode_blocks(struct ext2_dinode *di, uint first_user_bno,
                             uint *fs_blocks_out, int *di_dirty, uint *repairs)
{
  uint nind = ext2fs.block_size / sizeof(uint);
  uint blocks = 0;

  for(int i = 0; i < EXT2_NDIRECT; i++){
    if(di->i_block[i] != 0){
      if(ext2_fsck_claim_user_bno(di->i_block[i], first_user_bno)){
        blocks++;
      } else {
        di->i_block[i] = 0;
        *di_dirty = 1;
        (*repairs)++;
      }
    }
  }

  if(di->i_block[EXT2_NDIRECT] != 0){
    uint ind = di->i_block[EXT2_NDIRECT];
    if(!ext2_fsck_claim_user_bno(ind, first_user_bno)){
      di->i_block[EXT2_NDIRECT] = 0;
      *di_dirty = 1;
      (*repairs)++;
    } else {
      blocks++;
      if(bcache_read_bytes(&bc, ext2_block_offset(ind),
                           fsck_inner_buf, ext2fs.block_size) !=
         (int)ext2fs.block_size)
        return -1;
      uint *ents = (uint *)fsck_inner_buf;
      int ind_dirty = 0;
      for(uint j = 0; j < nind; j++){
        if(ents[j] != 0){
          if(ext2_fsck_claim_user_bno(ents[j], first_user_bno)){
            blocks++;
          } else {
            ents[j] = 0;
            ind_dirty = 1;
            (*repairs)++;
          }
        }
      }
      if(ind_dirty &&
         bcache_write_bytes_dirty(&bc, ext2_block_offset(ind),
                                  fsck_inner_buf, ext2fs.block_size) !=
         (int)ext2fs.block_size)
        return -1;
    }
  }

  if(di->i_block[EXT2_NDIRECT + 1] != 0){
    uint dind = di->i_block[EXT2_NDIRECT + 1];
    if(!ext2_fsck_claim_user_bno(dind, first_user_bno)){
      di->i_block[EXT2_NDIRECT + 1] = 0;
      *di_dirty = 1;
      (*repairs)++;
    } else {
      blocks++;
      if(bcache_read_bytes(&bc, ext2_block_offset(dind),
                           fsck_outer_buf, ext2fs.block_size) !=
         (int)ext2fs.block_size)
        return -1;
      uint *outer = (uint *)fsck_outer_buf;
      int outer_dirty = 0;
      for(uint j = 0; j < nind; j++){
        if(outer[j] == 0)
          continue;
        uint ib = outer[j];
        if(!ext2_fsck_claim_user_bno(ib, first_user_bno)){
          outer[j] = 0;
          outer_dirty = 1;
          (*repairs)++;
          continue;
        }
        blocks++;
        if(bcache_read_bytes(&bc, ext2_block_offset(ib),
                             fsck_inner_buf, ext2fs.block_size) !=
           (int)ext2fs.block_size)
          return -1;
        uint *inner = (uint *)fsck_inner_buf;
        int inner_dirty = 0;
        for(uint k = 0; k < nind; k++){
          if(inner[k] != 0){
            if(ext2_fsck_claim_user_bno(inner[k], first_user_bno)){
              blocks++;
            } else {
              inner[k] = 0;
              inner_dirty = 1;
              (*repairs)++;
            }
          }
        }
        if(inner_dirty &&
           bcache_write_bytes_dirty(&bc, ext2_block_offset(ib),
                                    fsck_inner_buf, ext2fs.block_size) !=
           (int)ext2fs.block_size)
          return -1;
      }
      if(outer_dirty &&
         bcache_write_bytes_dirty(&bc, ext2_block_offset(dind),
                                  fsck_outer_buf, ext2fs.block_size) !=
         (int)ext2fs.block_size)
        return -1;
    }
  }

  if(di->i_block[14] != 0){
    di->i_block[14] = 0;
    *di_dirty = 1;
    (*repairs)++;
  }

  if(di->i_file_acl != 0){
    if(ext2_fsck_claim_user_bno(di->i_file_acl, first_user_bno)){
      blocks++;
    } else {
      di->i_file_acl = 0;
      *di_dirty = 1;
      (*repairs)++;
    }
  }

  *fs_blocks_out = blocks;
  return 0;
}

static int
ext2_fsck_volume(uint *repairs_out)
{
  uint repairs = 0;
  uint block_size = ext2fs.block_size;
  uint first_bno = ext2fs.sb.s_first_data_block;
  uint total_bno = ext2fs.sb.s_blocks_count;
  uint nblocks_grp = total_bno - first_bno;
  uint ninodes = ext2fs.sb.s_inodes_count;
  uint first_ino = ext2fs.sb.s_first_ino ? ext2fs.sb.s_first_ino : 11U;

  if(nblocks_grp > EXT2_FSCK_MAX_BITS || ninodes > EXT2_FSCK_MAX_BITS ||
     first_ino <= EXT2_ROOT_INO || first_ino > ninodes + 1)
    return FS_ERR_INVAL;

  uint itbl_blocks = (uint)(((uint64)ninodes * ext2fs.inode_size + block_size - 1) / block_size);
  uint first_user_bno = ext2fs.gd.bg_inode_table + itbl_blocks;
  if(first_user_bno > total_bno)
    return FS_ERR_INVAL;

  memset(fsck_bmap, 0, sizeof(fsck_bmap));
  memset(fsck_imap, 0, sizeof(fsck_imap));
  memset(fsck_dir_bmap, 0, sizeof(fsck_dir_bmap));
  memset(fsck_dir_todo, 0, sizeof(fsck_dir_todo));
  memset(fsck_dir_done, 0, sizeof(fsck_dir_done));
  memset(fsck_nlink, 0, sizeof(fsck_nlink));
  memset(fsck_dir_parent, 0, sizeof(fsck_dir_parent));

  for(uint bno = first_bno; bno < first_user_bno; bno++)
    ext2_fsck_mark_bno(bno);
  ext2_fsck_mark_bno(ext2fs.gd.bg_block_bitmap);
  ext2_fsck_mark_bno(ext2fs.gd.bg_inode_bitmap);
  for(uint i = 0; i < itbl_blocks; i++)
    ext2_fsck_mark_bno(ext2fs.gd.bg_inode_table + i);
  for(uint bit = nblocks_grp; bit < EXT2_FSCK_MAX_BITS; bit++)
    ext2_set_bit(fsck_bmap, bit);

  for(uint inum = 1; inum < first_ino; inum++){
    if(inum != EXT2_ROOT_INO)
      ext2_set_bit(fsck_imap, inum - 1);
  }
  for(uint bit = ninodes; bit < EXT2_FSCK_MAX_BITS; bit++)
    ext2_set_bit(fsck_imap, bit);

  for(uint inum = 1; inum < first_ino; inum++){
    if(inum == EXT2_ROOT_INO)
      continue;
    struct ext2_dinode rdi;
    if(ext2_read_dinode(inum, &rdi) < 0)
      return FS_ERR_IO;
    if(rdi.i_mode != 0){
      if(ext2_fsck_mark_reserved_inode(&rdi, first_user_bno) < 0)
        return FS_ERR_IO;
    }
  }

  // Pass 1: Walk reachable directory tree from EXT2_ROOT_INO, enforce single
  // parent per subdirectory (no directory hard-link cycles), repair "." / "..",
  // and compute exact link counts.
  struct ext2_dinode root_di;
  if(ext2_read_dinode(EXT2_ROOT_INO, &root_di) < 0)
    return FS_ERR_IO;
  if((root_di.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR)
    return FS_ERR_INVAL;

  fsck_dir_parent[EXT2_ROOT_INO] = EXT2_ROOT_INO;
  ext2_set_bit(fsck_dir_todo, EXT2_ROOT_INO - 1);
  uint used_dirs = 0;

  for(;;){
    uint next_dinum = 0;
    for(uint bit = 0; bit < ninodes; bit++){
      if(ext2_test_bit(fsck_dir_todo, bit) && !ext2_test_bit(fsck_dir_done, bit)){
        next_dinum = bit + 1;
        break;
      }
    }
    if(next_dinum == 0)
      break;

    ext2_clear_bit(fsck_dir_todo, next_dinum - 1);
    ext2_set_bit(fsck_dir_done, next_dinum - 1);
    used_dirs++;

    uint exp_parent = fsck_dir_parent[next_dinum]
                      ? (uint)fsck_dir_parent[next_dinum]
                      : EXT2_ROOT_INO;
    int seen_dot = 0;
    int seen_dotdot = 0;

    struct ext2_dinode ddi;
    if(ext2_read_dinode(next_dinum, &ddi) < 0)
      return FS_ERR_IO;

    // Align and cap directory i_size to addressable block boundaries before scanning.
    uint64 max_dir_blks = ext2_max_file_blocks(block_size);
    uint64 max_dir_bytes = max_dir_blks * (uint64)block_size;
    uint64 scan_bytes = ddi.i_size;
    if(scan_bytes > max_dir_bytes)
      scan_bytes = max_dir_bytes;
    uint64 aligned_bytes = (scan_bytes / block_size) * (uint64)block_size;
    if((scan_bytes % block_size) != 0){
      uint tail_bno = 0;
      uint tail_blk = (uint)(scan_bytes / block_size);
      if(tail_blk < max_dir_blks &&
         ext2_fsck_dinode_bmap(&ddi, tail_blk, first_user_bno, &tail_bno) == FS_OK &&
         tail_bno != 0)
        aligned_bytes = ((uint64)tail_blk + 1ULL) * block_size;
      if(aligned_bytes > max_dir_bytes)
        aligned_bytes = max_dir_bytes;
    }
    if((uint64)ddi.i_size != aligned_bytes){
      ddi.i_size = (uint)aligned_bytes;
      if(ext2_write_dinode(next_dinum, &ddi) < 0)
        return FS_ERR_IO;
      repairs++;
    }

    uint dir_nblks = (uint)(aligned_bytes / block_size);
    for(uint blk = 0; blk < dir_nblks; blk++){
      uint bno = 0;
      int brc = ext2_fsck_dinode_bmap(&ddi, blk, first_user_bno, &bno);
      if(brc != FS_OK)
        return brc;
      if(bno == 0)
        continue;
      uint dbit = bno - first_bno;
      if(ext2_test_bit(fsck_dir_bmap, dbit))
        continue;
      ext2_set_bit(fsck_dir_bmap, dbit);

      if(bcache_read_bytes(&bc, ext2_block_offset(bno), fsck_dir_buf, block_size) !=
         (int)block_size)
        return FS_ERR_IO;

      int blk_dirty = 0;
      uint prev_pos = 0;
      int has_prev = 0;
      for(uint pos = 0; pos < block_size; ){
        struct ext2_dirent *de = (struct ext2_dirent *)(fsck_dir_buf + pos);
        if(!ext2_dirent_valid(de, pos, block_size)){
          if(has_prev){
            struct ext2_dirent *pde = (struct ext2_dirent *)(fsck_dir_buf + prev_pos);
            pde->rec_len = (ushort)(block_size - prev_pos);
          } else {
            memset(de, 0, 8);
            de->rec_len = (ushort)block_size;
          }
          blk_dirty = 1;
          repairs++;
          break;
        }
        if(de->inode != 0 && de->name_len == 0){
          // Clear ghost directory entries (non-zero inode with zero-length name).
          de->inode = 0;
          blk_dirty = 1;
          repairs++;
        } else if(de->inode != 0){
          int is_dot = (de->name_len == 1 && de->name[0] == '.');
          int is_dotdot = (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.');
          if(is_dot){
            if(seen_dot){
              de->inode = 0;
              blk_dirty = 1;
              repairs++;
            } else {
              seen_dot = 1;
              if(de->inode != next_dinum ||
                 (de->file_type != 0 && de->file_type != EXT2_FT_DIR)){
                de->inode = next_dinum;
                de->file_type = EXT2_FT_DIR;
                blk_dirty = 1;
                repairs++;
              }
              if(fsck_nlink[next_dinum] < 0xffffU)
                fsck_nlink[next_dinum]++;
            }
          } else if(is_dotdot){
            if(seen_dotdot){
              de->inode = 0;
              blk_dirty = 1;
              repairs++;
            } else {
              seen_dotdot = 1;
              if(de->inode != exp_parent ||
                 (de->file_type != 0 && de->file_type != EXT2_FT_DIR)){
                de->inode = exp_parent;
                de->file_type = EXT2_FT_DIR;
                blk_dirty = 1;
                repairs++;
              }
              if(fsck_nlink[exp_parent] < 0xffffU)
                fsck_nlink[exp_parent]++;
            }
          } else {
            int ok_ino = (de->inode >= first_ino && de->inode <= ninodes);
            struct ext2_dinode tdi;
            if(ok_ino){
              if(ext2_read_dinode(de->inode, &tdi) < 0)
                return FS_ERR_IO;
              if(tdi.i_mode == 0 || !ext2_supported_mode(tdi.i_mode))
                ok_ino = 0;
              else if(ext2_mode_to_type(tdi.i_mode) == T_DIR &&
                      fsck_dir_parent[de->inode] != 0)
                ok_ino = 0;
            }
            if(!ok_ino){
              de->inode = 0;
              blk_dirty = 1;
              repairs++;
            } else {
              short ttype = ext2_mode_to_type(tdi.i_mode);
              uchar exp_ft = (ttype == T_DIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
              if(de->file_type != 0 && de->file_type != exp_ft){
                de->file_type = exp_ft;
                blk_dirty = 1;
                repairs++;
              }
              if(fsck_nlink[de->inode] < 0xffffU)
                fsck_nlink[de->inode]++;
              if(ttype == T_DIR){
                fsck_dir_parent[de->inode] = (ushort)next_dinum;
                if(!ext2_test_bit(fsck_dir_done, de->inode - 1))
                  ext2_set_bit(fsck_dir_todo, de->inode - 1);
              }
            }
          }
        }
        prev_pos = pos;
        has_prev = 1;
        pos += de->rec_len;
      }

      if(blk_dirty &&
         bcache_write_bytes_dirty(&bc, ext2_block_offset(bno),
                                  fsck_dir_buf, block_size) != (int)block_size)
        return FS_ERR_IO;
    }

    // Do not fabricate nlink counts for missing '.'/'..'; only ensure root
    // never drops to nlink == 0 since Pass 2 always preserves EXT2_ROOT_INO.
    if(next_dinum == EXT2_ROOT_INO && fsck_nlink[EXT2_ROOT_INO] == 0)
      fsck_nlink[EXT2_ROOT_INO] = 1;
  }

  // Pass 2: Claim reachable directory blocks first (so cross-linked regular
  // files lose duplicate block pointers rather than live directories), then
  // reclaim orphan dinodes and validate regular file block trees / link counts.
  for(int dir_pass = 1; dir_pass >= 0; dir_pass--){
    for(uint inum = 1; inum <= ninodes; inum++){
      if(inum != EXT2_ROOT_INO && inum < first_ino)
        continue;
      int is_reach_dir = ext2_test_bit(fsck_dir_done, inum - 1);
      if(dir_pass ? !is_reach_dir : is_reach_dir)
        continue;

      struct ext2_dinode di;
      if(ext2_read_dinode(inum, &di) < 0)
        return FS_ERR_IO;
      if(di.i_mode == 0)
        continue;

      if(!ext2_supported_mode(di.i_mode) ||
         (fsck_nlink[inum] == 0 && inum != EXT2_ROOT_INO)){
        memset(&di, 0, sizeof(di));
        if(ext2_write_dinode(inum, &di) < 0)
          return FS_ERR_IO;
        repairs++;
        continue;
      }

      ext2_set_bit(fsck_imap, inum - 1);
      int di_dirty = 0;
      uint fs_blocks = 0;
      if(ext2_fsck_claim_inode_blocks(&di, first_user_bno, &fs_blocks,
                                      &di_dirty, &repairs) < 0)
        return FS_ERR_IO;

      uint exp_iblocks = fs_blocks * (block_size / 512U);
      ushort exp_links = fsck_nlink[inum];
      if(di.i_links_count != exp_links){
        di.i_links_count = exp_links;
        di_dirty = 1;
        repairs++;
      }
      if(di.i_blocks != exp_iblocks){
        di.i_blocks = exp_iblocks;
        di_dirty = 1;
        repairs++;
      }
      if(di.i_dtime != 0){
        di.i_dtime = 0;
        di_dirty = 1;
        repairs++;
      }
      if(di_dirty && ext2_write_dinode(inum, &di) < 0)
        return FS_ERR_IO;
    }
  }

  // Pass 3: Reconcile block bitmap, inode bitmap, and super/group summary counts.
  if(bcache_read_bytes(&bc, ext2_block_offset(ext2fs.gd.bg_block_bitmap),
                       fsck_dir_buf, block_size) != (int)block_size)
    return FS_ERR_IO;
  if(memcmp(fsck_dir_buf, fsck_bmap, block_size) != 0){
    uint bdiffs = 0;
    for(uint bit = 0; bit < nblocks_grp; bit++){
      if(ext2_test_bit(fsck_dir_buf, bit) != ext2_test_bit(fsck_bmap, bit))
        bdiffs++;
    }
    repairs += (bdiffs > 0) ? bdiffs : 1U;
    if(bcache_write_bytes_dirty(&bc, ext2_block_offset(ext2fs.gd.bg_block_bitmap),
                                fsck_bmap, block_size) != (int)block_size)
      return FS_ERR_IO;
  }

  if(bcache_read_bytes(&bc, ext2_block_offset(ext2fs.gd.bg_inode_bitmap),
                       fsck_dir_buf, block_size) != (int)block_size)
    return FS_ERR_IO;
  if(memcmp(fsck_dir_buf, fsck_imap, block_size) != 0){
    uint idiffs = 0;
    for(uint bit = 0; bit < ninodes; bit++){
      if(ext2_test_bit(fsck_dir_buf, bit) != ext2_test_bit(fsck_imap, bit))
        idiffs++;
    }
    repairs += (idiffs > 0) ? idiffs : 1U;
    if(bcache_write_bytes_dirty(&bc, ext2_block_offset(ext2fs.gd.bg_inode_bitmap),
                                fsck_imap, block_size) != (int)block_size)
      return FS_ERR_IO;
  }

  uint free_blocks = 0;
  for(uint bit = 0; bit < nblocks_grp; bit++){
    if(!ext2_test_bit(fsck_bmap, bit))
      free_blocks++;
  }
  uint free_inodes = 0;
  for(uint bit = 0; bit < ninodes; bit++){
    if(!ext2_test_bit(fsck_imap, bit))
      free_inodes++;
  }

  int sb_dirty = 0, gd_dirty = 0;
  if(ext2fs.sb.s_free_blocks_count != free_blocks){
    ext2fs.sb.s_free_blocks_count = free_blocks;
    sb_dirty = 1;
  }
  if(ext2fs.sb.s_free_inodes_count != free_inodes){
    ext2fs.sb.s_free_inodes_count = free_inodes;
    sb_dirty = 1;
  }
  if(ext2fs.gd.bg_free_blocks_count != (ushort)free_blocks){
    ext2fs.gd.bg_free_blocks_count = (ushort)free_blocks;
    gd_dirty = 1;
  }
  if(ext2fs.gd.bg_free_inodes_count != (ushort)free_inodes){
    ext2fs.gd.bg_free_inodes_count = (ushort)free_inodes;
    gd_dirty = 1;
  }
  if(ext2fs.gd.bg_used_dirs_count != (ushort)used_dirs){
    ext2fs.gd.bg_used_dirs_count = (ushort)used_dirs;
    gd_dirty = 1;
  }
  if(sb_dirty || gd_dirty){
    repairs++;
    if(sb_dirty && ext2_write_super() < 0)
      return FS_ERR_IO;
    if(gd_dirty && ext2_write_group() < 0)
      return FS_ERR_IO;
  }

  if(repairs_out)
    *repairs_out = repairs;
  return FS_OK;
}

static int
ext2_load_volume_meta(uint64 vol_blocks)
{
  if(bcache_init(&bc, bbufs, NBUF, blk_cap) < 0)
    return FS_ERR_IO;
  fs_server_attach_bcache(&fs_srv, &bc);

  struct ext2_super sb;
  struct ext2_group_desc gd;
  uint block_size = 0, inode_size = 0;

  if(bcache_read_bytes(&bc, EXT2_SUPER_OFFSET, (uchar *)&sb, sizeof(sb)) !=
     (int)sizeof(sb))
    return FS_ERR_IO;
  if(ext2_validate_super(&sb, vol_blocks, &block_size, &inode_size) < 0)
    return FS_ERR_INVAL;

  uint gd_block = sb.s_first_data_block + 1;
  if(gd_block >= sb.s_blocks_count ||
     bcache_read_bytes(&bc, (uint64)gd_block * block_size, (uchar *)&gd, sizeof(gd)) !=
     (int)sizeof(gd))
    return FS_ERR_IO;
  if(ext2_validate_group(&sb, &gd, block_size, inode_size) < 0)
    return FS_ERR_INVAL;

  memset(&ext2fs, 0, sizeof(ext2fs));
  ext2fs.block_size = block_size;
  ext2fs.inode_size = inode_size;
  ext2fs.vol_blocks = vol_blocks;
  ext2fs.sb = sb;
  ext2fs.gd = gd;
  return FS_OK;
}

// ---- FS_OP_* backend callbacks ----

static void
ext2_teardown_session(void)
{
  if(ext2fs.used){
    if(!ext2fs.faulted){
      for(int i = 0; i < NINODE; i++){
        if(itable[i].used && itable[i].nlink == 0)
          ext2_reclaim_inode(&itable[i]);
      }
      (void)ext2_commit_flush();
    } else {
      bcache_invalidate(&bc);
      ext2fs.sb.s_state = EXT2_ERROR_FS;
      if(ext2_write_super() == 0)
        (void)bcache_flush(&bc);
    }
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    memset(itable, 0, sizeof(itable));
  }
}

static void
ext2_op_teardown(void *ctx)
{
  (void)ctx;
  ext2_teardown_session();
}

static int
ext2_op_mount(void *ctx, uint dev, uint64 vol_blocks, struct fs_node_info *root_out)
{
  (void)ctx;
  (void)dev;

  memset(itable, 0, sizeof(itable));
  int mrc = ext2_load_volume_meta(vol_blocks);
  if(mrc != FS_OK){
    memset(&ext2fs, 0, sizeof(ext2fs));
    return mrc;
  }

  int clean = ((ext2fs.sb.s_state & EXT2_VALID_FS) != 0) &&
              ((ext2fs.sb.s_state & EXT2_ERROR_FS) == 0);
  if(!clean){
    int frc = ext2_fsck_volume(0);
    if(frc != FS_OK){
      bcache_invalidate(&bc);
      memset(&ext2fs, 0, sizeof(ext2fs));
      return frc;
    }
  }

  struct ext2_inode *root = 0;
  int rrc = ei_load(EXT2_ROOT_INO, 1, &root);
  if(rrc != FS_OK || root->type != T_DIR){
    if(root != 0)
      ei_free_slot(root);
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    return (rrc != FS_OK) ? rrc : FS_ERR_IO;
  }

  ext2fs.sb.s_state = 0;
  if(ext2_write_super() < 0 || bcache_flush(&bc) < 0){
    ei_free_slot(root);
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    return FS_ERR_IO;
  }
  bcache_invalidate(&bc);
  ext2fs.used = 1;

  ext2_fill_node(root, root_out);
  return FS_OK;
}

static int
ext2_op_unmount(void *ctx)
{
  (void)ctx;
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && itable[i].vfs_refs > 0)
      return FS_ERR_BUSY;
  }

  int rc = FS_OK;
  if(ext2fs.used){
    int was_faulted = ext2fs.faulted;
    if(!ext2fs.faulted){
      for(int i = 0; i < NINODE; i++){
        if(itable[i].used && itable[i].nlink == 0)
          ext2_reclaim_inode(&itable[i]);
      }
    }
    if(!ext2fs.faulted){
      ext2fs.sb.s_state = EXT2_VALID_FS;
      if(ext2_write_super() < 0 || ext2_commit_flush() < 0)
        rc = FS_ERR_IO;
    } else {
      if(!was_faulted)
        rc = FS_ERR_IO;
      bcache_invalidate(&bc);
      ext2fs.sb.s_state = EXT2_ERROR_FS;
      if(ext2_write_super() == 0)
        (void)bcache_flush(&bc);
    }
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    memset(itable, 0, sizeof(itable));
  }
  return rc;
}

static int
ext2_op_fsck(void *ctx, uint dev, uint64 vol_blocks)
{
  (void)ctx;
  (void)dev;

  int mrc = ext2_load_volume_meta(vol_blocks);
  if(mrc != FS_OK){
    memset(&ext2fs, 0, sizeof(ext2fs));
    return mrc;
  }

  uint repairs = 0;
  int frc = ext2_fsck_volume(&repairs);
  if(frc != FS_OK){
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    return frc;
  }

  if(ext2fs.sb.s_state != EXT2_VALID_FS){
    ext2fs.sb.s_state = EXT2_VALID_FS;
    if(ext2_write_super() < 0){
      bcache_invalidate(&bc);
      memset(&ext2fs, 0, sizeof(ext2fs));
      return FS_ERR_IO;
    }
  }

  if(bcache_flush(&bc) < 0){
    bcache_invalidate(&bc);
    memset(&ext2fs, 0, sizeof(ext2fs));
    return FS_ERR_IO;
  }

  bcache_invalidate(&bc);
  memset(&ext2fs, 0, sizeof(ext2fs));
  return (int)(repairs > 0x7fffffffU ? 0x7fffffffU : repairs);
}

static int
ext2_op_lookup(void *ctx, uint64 dir_inum, const char *name, uint nlen,
               struct fs_node_info *out)
{
  (void)ctx;
  struct ext2_inode *dp = ei_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  struct ext2_dirent de;
  int frc = ext2_find_dirent(dp, name, nlen, &de, 0);
  if(frc != FS_OK)
    return frc;

  struct ext2_inode *ei = 0;
  int lrc = ei_load(de.inode, 1, &ei);
  if(lrc != FS_OK)
    return lrc;
  ext2_fill_node(ei, out);
  return FS_OK;
}

static int
ext2_op_create(void *ctx, uint64 dir_inum, const char *name, uint nlen,
               short type, int open_existing, struct fs_node_info *out)
{
  (void)ctx;
  if(ext2fs.faulted)
    return FS_ERR_ROFS;
  struct ext2_inode *dp = ei_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  struct ext2_dirent de;
  int frc = ext2_find_dirent(dp, name, nlen, &de, 0);
  if(frc == FS_OK){
    struct ext2_inode *ex = 0;
    int lrc = ei_load(de.inode, 0, &ex);
    if(lrc != FS_OK)
      return lrc;
    if(open_existing && type == T_FILE && ex->type == T_FILE){
      ex->vfs_refs++;
      ext2_fill_node(ex, out);
      return FS_OK;
    }
    ei_release_temp(ex);
    return FS_ERR_EXIST;
  }
  if(frc != FS_ERR_NOENT)
    return frc;

  if(type != T_FILE && type != T_DIR)
    return FS_ERR_INVAL;
  if(type == T_DIR && dp->nlink >= EXT2_LINK_MAX)
    return FS_ERR_INVAL;

  // Reserve in-memory tracking slot BEFORE mutating on-disk state.
  struct ext2_inode *ei = ei_alloc_slot();
  if(ei == 0)
    return FS_ERR_NOMEM;

  uint inum = 0;
  int irc = ext2_alloc_inode(&inum);
  if(irc != FS_OK){
    ei_free_slot(ei);
    return irc;
  }

  struct ext2_dinode di;
  memset(&di, 0, sizeof(di));
  di.i_mode = ext2_type_to_mode(type);
  di.i_links_count = (type == T_DIR) ? 2 : 1;

  uint bno = 0;
  if(type == T_DIR){
    int arc = ext2_alloc_block(&bno);
    if(arc != FS_OK || ext2_init_dir(inum, dp->inum, bno) < 0){
      if(bno != 0 && ext2_free_block(bno) < 0)
        ext2_fail_metadata_io();
      if(ext2_free_inode(inum) < 0)
        ext2_fail_metadata_io();
      (void)ext2_commit_flush();
      ei_free_slot(ei);
      return (arc != FS_OK) ? arc : FS_ERR_IO;
    }
    di.i_size = ext2fs.block_size;
    di.i_blocks = ext2fs.block_size / 512U;
    di.i_block[0] = bno;
  }

  int drc = (ext2_write_dinode(inum, &di) < 0)
    ? FS_ERR_IO
    : ext2_dir_add(dp, name, nlen, inum,
                   (type == T_DIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE);
  if(drc != FS_OK){
    if(type == T_DIR && ext2_free_block(bno) < 0)
      ext2_fail_metadata_io();
    if(ext2_free_inode(inum) < 0)
      ext2_fail_metadata_io();
    (void)ext2_commit_flush();
    ei_free_slot(ei);
    return drc;
  }

  if(type == T_DIR){
    dp->nlink++;
    if(ext2_sync_inode(dp) < 0){
      dp->nlink--;
      uint entry_off = 0;
      if(ext2_find_dirent(dp, name, nlen, 0, &entry_off) != FS_OK ||
         ext2_remove_dirent(entry_off) < 0)
        ext2_fail_metadata_io();
      if(ext2_free_block(bno) < 0)
        ext2_fail_metadata_io();
      if(ext2_free_inode(inum) < 0)
        ext2_fail_metadata_io();
      (void)ext2_commit_flush();
      ei_free_slot(ei);
      return FS_ERR_IO;
    }
    ext2fs.gd.bg_used_dirs_count++;
    if(ext2_write_group() < 0){
      ext2fs.gd.bg_used_dirs_count--;
      ext2_fail_metadata_io();
      (void)ext2_commit_flush();
      ei_free_slot(ei);
      return FS_ERR_IO;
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

  if(ext2_commit_flush() < 0){
    ei_free_slot(ei);
    return FS_ERR_IO;
  }

  ext2_fill_node(ei, out);
  return FS_OK;
}

static int
ext2_op_unlink(void *ctx, uint64 dir_inum, const char *name, uint nlen)
{
  (void)ctx;
  if(ext2fs.faulted)
    return FS_ERR_ROFS;
  struct ext2_inode *dp = ei_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;

  struct ext2_dirent de;
  uint entry_off = 0;
  int frc = ext2_find_dirent(dp, name, nlen, &de, &entry_off);
  if(frc != FS_OK)
    return frc;
  if(de.inode == dp->inum)
    return FS_ERR_INVAL;

  struct ext2_inode *target = 0;
  int lrc = ei_load(de.inode, 0, &target);
  if(lrc != FS_OK)
    return lrc;

  if(target->type == T_DIR){
    int erc = ext2_check_dir_empty(target);
    if(erc != FS_OK){
      ei_release_temp(target);
      return erc;
    }
  }

  if(ext2_remove_dirent(entry_off) < 0){
    ei_release_temp(target);
    return FS_ERR_IO;
  }

  if(target->type == T_DIR){
    dp->nlink--;
    if(ext2_sync_inode(dp) < 0){
      dp->nlink++;
      ext2_fail_metadata_io();
      ei_release_temp(target);
      return FS_ERR_IO;
    }
    target->nlink = 0;
  } else if(target->nlink > 0){
    target->nlink--;
  }

  if(ext2_sync_inode(target) < 0){
    ext2_fail_metadata_io();
    ei_release_temp(target);
    return FS_ERR_IO;
  }

  if(target->vfs_refs == 0){
    if(target->nlink == 0)
      ext2_reclaim_inode(target);
    ei_free_slot(target);
  }

  if(ext2_commit_flush() < 0)
    return FS_ERR_IO;
  return FS_OK;
}

static int
ext2_op_link(void *ctx, uint64 target_inum, uint64 dir_inum,
             const char *name, uint nlen)
{
  (void)ctx;
  if(ext2fs.faulted)
    return FS_ERR_ROFS;
  struct ext2_inode *target = ei_find_pinned(target_inum);
  struct ext2_inode *dp = ei_find_pinned(dir_inum);
  if(target == 0 || dp == 0)
    return FS_ERR_BADF;
  if(target->type != T_FILE)
    return FS_ERR_ISDIR;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(target->nlink < 1 || dp->nlink < 1)
    return FS_ERR_NOENT;
  if(target->nlink >= EXT2_LINK_MAX)
    return FS_ERR_INVAL;

  int frc = ext2_find_dirent(dp, name, nlen, 0, 0);
  if(frc == FS_OK)
    return FS_ERR_EXIST;
  if(frc != FS_ERR_NOENT)
    return frc;

  target->nlink++;
  if(ext2_sync_inode(target) < 0){
    target->nlink--;
    return FS_ERR_IO;
  }

  int drc = ext2_dir_add(dp, name, nlen, target->inum, EXT2_FT_REG_FILE);
  if(drc != FS_OK){
    target->nlink--;
    if(ext2_sync_inode(target) < 0)
      ext2_fail_metadata_io();
    (void)ext2_commit_flush();
    return drc;
  }

  if(ext2_commit_flush() < 0)
    return FS_ERR_IO;
  return FS_OK;
}

static uint8
ext2_ft_to_type(uchar ft)
{
  if(ft == EXT2_FT_DIR)
    return T_DIR;
  if(ft == EXT2_FT_REG_FILE)
    return T_FILE;
  return 0;
}

static int
ext2_readdir_flush(uint64 rcvid, uint *tot_io, uint *blen_io)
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
ext2_readdir_to_grant(struct ext2_inode *ei, uint64 rcvid, uint *off, uint n)
{
  if(n == 0)
    return 0;

  uint tot = 0;
  uint blen = 0;
  uint64 cur = *off;
  uint64 staged_off = cur;
  uint64 max_bytes = ext2_max_file_blocks(ext2fs.block_size) * (uint64)ext2fs.block_size;
  uint64 limit = ((uint64)ei->size < max_bytes) ? (uint64)ei->size : max_bytes;

  while(cur < limit){
    uint blk = (uint)(cur / ext2fs.block_size);
    uint pos = (uint)(cur % ext2fs.block_size);
    uint bno = 0;
    int brc = ext2_bmap(ei, blk, 0, &bno);
    if(brc != FS_OK){
      if(blen > 0 && ext2_readdir_flush(rcvid, &tot, &blen) == FS_OK)
        *off = (staged_off >= limit) ? ei->size : (uint)staged_off;
      return tot ? (int)tot : brc;
    }
    if(bno == 0){
      cur = ((uint64)blk + 1ULL) * ext2fs.block_size;
      if(blen == 0 && tot == 0)
        *off = (cur >= limit) ? ei->size : (uint)cur;
      continue;
    }

    struct bbuf *bp = bcache_read(&bc, bno);
    if(bp == 0){
      if(blen > 0 && ext2_readdir_flush(rcvid, &tot, &blen) == FS_OK)
        *off = (staged_off >= limit) ? ei->size : (uint)staged_off;
      return tot ? (int)tot : FS_ERR_IO;
    }

    int stop = 0;
    int err_rc = 0;
    while(pos < ext2fs.block_size){
      struct ext2_dirent *de = (struct ext2_dirent *)(bp->data + pos);
      if(!ext2_dirent_valid(de, pos, ext2fs.block_size)){
        cur = ((uint64)blk + 1ULL) * ext2fs.block_size;
        if(blen == 0 && tot == 0)
          *off = (cur >= limit) ? ei->size : (uint)cur;
        break;
      }
      uint next_pos = pos + de->rec_len;
      uint64 next_cur = (uint64)blk * ext2fs.block_size + next_pos;
      if(de->inode == 0 || de->name_len == 0){
        pos = next_pos;
        cur = next_cur;
        if(blen == 0 && tot == 0)
          *off = (cur >= limit) ? ei->size : (uint)cur;
        continue;
      }

      uint nlen = ext2_min((uint)de->name_len, FS_MAXNAME);
      uint reclen = FS_DIRENT_RECLEN(nlen);
      if(tot + blen + reclen > n){
        stop = 1;
        if(tot == 0 && blen == 0)
          err_rc = FS_ERR_INVAL;
        break;
      }

      if(blen + reclen > sizeof(readdir_batch)){
        bcache_relse(&bc, bp);
        bp = 0;
        if(ext2_readdir_flush(rcvid, &tot, &blen) != FS_OK)
          return tot ? (int)tot : FS_ERR_INVAL;
        *off = (staged_off >= limit) ? ei->size : (uint)staged_off;
        break;
      }

      blen += fs_dirent_pack(readdir_batch + blen, (uint64)de->inode,
                             ext2_ft_to_type(de->file_type), de->name, nlen);
      pos = next_pos;
      cur = next_cur;
      staged_off = cur;
    }

    if(bp != 0)
      bcache_relse(&bc, bp);
    if(err_rc < 0)
      return err_rc;
    if(stop)
      break;
  }

  if(blen > 0){
    if(ext2_readdir_flush(rcvid, &tot, &blen) != FS_OK)
      return tot ? (int)tot : FS_ERR_INVAL;
    *off = (staged_off >= limit) ? ei->size : (uint)staged_off;
  } else if(tot == 0){
    *off = (cur >= limit) ? ei->size : (uint)cur;
  }
  return (int)tot;
}

static int
ext2_op_read(void *ctx, uint64 rcvid, uint64 inum,
             uint *off_io, uint *tot_io, uint n)
{
  (void)ctx;
  struct ext2_inode *ei = ei_find_pinned(inum);
  if(ei == 0)
    return FS_ERR_BADF;
  if(ei->type == T_DIR)
    return FS_ERR_ISDIR;

  uint tot = *tot_io;
  uint off = *off_io;
  if(tot >= n || off >= ei->size)
    return (int)tot;
  uint rem = n - tot;
  if(rem > ei->size - off)
    rem = ei->size - off;
  uint end_tot = tot + rem;

  while(tot < end_tot){
    uint bn = off / ext2fs.block_size;
    uint bno = 0;
    int brc = ext2_bmap_try(ei, bn, &bno);
    if(brc != FS_OK){
      *off_io = off;
      *tot_io = tot;
      return brc;
    }
    uint m = ext2_min(end_tot - tot, ext2fs.block_size - (off % ext2fs.block_size));
    int rc;
    if(bno == 0){
      rc = ipc_grant_write(rcvid, 0, tot, zero_block, m);
    } else {
      int st = 0;
      struct bbuf *bp = bcache_try_read(&bc, bno, &st);
      if(bp == 0){
        if(st > 0){
          uint end_off = off + (end_tot - tot);
          uint last_bn = (end_off - 1) / ext2fs.block_size;
          for(uint pbn = bn + 1; pbn <= last_bn && pbn < bn + BCACHE_PIPE_SLOTS; pbn++){
            uint pbno = 0;
            if(ext2_bmap_try(ei, pbn, &pbno) != FS_OK)
              break;
            if(pbno != 0)
              bcache_prefetch(&bc, pbno);
          }
          *off_io = off;
          *tot_io = tot;
          return FS_ERR_AGAIN;
        }
        return FS_ERR_IO;
      }
      rc = ipc_grant_write(rcvid, 0, tot, bp->data + (off % ext2fs.block_size), m);
      bcache_relse(&bc, bp);
    }
    if(rc != EIPC_OK)
      return FS_ERR_INVAL;
    tot += m;
    off += m;
  }

  *off_io = off;
  *tot_io = tot;
  return (int)tot;
}

static int
ext2_op_readdir(void *ctx, uint64 rcvid, uint64 inum, uint *off_io, uint n)
{
  (void)ctx;
  struct ext2_inode *ei = ei_find_pinned(inum);
  if(ei == 0)
    return FS_ERR_BADF;
  if(ei->type != T_DIR)
    return FS_ERR_NOTDIR;
  return ext2_readdir_to_grant(ei, rcvid, off_io, n);
}

static int
ext2_op_write(void *ctx, uint64 rcvid, uint64 inum, uint off, uint n)
{
  (void)ctx;
  if(ext2fs.faulted)
    return FS_ERR_ROFS;
  struct ext2_inode *ei = ei_find_pinned(inum);
  if(ei == 0)
    return FS_ERR_BADF;
  if(ei->type != T_FILE)
    return FS_ERR_ISDIR;

  if(off > ei->size || off + n < off)
    return FS_ERR_INVAL;
  if(n == 0)
    return 0;

  uchar buf[BLK_BSIZE];
  uint old_size = ei->size;
  uint tot = 0;
  int err = 0;
  int allocated = 0;

  while(tot < n){
    uint m = ext2_min(n - tot, ext2fs.block_size - (off % ext2fs.block_size));
    if(ipc_grant_read(rcvid, 0, buf, tot, m) != EIPC_OK){
      err = FS_ERR_INVAL;
      break;
    }
    int full_blk = (off % ext2fs.block_size == 0 && m == ext2fs.block_size);
    uint old_blocks = ei->nblocks;
    uint bno = 0;
    int brc = ext2_bmap_opt(ei, off / ext2fs.block_size, 1,
                            full_blk ? 0 : 1, &bno);
    if(ei->nblocks != old_blocks)
      allocated = 1;
    if(brc != FS_OK){
      err = brc;
      break;
    }
    struct bbuf *bp = full_blk
                      ? bcache_get(&bc, bno)
                      : bcache_read(&bc, bno);
    if(bp == 0){
      err = FS_ERR_IO;
      break;
    }
    memmove(bp->data + (off % ext2fs.block_size), buf, m);
    int wrc = bcache_mark_dirty(&bc, bp);
    bcache_relse(&bc, bp);
    if(wrc < 0){
      err = FS_ERR_IO;
      break;
    }
    tot += m;
    off += m;
  }

  if(tot > 0){
    if(off > ei->size)
      ei->size = off;
    if(ext2_sync_inode(ei) < 0 || ext2_commit_flush() < 0){
      ei->size = old_size;
      ext2_fail_metadata_io();
      return FS_ERR_IO;
    }
    return (int)tot;
  }
  if(allocated)
    ext2_fail_metadata_io();
  return err ? err : FS_ERR_IO;
}

static int
ext2_op_stat(void *ctx, uint64 inum, struct fs_stat_info *out)
{
  (void)ctx;
  struct ext2_inode *ei = ei_find_pinned(inum);
  if(ei == 0)
    return FS_ERR_BADF;

  out->type = ei->type;
  out->nlink = ei->nlink;
  out->size = (uint64)ei->size;
  return FS_OK;
}

static int
ext2_op_trunc(void *ctx, uint64 inum)
{
  (void)ctx;
  if(ext2fs.faulted)
    return FS_ERR_ROFS;
  struct ext2_inode *ei = ei_find_pinned(inum);
  if(ei == 0)
    return FS_ERR_BADF;
  if(ei->type != T_FILE)
    return FS_ERR_ISDIR;
  if(ext2_itrunc_blocks(ei) < 0)
    return FS_ERR_IO;
  return (ext2_commit_flush() < 0) ? FS_ERR_IO : FS_OK;
}

static void
ext2_op_forget(void *ctx, uint64 inum, uint64 nlookup)
{
  (void)ctx;
  struct ext2_inode *ei = ei_find(inum);
  if(ei != 0 && nlookup > 0){
    if(nlookup >= ei->vfs_refs)
      ei->vfs_refs = 0;
    else
      ei->vfs_refs -= nlookup;

    if(ei->vfs_refs == 0){
      if(ei->nlink == 0 && !ext2fs.faulted){
        ext2_reclaim_inode(ei);
        (void)ext2_commit_flush();
      }
      ei_free_slot(ei);
    }
  }
}

static const struct fs_ops ext2_ops = {
  .teardown = ext2_op_teardown,
  .mount    = ext2_op_mount,
  .unmount  = ext2_op_unmount,
  .fsck     = ext2_op_fsck,
  .lookup   = ext2_op_lookup,
  .create   = ext2_op_create,
  .mknod    = 0,
  .unlink   = ext2_op_unlink,
  .link     = ext2_op_link,
  .read     = ext2_op_read,
  .readdir  = ext2_op_readdir,
  .write    = ext2_op_write,
  .stat     = ext2_op_stat,
  .trunc    = ext2_op_trunc,
  .forget   = ext2_op_forget,
};

int
main(void)
{
  int recv_cap = ipc_cap_find(CAP_NAME_SELF);
  blk_cap = ipc_cap_find(CAP_NAME_BLKD);
  if(recv_cap < 0 || blk_cap < 0)
    exit(1);

  if(fs_server_init(&fs_srv, recv_cap, blk_cap, &ext2_ops, 0) < 0)
    exit(1);
  fs_server_run(&fs_srv);
  exit(0);
}

// SPDX-License-Identifier: BSD-2-Clause
//
// ext2 filesystem backend.
// Owns its private ext2_inode pool (mode, nlink, size, nblocks, 12 direct +
// single indirect + double indirect block pointers) with zero VFS reverse
// callbacks.

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "vfs.h"

#define EXT2_SUPER_OFFSET 1024
#define EXT2_SUPER_MAGIC  0xEF53
#define EXT2_ROOT_INO     2
#define EXT2_N_BLOCKS     15
#define EXT2_NAME_MAX     255

#define EXT2_S_IFMT       0xF000
#define EXT2_S_IFREG      0x8000
#define EXT2_S_IFDIR      0x4000

#define EXT2_FT_REG_FILE  1
#define EXT2_FT_DIR       2

struct ext2_super {
  uint s_inodes_count;
  uint s_blocks_count;
  uint s_r_blocks_count;
  uint s_free_blocks_count;
  uint s_free_inodes_count;
  uint s_first_data_block;
  uint s_log_block_size;
  int  s_log_frag_size;
  uint s_blocks_per_group;
  uint s_frags_per_group;
  uint s_inodes_per_group;
  uint s_mtime;
  uint s_wtime;
  ushort s_mnt_count;
  ushort s_max_mnt_count;
  ushort s_magic;
  ushort s_state;
  ushort s_errors;
  ushort s_minor_rev_level;
  uint s_lastcheck;
  uint s_checkinterval;
  uint s_creator_os;
  uint s_rev_level;
  ushort s_def_resuid;
  ushort s_def_resgid;
  uint s_first_ino;
  ushort s_inode_size;
  ushort s_block_group_nr;
} __attribute__((packed));

struct ext2_group_desc {
  uint bg_block_bitmap;
  uint bg_inode_bitmap;
  uint bg_inode_table;
  ushort bg_free_blocks_count;
  ushort bg_free_inodes_count;
} __attribute__((packed));

struct ext2_dinode {
  ushort i_mode;
  ushort i_uid;
  uint i_size;
  uint i_atime;
  uint i_ctime;
  uint i_mtime;
  uint i_dtime;
  ushort i_gid;
  ushort i_links_count;
  uint i_blocks;
  uint i_flags;
  uint i_osd1;
  uint i_block[EXT2_N_BLOCKS];
  uint i_generation;
  uint i_file_acl;
  uint i_dir_acl;
  uint i_faddr;
  uchar i_osd2[12];
} __attribute__((packed));

struct ext2_dirent {
  uint inode;
  ushort rec_len;
  uchar name_len;
  uchar file_type;
  char name[EXT2_NAME_MAX];
} __attribute__((packed));

struct ext2_fs {
  int used;
  uint dev;
  uint block_size;
  uint inode_size;
  struct ext2_super sb;
  struct ext2_group_desc gd;
  // Serializes allocator and free paths (bitmap + in-memory free
  // counters) across CPUs. Only ever taken after vnode locks and
  // before buffer locks.
  struct sleeplock lock;
};

// ext2-private in-memory inode state attached via vp->fs_private.
struct ext2_inode {
  int used;
  ushort mode;
  short nlink;
  uint size;
  uint nblocks;              // allocated fs-block count for O(1) i_blocks
  uint addrs[NDIRECT + 2];   // 12 direct + single indirect + double indirect
};

static struct ext2_fs ext2fs;
static struct {
  struct spinlock lock;
  struct ext2_inode inodes[NINODE];
} ext2_itable;

static struct vnode_ops ext2_vnode_ops;
static struct fs_ops ext2_fs_ops;

static inline struct ext2_inode *
ext2_priv(struct vnode *vp)
{
  return (struct ext2_inode *)vp->fs_private;
}

static struct ext2_inode *
ext2_inode_alloc(void)
{
  acquire(&ext2_itable.lock);
  for(int i = 0; i < NINODE; i++){
    if(!ext2_itable.inodes[i].used){
      memset(&ext2_itable.inodes[i], 0, sizeof(ext2_itable.inodes[i]));
      ext2_itable.inodes[i].used = 1;
      release(&ext2_itable.lock);
      return &ext2_itable.inodes[i];
    }
  }
  release(&ext2_itable.lock);
  return 0;
}

static void
ext2_inode_free(struct ext2_inode *ei)
{
  if(ei == 0)
    return;
  acquire(&ext2_itable.lock);
  memset(ei, 0, sizeof(*ei));
  release(&ext2_itable.lock);
}

static int
ext2_dirent_valid(const struct ext2_dirent *de, uint pos, uint block_size)
{
  if(de->rec_len < 8 || pos + de->rec_len > block_size)
    return 0;
  if(8 + (uint)de->name_len > de->rec_len)
    return 0;
  return 1;
}

static uint
ext2_read_u32(struct ext2_fs *fs, uint bno, uint idx)
{
  struct buf *bp;
  uint val;

  bp = bread(fs->dev, bno);
  val = ((uint *)bp->data)[idx];
  brelse(bp);
  return val;
}

static void
ext2_write_u32(struct ext2_fs *fs, uint bno, uint idx, uint val)
{
  struct buf *bp;

  bp = bread(fs->dev, bno);
  ((uint *)bp->data)[idx] = val;
  bwrite(bp);
  brelse(bp);
}

static uint
ext2_min(uint a, uint b)
{
  return a < b ? a : b;
}

static uint
ext2_block_offset(struct ext2_fs *fs, uint blockno)
{
  return blockno * fs->block_size;
}

static uint
ext2_align4(uint n)
{
  return (n + 3) & ~3;
}

static int
ext2_namelen(char *name)
{
  int len;

  for(len = 0; len < DIRSIZ && name[len]; len++)
    ;
  return len;
}

static int
ext2_nameeq(char *a, char *b, int blen)
{
  int alen = ext2_namelen(a);

  if(alen != blen)
    return 0;
  return memcmp(a, b, alen) == 0;
}

static int
ext2_read_dinode(struct ext2_fs *fs, uint inum, struct ext2_dinode *di)
{
  uint index, off;

  if(inum == 0 || inum > fs->sb.s_inodes_count)
    return -1;

  index = inum - 1;
  off = ext2_block_offset(fs, fs->gd.bg_inode_table) + index * fs->inode_size;
  return block_read_bytes(fs->dev, off, (uchar *)di, sizeof(*di)) ==
         sizeof(*di) ? 0 : -1;
}

static int
ext2_write_dinode(struct ext2_fs *fs, uint inum, struct ext2_dinode *di)
{
  uint index, off;

  if(inum == 0 || inum > fs->sb.s_inodes_count)
    return -1;

  index = inum - 1;
  off = ext2_block_offset(fs, fs->gd.bg_inode_table) + index * fs->inode_size;
  return block_write_bytes(fs->dev, off, (uchar *)di, sizeof(*di)) ==
         sizeof(*di) ? 0 : -1;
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
    return EXT2_S_IFDIR | 0755;
  return EXT2_S_IFREG | 0644;
}

static void
ext2_fill_vnode(struct vnode *vp, struct ext2_inode *ei,
                struct mount *mnt, struct ext2_dinode *di)
{
  struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_private;
  int i;

  vp->type = ext2_mode_to_type(di->i_mode);
  vp->major = 0;
  vp->minor = 0;
  ei->mode = di->i_mode;
  ei->nlink = di->i_links_count;
  ei->size = di->i_size;
  ei->nblocks = di->i_blocks / (fs->block_size / 512);
  for(i = 0; i < NDIRECT; i++)
    ei->addrs[i] = di->i_block[i];
  ei->addrs[NDIRECT] = di->i_block[12];
  ei->addrs[NDIRECT + 1] = di->i_block[13];
  vp->fs_private = ei;
  __atomic_store_n(&vp->valid, 1, __ATOMIC_RELEASE);
}

static struct vnode *
ext2_vget(struct mount *mnt, uint inum)
{
  struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_private;
  struct ext2_dinode di;
  struct ext2_inode *ei;
  struct vnode *vp;

  vp = vget(mnt, inum);
  if(vp == 0)
    return 0;

  if(__atomic_load_n(&vp->valid, __ATOMIC_ACQUIRE))
    return vp;

  vlock(vp);
  if(vp->valid){
    vunlock(vp);
    return vp;
  }

  ei = ext2_inode_alloc();
  if(ei == 0)
    goto bad;

  if(ext2_read_dinode(fs, inum, &di) < 0)
    goto bad_free;
  if(di.i_mode == 0)
    goto bad_free;
  if(!ext2_supported_mode(di.i_mode))
    goto bad_free;
  // Triple-indirect files are out of scope and refused.
  if(di.i_block[14])
    goto bad_free;

  ext2_fill_vnode(vp, ei, mnt, &di);
  vunlock(vp);
  return vp;

bad_free:
  ext2_inode_free(ei);
bad:
  vunlock(vp);
  vput(vp);
  return 0;
}

static int
ext2_sync_inode_locked(struct vnode *vp)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  struct ext2_dinode di;
  ushort perm;
  int i;

  if(ext2_read_dinode(fs, vp->inum, &di) < 0)
    return -1;

  perm = ei->mode & 0x0FFF;
  if(perm == 0)
    perm = (vp->type == T_DIR) ? 0755 : 0644;
  di.i_mode = ((vp->type == T_DIR) ? EXT2_S_IFDIR : EXT2_S_IFREG) | perm;
  di.i_size = ei->size;
  di.i_links_count = ei->nlink;
  for(i = 0; i < NDIRECT; i++)
    di.i_block[i] = ei->addrs[i];
  di.i_block[12] = ei->addrs[NDIRECT];
  di.i_block[13] = ei->addrs[NDIRECT + 1];
  di.i_blocks = ei->nblocks * (fs->block_size / 512);

  if(ext2_write_dinode(fs, vp->inum, &di) < 0)
    return -1;
  return 0;
}

static int
ext2_write_super(struct ext2_fs *fs)
{
  return block_write_bytes(fs->dev, EXT2_SUPER_OFFSET, (uchar *)&fs->sb,
                           sizeof(fs->sb)) == sizeof(fs->sb) ? 0 : -1;
}

static int
ext2_write_group(struct ext2_fs *fs)
{
  uint gd_block = fs->sb.s_first_data_block + 1;

  return block_write_bytes(fs->dev, ext2_block_offset(fs, gd_block),
                           (uchar *)&fs->gd, sizeof(fs->gd)) ==
         sizeof(fs->gd) ? 0 : -1;
}

static int
ext2_test_bit(uchar *buf, uint bit)
{
  return (buf[bit / 8] & (1 << (bit % 8))) != 0;
}

static void
ext2_set_bit(uchar *buf, uint bit)
{
  buf[bit / 8] |= 1 << (bit % 8);
}

static void
ext2_clear_bit(uchar *buf, uint bit)
{
  buf[bit / 8] &= ~(1 << (bit % 8));
}

static uint
ext2_alloc_block(struct ext2_fs *fs)
{
  struct buf *bp, *dbp;
  uchar *bitmap;
  uint i, blockno, start, nblocks;

  acquiresleep(&fs->lock);
  bp = bread(fs->dev, fs->gd.bg_block_bitmap);
  bitmap = (uchar *)bp->data;

  start = fs->sb.s_first_data_block;
  nblocks = ext2_min(fs->sb.s_blocks_per_group,
                     fs->sb.s_blocks_count - start);
  nblocks = ext2_min(nblocks, fs->block_size * 8);
  for(i = 0; i < nblocks; i++){
    if(!ext2_test_bit(bitmap, i)){
      ext2_set_bit(bitmap, i);
      blockno = start + i;
      bwrite(bp);
      brelse(bp);
      if(fs->sb.s_free_blocks_count)
        fs->sb.s_free_blocks_count--;
      if(fs->gd.bg_free_blocks_count)
        fs->gd.bg_free_blocks_count--;
      ext2_write_super(fs);
      ext2_write_group(fs);
      dbp = bread(fs->dev, blockno);
      memset(dbp->data, 0, BSIZE);
      bwrite(dbp);
      brelse(dbp);
      releasesleep(&fs->lock);
      return blockno;
    }
  }

  brelse(bp);
  releasesleep(&fs->lock);
  return 0;
}

static void
ext2_free_block(struct ext2_fs *fs, uint blockno)
{
  struct buf *bp;
  uchar *bitmap;
  uint bit;
  int freed = 0;

  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count)
    return;
  bit = blockno - fs->sb.s_first_data_block;
  if(bit >= fs->block_size * 8)
    return;
  acquiresleep(&fs->lock);
  bp = bread(fs->dev, fs->gd.bg_block_bitmap);
  bitmap = (uchar *)bp->data;
  if(ext2_test_bit(bitmap, bit)){
    ext2_clear_bit(bitmap, bit);
    bwrite(bp);
    freed = 1;
  }
  brelse(bp);
  if(freed){
    fs->sb.s_free_blocks_count++;
    fs->gd.bg_free_blocks_count++;
    ext2_write_super(fs);
    ext2_write_group(fs);
  }
  releasesleep(&fs->lock);
}

static uint
ext2_alloc_inode(struct ext2_fs *fs)
{
  struct buf *bp;
  uchar *bitmap;
  uint i, inum, first, ninodes;

  acquiresleep(&fs->lock);
  bp = bread(fs->dev, fs->gd.bg_inode_bitmap);
  bitmap = (uchar *)bp->data;

  first = fs->sb.s_first_ino;
  if(first == 0)
    first = 11;

  ninodes = ext2_min(fs->sb.s_inodes_per_group, fs->sb.s_inodes_count);
  ninodes = ext2_min(ninodes, fs->block_size * 8);
  for(i = first - 1; i < ninodes; i++){
    if(!ext2_test_bit(bitmap, i)){
      ext2_set_bit(bitmap, i);
      inum = i + 1;
      bwrite(bp);
      brelse(bp);
      if(fs->sb.s_free_inodes_count)
        fs->sb.s_free_inodes_count--;
      if(fs->gd.bg_free_inodes_count)
        fs->gd.bg_free_inodes_count--;
      ext2_write_super(fs);
      ext2_write_group(fs);
      releasesleep(&fs->lock);
      return inum;
    }
  }

  brelse(bp);
  releasesleep(&fs->lock);
  return 0;
}

static void
ext2_free_inode(struct ext2_fs *fs, uint inum)
{
  struct buf *bp;
  uchar *bitmap;
  struct ext2_dinode di;
  uint bit;
  int freed = 0;

  if(inum == 0 || inum > fs->sb.s_inodes_count)
    return;
  bit = inum - 1;
  if(bit >= fs->block_size * 8)
    return;
  acquiresleep(&fs->lock);
  bp = bread(fs->dev, fs->gd.bg_inode_bitmap);
  bitmap = (uchar *)bp->data;
  if(ext2_test_bit(bitmap, bit)){
    ext2_clear_bit(bitmap, bit);
    bwrite(bp);
    freed = 1;
  }
  brelse(bp);
  if(freed){
    fs->sb.s_free_inodes_count++;
    fs->gd.bg_free_inodes_count++;
    ext2_write_super(fs);
    ext2_write_group(fs);
  }

  memset(&di, 0, sizeof(di));
  ext2_write_dinode(fs, inum, &di);
  releasesleep(&fs->lock);
}

static uint
ext2_bmap_double_locked(struct vnode *vp, uint bn, int alloc)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  uint nind, outer_idx, inner_idx, inner, blockno;
  int new_outer = 0, new_inner = 0;

  nind = fs->block_size / sizeof(uint);
  if(bn >= nind * nind)
    return 0;
  outer_idx = bn / nind;
  inner_idx = bn % nind;

  if(ei->addrs[NDIRECT + 1] == 0){
    if(!alloc)
      return 0;
    ei->addrs[NDIRECT + 1] = ext2_alloc_block(fs);
    if(ei->addrs[NDIRECT + 1] == 0)
      return 0;
    ei->nblocks++;
    new_outer = 1;
  }

  inner = ext2_read_u32(fs, ei->addrs[NDIRECT + 1], outer_idx);
  if(inner == 0){
    if(!alloc)
      return 0;
    inner = ext2_alloc_block(fs);
    if(inner == 0){
      if(new_outer){
        ext2_free_block(fs, ei->addrs[NDIRECT + 1]);
        ei->addrs[NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
    new_inner = 1;
    ext2_write_u32(fs, ei->addrs[NDIRECT + 1], outer_idx, inner);
  }

  blockno = ext2_read_u32(fs, inner, inner_idx);
  if(blockno == 0 && alloc){
    blockno = ext2_alloc_block(fs);
    if(blockno == 0){
      if(new_inner){
        ext2_write_u32(fs, ei->addrs[NDIRECT + 1], outer_idx, 0);
        ext2_free_block(fs, inner);
        ei->nblocks--;
      }
      if(new_outer){
        ext2_free_block(fs, ei->addrs[NDIRECT + 1]);
        ei->addrs[NDIRECT + 1] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
    ext2_write_u32(fs, inner, inner_idx, blockno);
  }
  return blockno;
}

static uint
ext2_bmap_locked(struct vnode *vp, uint bn, int alloc)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  uint blockno;
  int new_ind = 0;

  if(bn < NDIRECT){
    if(ei->addrs[bn] == 0 && alloc){
      ei->addrs[bn] = ext2_alloc_block(fs);
      if(ei->addrs[bn])
        ei->nblocks++;
    }
    return ei->addrs[bn];
  }

  bn -= NDIRECT;
  if(bn >= fs->block_size / sizeof(uint))
    return ext2_bmap_double_locked(vp, bn - fs->block_size / sizeof(uint), alloc);

  if(ei->addrs[NDIRECT] == 0){
    if(!alloc)
      return 0;
    ei->addrs[NDIRECT] = ext2_alloc_block(fs);
    if(ei->addrs[NDIRECT] == 0)
      return 0;
    ei->nblocks++;
    new_ind = 1;
  }

  blockno = ext2_read_u32(fs, ei->addrs[NDIRECT], bn);
  if(blockno == 0 && alloc){
    blockno = ext2_alloc_block(fs);
    if(blockno == 0){
      if(new_ind){
        ext2_free_block(fs, ei->addrs[NDIRECT]);
        ei->addrs[NDIRECT] = 0;
        ei->nblocks--;
      }
      return 0;
    }
    ei->nblocks++;
    ext2_write_u32(fs, ei->addrs[NDIRECT], bn, blockno);
  }

  return blockno;
}

static int
ext2_find_dirent_locked(struct vnode *dp, char *name, struct ext2_dirent *out,
                        uint *entry_off)
{
  struct ext2_fs *fs = (struct ext2_fs *)dp->mnt->fs_private;
  struct ext2_inode *dei = ext2_priv(dp);
  uchar buf[BSIZE];
  struct ext2_dirent *de;
  uint off, bno, pos;
  uint alias_off = 0;
  int has_alias = 0;
  int qlen = ext2_namelen(name);

  if(dp->type != T_DIR)
    return -1;

  for(off = 0; off < dei->size; off += fs->block_size){
    bno = ext2_bmap_locked(dp, off / fs->block_size, 0);
    if(bno == 0)
      continue;
    if(block_read_bytes(fs->dev, ext2_block_offset(fs, bno),
                        buf, fs->block_size) != fs->block_size)
      return -1;
    for(pos = 0; pos < fs->block_size; ){
      de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, fs->block_size))
        break;
      if(de->inode != 0){
        if(de->name_len <= DIRSIZ){
          if(ext2_nameeq(name, de->name, de->name_len)){
            if(out){
              memset(out, 0, sizeof(*out));
              memmove(out, de, ext2_min(de->rec_len, sizeof(*out)));
            }
            if(entry_off)
              *entry_off = ext2_block_offset(fs, bno) + pos;
            return 0;
          }
        } else if(!has_alias && qlen == DIRSIZ &&
                  memcmp(name, de->name, DIRSIZ) == 0){
          has_alias = 1;
          alias_off = ext2_block_offset(fs, bno) + pos;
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
ext2_remove_dirent(struct ext2_fs *fs, uint entry_off)
{
  struct ext2_dirent de;

  if(block_read_bytes(fs->dev, entry_off, (uchar *)&de, 8) < 0)
    return -1;
  de.inode = 0;
  return block_write_bytes(fs->dev, entry_off, (uchar *)&de, 8) == 8 ? 0 : -1;
}

static int
ext2_is_dir_empty_locked(struct vnode *vp)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  uchar buf[BSIZE];
  struct ext2_dirent *de;
  uint off, bno, pos;

  for(off = 0; off < ei->size; off += fs->block_size){
    bno = ext2_bmap_locked(vp, off / fs->block_size, 0);
    if(bno == 0)
      continue;
    if(block_read_bytes(fs->dev, ext2_block_offset(fs, bno),
                        buf, fs->block_size) < 0)
      return 0;
    for(pos = 0; pos < fs->block_size; ){
      de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, fs->block_size))
        break;
      if(de->inode != 0 &&
         !ext2_nameeq(".", de->name, de->name_len) &&
         !ext2_nameeq("..", de->name, de->name_len))
        return 0;
      pos += de->rec_len;
    }
  }

  return 1;
}

static int
ext2_dir_add_locked(struct vnode *dp, char *name, uint inum, uchar file_type)
{
  struct ext2_fs *fs = (struct ext2_fs *)dp->mnt->fs_private;
  struct ext2_inode *dei = ext2_priv(dp);
  struct buf *bp;
  struct ext2_dirent *de, *newde;
  uint off, bno, pos, namelen, need, actual;
  int bad;

  namelen = ext2_namelen(name);
  if(namelen == 0 || namelen > EXT2_NAME_MAX)
    return -1;
  need = ext2_align4(8 + namelen);

  for(off = 0; off < dei->size; off += fs->block_size){
    bno = ext2_bmap_locked(dp, off / fs->block_size, 0);
    if(bno == 0)
      continue;
    bp = bread(fs->dev, bno);
    bad = 0;
    for(pos = 0; pos < fs->block_size; ){
      de = (struct ext2_dirent *)(bp->data + pos);
      if(de->rec_len < 8 || pos + de->rec_len > fs->block_size){
        bad = 1;
        break;
      }
      actual = ext2_align4(8 + de->name_len);
      if(actual > de->rec_len){
        bad = 1;
        break;
      }
      if(de->inode == 0 && de->rec_len >= need){
        de->inode = inum;
        de->name_len = namelen;
        de->file_type = file_type;
        memmove(de->name, name, namelen);
        bwrite(bp);
        brelse(bp);
        return 0;
      }
      if(de->rec_len >= actual + need){
        newde = (struct ext2_dirent *)(bp->data + pos + actual);
        newde->inode = inum;
        newde->rec_len = de->rec_len - actual;
        newde->name_len = namelen;
        newde->file_type = file_type;
        memmove(newde->name, name, namelen);
        de->rec_len = actual;
        bwrite(bp);
        brelse(bp);
        return 0;
      }
      pos += de->rec_len;
    }
    brelse(bp);
    if(bad)
      return -1;
  }

  bno = ext2_bmap_locked(dp, dei->size / fs->block_size, 1);
  if(bno == 0)
    return -1;
  bp = bread(fs->dev, bno);
  memset(bp->data, 0, BSIZE);
  de = (struct ext2_dirent *)bp->data;
  de->inode = inum;
  de->rec_len = fs->block_size;
  de->name_len = namelen;
  de->file_type = file_type;
  memmove(de->name, name, namelen);
  bwrite(bp);
  brelse(bp);
  dei->size += fs->block_size;
  if(ext2_sync_inode_locked(dp) < 0)
    return -1;
  return 0;
}

static int
ext2_init_dir(struct ext2_fs *fs, uint inum, uint parent, uint bno)
{
  struct buf *bp;
  struct ext2_dirent *de;
  uint dotlen;

  bp = bread(fs->dev, bno);
  memset(bp->data, 0, BSIZE);

  dotlen = ext2_align4(8 + 1);
  de = (struct ext2_dirent *)bp->data;
  de->inode = inum;
  de->rec_len = dotlen;
  de->name_len = 1;
  de->file_type = EXT2_FT_DIR;
  memmove(de->name, ".", 1);

  de = (struct ext2_dirent *)(bp->data + dotlen);
  de->inode = parent;
  de->rec_len = fs->block_size - dotlen;
  de->name_len = 2;
  de->file_type = EXT2_FT_DIR;
  memmove(de->name, "..", 2);

  bwrite(bp);
  brelse(bp);
  return 0;
}

static void
ext2_free_indirect(struct ext2_fs *fs, uint ind_bno)
{
  struct buf *bp;
  uint batch[32];
  uint nind = fs->block_size / sizeof(uint);
  uint i, j, cnt;

  for(i = 0; i < nind; ){
    bp = bread(fs->dev, ind_bno);
    cnt = 0;
    while(i < nind && cnt < NELEM(batch)){
      uint b = ((uint *)bp->data)[i++];
      if(b)
        batch[cnt++] = b;
    }
    brelse(bp);
    for(j = 0; j < cnt; j++)
      ext2_free_block(fs, batch[j]);
  }
  ext2_free_block(fs, ind_bno);
}

static void
ext2_free_double_indirect(struct ext2_fs *fs, uint outer_bno)
{
  struct buf *bp;
  uint batch[32];
  uint nind = fs->block_size / sizeof(uint);
  uint i, j, cnt;

  for(i = 0; i < nind; ){
    bp = bread(fs->dev, outer_bno);
    cnt = 0;
    while(i < nind && cnt < NELEM(batch)){
      uint b = ((uint *)bp->data)[i++];
      if(b)
        batch[cnt++] = b;
    }
    brelse(bp);
    for(j = 0; j < cnt; j++)
      ext2_free_indirect(fs, batch[j]);
  }
  ext2_free_block(fs, outer_bno);
}

static void
ext2_itrunc_blocks_locked(struct vnode *vp)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  int i;

  for(i = 0; i < NDIRECT; i++){
    if(ei->addrs[i]){
      ext2_free_block(fs, ei->addrs[i]);
      ei->addrs[i] = 0;
    }
  }

  if(ei->addrs[NDIRECT]){
    ext2_free_indirect(fs, ei->addrs[NDIRECT]);
    ei->addrs[NDIRECT] = 0;
  }

  if(ei->addrs[NDIRECT + 1]){
    ext2_free_double_indirect(fs, ei->addrs[NDIRECT + 1]);
    ei->addrs[NDIRECT + 1] = 0;
  }

  ei->nblocks = 0;
  ei->size = 0;
  ext2_sync_inode_locked(vp);
}

static int
ext2_readdir_locked(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei = ext2_priv(vp);
  struct dirent xde;
  uchar buf[BSIZE];
  struct ext2_dirent *de;
  uint cur, tot = 0, blk, bno, pos;

  if(n < sizeof(xde))
    return 0;

  cur = *off;
  while(cur < ei->size && tot + sizeof(xde) <= n){
    blk = cur / fs->block_size;
    pos = cur % fs->block_size;
    bno = ext2_bmap_locked(vp, blk, 0);
    if(bno == 0){
      cur = (blk + 1) * fs->block_size;
      *off = cur;
      continue;
    }
    if(block_read_bytes(fs->dev, ext2_block_offset(fs, bno),
                        buf, fs->block_size) < 0)
      return tot ? (int)tot : -1;
    while(pos < fs->block_size && tot + sizeof(xde) <= n){
      de = (struct ext2_dirent *)(buf + pos);
      if(!ext2_dirent_valid(de, pos, fs->block_size)){
        cur = (blk + 1) * fs->block_size;
        *off = cur;
        break;
      }
      pos += de->rec_len;
      cur = blk * fs->block_size + pos;
      if(de->inode == 0){
        *off = cur;
        continue;
      }
      memset(&xde, 0, sizeof(xde));
      xde.inum = (ushort)de->inode;
      if(xde.inum == 0)
        xde.inum = 1;
      memmove(xde.name, de->name, ext2_min(de->name_len, DIRSIZ));
      if(either_copyout(user_dst, dst + tot, (char *)&xde, sizeof(xde)) < 0)
        return tot ? (int)tot : -1;
      tot += sizeof(xde);
      *off = cur;
    }
  }
  return tot;
}

// ---- vnode_ops implementations (all called UNLOCKED) ----

static struct vnode *
ext2_lookup(struct vnode *dp, char *name)
{
  struct ext2_dirent de;
  int found;

  vlock(dp);
  found = ext2_find_dirent_locked(dp, name, &de, 0);
  vunlock(dp);
  if(found < 0)
    return 0;
  return ext2_vget(dp->mnt, de.inode);
}

static struct vnode *
ext2_create(struct vnode *dp, char *name, short type, short major, short minor,
            int open_existing)
{
  struct ext2_fs *fs = (struct ext2_fs *)dp->mnt->fs_private;
  struct ext2_dirent de;
  struct ext2_dinode di;
  struct vnode *vp;
  uint inum, bno = 0;

  (void)major;
  (void)minor;

  vlock(dp);
  if(dp->type != T_DIR || ext2_priv(dp)->nlink < 1){
    vunlock(dp);
    return 0;
  }

  if(ext2_find_dirent_locked(dp, name, &de, 0) == 0){
    vunlock(dp);
    vp = ext2_vget(dp->mnt, de.inode);
    if(vp == 0)
      return 0;
    if(open_existing && type == T_FILE && vp->type == T_FILE)
      return vp;
    vput(vp);
    return 0;
  }

  if(type != T_FILE && type != T_DIR){
    vunlock(dp);
    return 0;
  }

  inum = ext2_alloc_inode(fs);
  if(inum == 0){
    vunlock(dp);
    return 0;
  }

  memset(&di, 0, sizeof(di));
  di.i_mode = ext2_type_to_mode(type);
  di.i_links_count = type == T_DIR ? 2 : 1;

  if(type == T_DIR){
    bno = ext2_alloc_block(fs);
    if(bno == 0){
      ext2_free_inode(fs, inum);
      vunlock(dp);
      return 0;
    }
    if(ext2_init_dir(fs, inum, dp->inum, bno) < 0){
      ext2_free_block(fs, bno);
      ext2_free_inode(fs, inum);
      vunlock(dp);
      return 0;
    }
    di.i_size = fs->block_size;
    di.i_blocks = fs->block_size / 512;
    di.i_block[0] = bno;
  }

  if(ext2_write_dinode(fs, inum, &di) < 0){
    if(type == T_DIR)
      ext2_free_block(fs, bno);
    ext2_free_inode(fs, inum);
    vunlock(dp);
    return 0;
  }

  if(ext2_dir_add_locked(dp, name, inum,
                         type == T_DIR ? EXT2_FT_DIR : EXT2_FT_REG_FILE) < 0){
    if(type == T_DIR)
      ext2_free_block(fs, bno);
    ext2_free_inode(fs, inum);
    vunlock(dp);
    return 0;
  }

  if(type == T_DIR){
    ext2_priv(dp)->nlink++;
    if(ext2_sync_inode_locked(dp) < 0){
      ext2_priv(dp)->nlink--;
      uint entry_off;
      if(ext2_find_dirent_locked(dp, name, 0, &entry_off) == 0)
        ext2_remove_dirent(fs, entry_off);
      ext2_free_block(fs, bno);
      ext2_free_inode(fs, inum);
      vunlock(dp);
      return 0;
    }
  }

  vp = ext2_vget(dp->mnt, inum);
  if(vp == 0){
    uint entry_off;
    if(ext2_find_dirent_locked(dp, name, 0, &entry_off) == 0)
      ext2_remove_dirent(fs, entry_off);
    if(type == T_DIR){
      ext2_priv(dp)->nlink--;
      ext2_sync_inode_locked(dp);
      ext2_free_block(fs, bno);
    }
    ext2_free_inode(fs, inum);
    vunlock(dp);
    return 0;
  }
  vunlock(dp);
  return vp;
}

static int
ext2_unlink(struct vnode *dp, char *name)
{
  struct ext2_fs *fs = (struct ext2_fs *)dp->mnt->fs_private;
  struct ext2_dirent de;
  struct vnode *vp;
  uint entry_off;

  vlock(dp);
  if(ext2_find_dirent_locked(dp, name, &de, &entry_off) < 0){
    vunlock(dp);
    return -1;
  }
  if(de.inode == dp->inum){
    vunlock(dp);
    return -1;
  }

  vp = ext2_vget(dp->mnt, de.inode);
  if(vp == 0){
    vunlock(dp);
    return -1;
  }

  vlock(vp);
  if(vp->type == T_DIR && !ext2_is_dir_empty_locked(vp)){
    vunlock(vp);
    vunlock(dp);
    vput(vp);
    return -1;
  }

  if(ext2_remove_dirent(fs, entry_off) < 0){
    vunlock(vp);
    vunlock(dp);
    vput(vp);
    return -1;
  }

  if(vp->type == T_DIR){
    ext2_priv(dp)->nlink--;
    if(ext2_sync_inode_locked(dp) < 0){
      ext2_priv(dp)->nlink++;
      vunlock(vp);
      vunlock(dp);
      vput(vp);
      return -1;
    }
    ext2_priv(vp)->nlink = 0;
  } else if(ext2_priv(vp)->nlink > 0){
    ext2_priv(vp)->nlink--;
  }

  if(ext2_sync_inode_locked(vp) < 0){
    vunlock(vp);
    vunlock(dp);
    vput(vp);
    return -1;
  }
  vunlock(vp);
  vunlock(dp);
  vput(vp);
  return 0;
}

static int
ext2_link(struct vnode *ip, struct vnode *dp, char *name)
{
  vlock(ip);
  if(ip->type != T_FILE || ext2_priv(ip)->nlink < 1){
    vunlock(ip);
    return -1;
  }
  ext2_priv(ip)->nlink++;
  if(ext2_sync_inode_locked(ip) < 0){
    ext2_priv(ip)->nlink--;
    vunlock(ip);
    return -1;
  }
  vunlock(ip);

  vlock(dp);
  if(dp->dev != ip->dev || dp->type != T_DIR || ext2_priv(dp)->nlink < 1 ||
     ext2_find_dirent_locked(dp, name, 0, 0) == 0 ||
     ext2_dir_add_locked(dp, name, ip->inum, EXT2_FT_REG_FILE) < 0){
    vunlock(dp);
    vlock(ip);
    ext2_priv(ip)->nlink--;
    ext2_sync_inode_locked(ip);
    vunlock(ip);
    return -1;
  }
  vunlock(dp);
  return 0;
}

static int
ext2_readdir(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n)
{
  int r;

  vlock(vp);
  r = ext2_readdir_locked(vp, user_dst, dst, off, n);
  vunlock(vp);
  return r;
}

static int
ext2_read(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei;
  uchar buf[BSIZE];
  uint tot, m, bno;

  vlock(vp);
  if(vp->type == T_DIR){
    uint cur = off;
    int r = ext2_readdir_locked(vp, user_dst, dst, &cur, n);
    vunlock(vp);
    return r;
  }

  ei = ext2_priv(vp);
  if(off > ei->size || off + n < off){
    vunlock(vp);
    return 0;
  }
  if(off + n > ei->size)
    n = ei->size - off;

  for(tot = 0; tot < n; tot += m, off += m, dst += m){
    bno = ext2_bmap_locked(vp, off / fs->block_size, 0);
    m = ext2_min(n - tot, fs->block_size - off % fs->block_size);
    if(bno == 0){
      memset(buf, 0, fs->block_size);
    } else if(block_read_bytes(fs->dev, ext2_block_offset(fs, bno),
                               buf, fs->block_size) < 0){
      vunlock(vp);
      return -1;
    }
    if(either_copyout(user_dst, dst, buf + off % fs->block_size, m) < 0){
      vunlock(vp);
      return -1;
    }
  }

  vunlock(vp);
  return tot;
}

static int
ext2_write(struct vnode *vp, int user_src, uint64 src, uint off, uint n)
{
  struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
  struct ext2_inode *ei;
  uchar buf[BSIZE];
  struct buf *bp;
  uint tot, m, bno;
  int err = 0;

  vlock(vp);
  ei = ext2_priv(vp);
  if(vp->type != T_FILE || off > ei->size || off + n < off){
    vunlock(vp);
    return -1;
  }

  for(tot = 0; tot < n; tot += m, off += m, src += m){
    m = ext2_min(n - tot, fs->block_size - off % fs->block_size);
    if(either_copyin(buf, user_src, src, m) < 0){
      err = 1;
      break;
    }
    bno = ext2_bmap_locked(vp, off / fs->block_size, 1);
    if(bno == 0)
      break;
    bp = bread(fs->dev, bno);
    memmove(bp->data + off % fs->block_size, buf, m);
    bwrite(bp);
    brelse(bp);
  }

  if(off > ei->size)
    ei->size = off;
  if(tot > 0 || !err){
    if(ext2_sync_inode_locked(vp) < 0){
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
ext2_stat(struct vnode *vp, struct stat *st)
{
  struct ext2_inode *ei;

  vlock(vp);
  ei = ext2_priv(vp);
  st->dev = vp->dev;
  st->ino = vp->inum;
  st->type = vp->type;
  st->nlink = ei->nlink;
  st->size = ei->size;
  vunlock(vp);
}

// Pure content truncation (O_TRUNC). Never frees the on-disk inode itself.
static void
ext2_trunc(struct vnode *vp)
{
  vlock(vp);
  ext2_itrunc_blocks_locked(vp);
  vunlock(vp);
}

// Called by vput() when vp->ref drops to 0 on an unhashed vnode.
static void
ext2_evict(struct vnode *vp)
{
  struct ext2_inode *ei = ext2_priv(vp);
  if(ei == 0)
    return;

  if(ei->nlink == 0){
    struct ext2_fs *fs = (struct ext2_fs *)vp->mnt->fs_private;
    vlock(vp);
    ext2_itrunc_blocks_locked(vp);
    ext2_free_inode(fs, vp->inum);
    vunlock(vp);
  }

  vp->fs_private = 0;
  ext2_inode_free(ei);
}

static int
ext2_validate_super(const struct ext2_super *sb, uint *block_size_out,
                    uint *inode_size_out)
{
  uint block_size, inode_size;

  if(sb->s_magic != EXT2_SUPER_MAGIC)
    return -1;
  if(sb->s_log_block_size > 2)
    return -1;
  block_size = 1024U << sb->s_log_block_size;
  if(block_size != BSIZE)
    return -1;
  if(sb->s_blocks_count <= sb->s_first_data_block ||
     sb->s_blocks_count > EXT2SIZE)
    return -1;
  if(sb->s_blocks_per_group == 0 || sb->s_inodes_per_group == 0 ||
     sb->s_inodes_count == 0)
    return -1;
  if(sb->s_blocks_count - sb->s_first_data_block > sb->s_blocks_per_group ||
     sb->s_inodes_count > sb->s_inodes_per_group)
    return -1;
  if(sb->s_blocks_per_group > block_size * 8 ||
     sb->s_inodes_per_group > block_size * 8)
    return -1;

  inode_size = sb->s_inode_size;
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
  uint64 itbl_bytes, itbl_blocks;

  if(gd->bg_block_bitmap < sb->s_first_data_block ||
     gd->bg_block_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_bitmap < sb->s_first_data_block ||
     gd->bg_inode_bitmap >= sb->s_blocks_count)
    return -1;
  if(gd->bg_inode_table < sb->s_first_data_block ||
     gd->bg_inode_table >= sb->s_blocks_count)
    return -1;
  itbl_bytes = (uint64)sb->s_inodes_count * inode_size;
  itbl_blocks = (itbl_bytes + block_size - 1) / block_size;
  if((uint64)gd->bg_inode_table + itbl_blocks > sb->s_blocks_count)
    return -1;
  return 0;
}

static int
ext2_mount(struct mount *mnt)
{
  struct ext2_super sb;
  struct ext2_group_desc gd;
  uint block_size, inode_size, gd_block;

  if(ext2fs.used)
    return -1;

  if(block_read_bytes(mnt->dev, EXT2_SUPER_OFFSET, (uchar *)&sb,
                      sizeof(sb)) != sizeof(sb))
    return -1;
  if(ext2_validate_super(&sb, &block_size, &inode_size) < 0)
    return -1;

  gd_block = sb.s_first_data_block + 1;
  if(gd_block >= sb.s_blocks_count)
    return -1;
  if(block_read_bytes(mnt->dev, gd_block * block_size, (uchar *)&gd,
                      sizeof(gd)) != sizeof(gd))
    return -1;
  if(ext2_validate_group(&sb, &gd, block_size, inode_size) < 0)
    return -1;

  initlock(&ext2_itable.lock, "ext2_itable");
  memset(ext2_itable.inodes, 0, sizeof(ext2_itable.inodes));

  memset(&ext2fs, 0, sizeof(ext2fs));
  ext2fs.used = 1;
  ext2fs.dev = mnt->dev;
  ext2fs.block_size = block_size;
  ext2fs.inode_size = inode_size;
  ext2fs.sb = sb;
  ext2fs.gd = gd;
  initsleeplock(&ext2fs.lock, "ext2fs");

  mnt->vops = &ext2_vnode_ops;
  mnt->fs_private = &ext2fs;
  mnt->root = ext2_vget(mnt, EXT2_ROOT_INO);
  if(mnt->root == 0){
    memset(&ext2fs, 0, sizeof(ext2fs));
    mnt->fs_private = 0;
    mnt->vops = 0;
    return -1;
  }

  return 0;
}

static void
ext2_unmount(struct mount *mnt)
{
  memset(&ext2fs, 0, sizeof(ext2fs));
  memset(ext2_itable.inodes, 0, sizeof(ext2_itable.inodes));
  mnt->fs_private = 0;
  mnt->vops = 0;
}

static struct vnode_ops ext2_vnode_ops = {
  .read    = ext2_read,
  .readdir = ext2_readdir,
  .write   = ext2_write,
  .stat    = ext2_stat,
  .trunc   = ext2_trunc,
  .lookup  = ext2_lookup,
  .create  = ext2_create,
  .unlink  = ext2_unlink,
  .link    = ext2_link,
  .evict   = ext2_evict,
};

static struct fs_ops ext2_fs_ops = {
  .mount   = ext2_mount,
  .unmount = ext2_unmount,
};

struct fs_ops *
ext2_get_fs_ops(void)
{
  return &ext2_fs_ops;
}

// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space xv6fs filesystem daemon (xv6fsd).
//
// Architecture & invariants:
//   - Single-threaded IPC server implementing kernel/fs_abi.h (FS_OP_*).
//   - Owns its private LRU block cache (bcache.c, statically allocated) and
//     physical redo-log engine (xv6fs_log.c).
//   - Talks strictly downward in the service DAG:
//       * virtio_diskd via blk_cap (badge = BLK_VOL_XV6 partition isolation)
//     Never holds CAP_NAME_VFSD, console capabilities, or calls ulib printf/write.
//   - Exact nlookup reference counting (vfs_refs) preserves unlink-while-open
//     and orphan reclamation semantics across concurrent VFS callers.
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fs.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "user/srv/fs_server.h"
#include "user/lib/bcache.h"
#include "user/srv/xv6fs_log.h"

#define min_u(a, b) ((a) < (b) ? (a) : (b))

struct xv6_inode {
  int    used;
  int    valid;
  uint   inum;
  uint64 vfs_refs;
  short  type;
  short  major;
  short  minor;
  short  nlink;
  uint   size;
  uint   addrs[NDIRECT + 1];
};

static int blk_cap = -1;

static uint64 vol_blocks;
static struct superblock sb;

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct xv6_log xlog;
static struct xv6_inode itable[NINODE];
static uchar io_buf[BSIZE];
static uchar readdir_batch[BSIZE];
static struct fs_server fs_srv;

// ---- Name & node helpers ----

static void
xv6_fill_node(const struct xv6_inode *xi, struct fs_node_info *out)
{
  out->inum = xi->inum;
  out->type = xi->type;
  out->major = xi->major;
  out->minor = xi->minor;
}

static int
xv6_namecmp(const char *s, const char *t)
{
  for(int i = 0; i < DIRSIZ; i++){
    uchar a = (uchar)s[i];
    uchar b = (uchar)t[i];
    if(a != b)
      return (int)a - (int)b;
    if(a == 0)
      return 0;
  }
  return 0;
}

static int
xv6_encode_name(const char *raw, uint nlen, char out[DIRSIZ])
{
  if(nlen == 0 || nlen > DIRSIZ)
    return FS_ERR_INVAL;
  memset(out, 0, DIRSIZ);
  memmove(out, raw, nlen);
  return FS_OK;
}

// ---- Inode cache management ----

static struct xv6_inode *
xi_find(uint64 inum)
{
  if(inum == 0 || inum > 0xffffffffULL)
    return 0;
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && (uint64)itable[i].inum == inum)
      return &itable[i];
  }
  return 0;
}

static void
xi_invalidate_all(void)
{
  for(int i = 0; i < NINODE; i++){
    if(!itable[i].used)
      continue;
    if(itable[i].vfs_refs == 0)
      memset(&itable[i], 0, sizeof(itable[i]));
    else
      itable[i].valid = 0;
  }
}

static void xv6_ireclaim(void);
static int xv6_reclaiming;

static int
xv6_recover_pending_if_needed(void)
{
  if(!xlog.needs_recover)
    return 0;
  if(xv6_log_recover_pending(&xlog) < 0)
    return -1;
  xi_invalidate_all();
  if(!xv6_reclaiming){
    xv6_reclaiming = 1;
    xv6_ireclaim();
    xv6_reclaiming = 0;
  }
  return 0;
}

static int
xi_ensure_valid(struct xv6_inode *xi)
{
  if(xi == 0 || !xi->used)
    return -1;
  if(xv6_recover_pending_if_needed() < 0)
    return -1;
  // Unpinned slots may have been cleared/reclaimed during recovery.
  if(!xi->used)
    return -1;
  if(xi->valid)
    return 0;

  struct bbuf *bp = bcache_read(&bc, IBLOCK(xi->inum, sb));
  if(bp == 0)
    return -1;
  struct dinode *dip = (struct dinode *)bp->data + (xi->inum % IPB);
  if(dip->type == 0){
    bcache_relse(&bc, bp);
    return -1;
  }
  xi->type = dip->type;
  xi->major = dip->major;
  xi->minor = dip->minor;
  xi->nlink = dip->nlink;
  xi->size = dip->size;
  memmove(xi->addrs, dip->addrs, sizeof(xi->addrs));
  xi->valid = 1;
  bcache_relse(&bc, bp);
  return 0;
}

static int
xv6_tx_end(void)
{
  if(xv6_log_end(&xlog) < 0){
    xi_invalidate_all();
    return -1;
  }
  return 0;
}

static int
xi_find_pinned(uint64 inum, struct xv6_inode **out)
{
  struct xv6_inode *xi = xi_find(inum);
  if(xi == 0 || xi->vfs_refs == 0)
    return FS_ERR_BADF;
  if(xi_ensure_valid(xi) < 0)
    return FS_ERR_IO;
  *out = xi;
  return FS_OK;
}

static struct xv6_inode *
xi_alloc_slot(void)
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
xi_free_slot(struct xv6_inode *xi)
{
  if(xi == 0)
    return;
  memset(xi, 0, sizeof(*xi));
}

static void
xi_release_temp(struct xv6_inode *xi)
{
  if(xi != 0 && xi->vfs_refs == 0)
    xi_free_slot(xi);
}

static int
xi_load(uint inum, int pin, struct xv6_inode **out)
{
  if(inum == 0 || inum >= sb.ninodes)
    return FS_ERR_IO;
  if(xv6_recover_pending_if_needed() < 0)
    return FS_ERR_IO;

  struct xv6_inode *xi = xi_find(inum);
  if(xi != 0){
    if(xi_ensure_valid(xi) < 0)
      return FS_ERR_IO;
    if(pin)
      xi->vfs_refs++;
    *out = xi;
    return FS_OK;
  }

  xi = xi_alloc_slot();
  if(xi == 0)
    return FS_ERR_NOMEM;

  struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
  if(bp == 0){
    xi_free_slot(xi);
    return FS_ERR_IO;
  }

  struct dinode *dip = (struct dinode *)bp->data + (inum % IPB);
  if(dip->type == 0){
    bcache_relse(&bc, bp);
    xi_free_slot(xi);
    return FS_ERR_IO;
  }

  xi->inum = inum;
  xi->valid = 1;
  xi->vfs_refs = pin ? 1 : 0;
  xi->type = dip->type;
  xi->major = dip->major;
  xi->minor = dip->minor;
  xi->nlink = dip->nlink;
  xi->size = dip->size;
  memmove(xi->addrs, dip->addrs, sizeof(xi->addrs));
  bcache_relse(&bc, bp);
  *out = xi;
  return FS_OK;
}

// ---- Low-level disk block & inode primitives (caller inside xv6_log_begin) ----

static int
xv6_bzero(uint bno)
{
  struct bbuf *bp = bcache_get(&bc, bno);
  if(bp == 0)
    return -1;
  memset(bp->data, 0, BSIZE);
  bp->valid = 1;
  int rc = xv6_log_write(&xlog, bp);
  bcache_relse(&bc, bp);
  return rc;
}

static int
xv6_balloc(uint *bno_out)
{
  *bno_out = 0;
  for(uint b = 0; b < sb.size; b += BPB){
    struct bbuf *bp = bcache_read(&bc, BBLOCK(b, sb));
    if(bp == 0)
      return FS_ERR_IO;
    for(uint bi = 0; bi < BPB && b + bi < sb.size; bi++){
      uchar m = (uchar)(1U << (bi % 8));
      if((bp->data[bi / 8] & m) == 0){
        bp->data[bi / 8] |= m;
        int rc = xv6_log_write(&xlog, bp);
        bcache_relse(&bc, bp);
        if(rc < 0)
          return FS_ERR_IO;
        if(xv6_bzero(b + bi) < 0)
          return FS_ERR_IO;
        *bno_out = b + bi;
        return FS_OK;
      }
    }
    bcache_relse(&bc, bp);
  }
  return FS_ERR_NOSPC;
}

static int
xv6_bfree(uint b)
{
  if(b == 0 || b >= sb.size)
    return -1;
  struct bbuf *bp = bcache_read(&bc, BBLOCK(b, sb));
  if(bp == 0)
    return -1;
  uint bi = b % BPB;
  uchar m = (uchar)(1U << (bi % 8));
  if((bp->data[bi / 8] & m) == 0){
    bcache_relse(&bc, bp);
    return -1;
  }
  bp->data[bi / 8] &= (uchar)~m;
  int rc = xv6_log_write(&xlog, bp);
  bcache_relse(&bc, bp);
  return rc;
}

static int
xv6_iupdate(const struct xv6_inode *xi)
{
  struct bbuf *bp = bcache_read(&bc, IBLOCK(xi->inum, sb));
  if(bp == 0)
    return -1;
  struct dinode *dip = (struct dinode *)bp->data + (xi->inum % IPB);
  dip->type = xi->type;
  dip->major = xi->major;
  dip->minor = xi->minor;
  dip->nlink = xi->nlink;
  dip->size = xi->size;
  memmove(dip->addrs, xi->addrs, sizeof(dip->addrs));
  int rc = xv6_log_write(&xlog, bp);
  bcache_relse(&bc, bp);
  return rc;
}

static int
xv6_bmap(struct xv6_inode *xi, uint bn, int alloc, uint *addr_out)
{
  uint addr;
  *addr_out = 0;

  if(bn < NDIRECT){
    if((addr = xi->addrs[bn]) == 0){
      if(!alloc)
        return FS_OK;
      int arc = xv6_balloc(&addr);
      if(arc != FS_OK)
        return arc;
      xi->addrs[bn] = addr;
    }
    *addr_out = addr;
    return FS_OK;
  }
  bn -= NDIRECT;

  if(bn < NINDIRECT){
    if((addr = xi->addrs[NDIRECT]) == 0){
      if(!alloc)
        return FS_OK;
      int arc = xv6_balloc(&addr);
      if(arc != FS_OK)
        return arc;
      xi->addrs[NDIRECT] = addr;
    }
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      return FS_ERR_IO;
    uint *a = (uint *)bp->data;
    if((addr = a[bn]) == 0 && alloc){
      int arc = xv6_balloc(&addr);
      if(arc != FS_OK){
        bcache_relse(&bc, bp);
        return arc;
      }
      a[bn] = addr;
      if(xv6_log_write(&xlog, bp) < 0){
        bcache_relse(&bc, bp);
        return FS_ERR_IO;
      }
    }
    bcache_relse(&bc, bp);
    *addr_out = addr;
    return FS_OK;
  }

  return alloc ? FS_ERR_INVAL : FS_OK;
}

static int
xv6_bmap_try(struct xv6_inode *xi, uint bn, uint *addr_out)
{
  *addr_out = 0;
  if(bn < NDIRECT){
    *addr_out = xi->addrs[bn];
    return FS_OK;
  }
  bn -= NDIRECT;
  if(bn < NINDIRECT){
    uint ind = xi->addrs[NDIRECT];
    if(ind == 0)
      return FS_OK;
    int st = 0;
    struct bbuf *bp = bcache_try_read(&bc, ind, &st);
    if(bp == 0)
      return (st > 0) ? FS_ERR_AGAIN : FS_ERR_IO;
    uint *a = (uint *)bp->data;
    *addr_out = a[bn];
    bcache_relse(&bc, bp);
    return FS_OK;
  }
  return FS_OK;
}

static int
xv6_itrunc_tx(struct xv6_inode *xi)
{
  for(int i = 0; i < NDIRECT; i++){
    if(xi->addrs[i]){
      if(xv6_bfree(xi->addrs[i]) < 0)
        return -1;
      xi->addrs[i] = 0;
    }
  }

  if(xi->addrs[NDIRECT]){
    struct bbuf *bp = bcache_read(&bc, xi->addrs[NDIRECT]);
    if(bp == 0)
      return -1;
    uint *a = (uint *)bp->data;
    for(uint j = 0; j < NINDIRECT; j++){
      if(a[j]){
        if(xv6_bfree(a[j]) < 0){
          bcache_relse(&bc, bp);
          return -1;
        }
      }
    }
    bcache_relse(&bc, bp);
    if(xv6_bfree(xi->addrs[NDIRECT]) < 0)
      return -1;
    xi->addrs[NDIRECT] = 0;
  }

  xi->size = 0;
  return xv6_iupdate(xi);
}

static void
xv6_reclaim_inode(struct xv6_inode *xi)
{
  if(xv6_log_begin(&xlog) < 0)
    return;
  if(xv6_itrunc_tx(xi) == 0){
    xi->type = 0;
    if(xv6_iupdate(xi) < 0)
      xlog.err = 1;
  } else {
    xlog.err = 1;
  }
  xv6_tx_end();
}

// ---- Internal kernel-style byte read/write for directories ----

static int
xv6_read_local(struct xv6_inode *xi, uchar *dst, uint off, uint n)
{
  if(off > xi->size || off + n < off)
    return 0;
  if(off + n > xi->size)
    n = xi->size - off;

  uint tot = 0;
  while(tot < n){
    uint addr = 0;
    int brc = xv6_bmap(xi, off / BSIZE, 0, &addr);
    if(brc != FS_OK)
      return brc;
    if(addr == 0)
      break;
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      return FS_ERR_IO;
    uint m = min_u(n - tot, BSIZE - (off % BSIZE));
    memmove(dst + tot, bp->data + (off % BSIZE), m);
    bcache_relse(&bc, bp);
    tot += m;
    off += m;
  }
  return (int)tot;
}

static int
xv6_write_local_tx(struct xv6_inode *xi, const uchar *src, uint off, uint n)
{
  if(off > xi->size || off + n < off)
    return FS_ERR_INVAL;
  if(off + n > MAXFILE * BSIZE)
    return FS_ERR_INVAL;

  uint tot = 0;
  int err = FS_ERR_IO;
  while(tot < n){
    uint addr = 0;
    int brc = xv6_bmap(xi, off / BSIZE, 1, &addr);
    if(brc != FS_OK){
      err = brc;
      break;
    }
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0){
      err = FS_ERR_IO;
      break;
    }
    uint m = min_u(n - tot, BSIZE - (off % BSIZE));
    memmove(bp->data + (off % BSIZE), src + tot, m);
    if(xv6_log_write(&xlog, bp) < 0){
      bcache_relse(&bc, bp);
      err = FS_ERR_IO;
      break;
    }
    bcache_relse(&bc, bp);
    tot += m;
    off += m;
  }

  if(tot != n)
    return err;
  if(off > xi->size)
    xi->size = off;
  if(xv6_iupdate(xi) < 0)
    return FS_ERR_IO;
  return (int)tot;
}

static int
xv6_dirlookup(struct xv6_inode *dp, const char name[DIRSIZ],
              uint *inum_out, uint *poff)
{
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;

  struct dirent de;
  for(uint off = 0; off < dp->size; off += sizeof(de)){
    int rr = xv6_read_local(dp, (uchar *)&de, off, sizeof(de));
    if(rr < 0)
      return rr;
    if(rr != (int)sizeof(de))
      return FS_ERR_IO;
    if(de.inum == 0)
      continue;
    if(xv6_namecmp(name, de.name) == 0){
      if(inum_out)
        *inum_out = de.inum;
      if(poff)
        *poff = off;
      return FS_OK;
    }
  }
  return FS_ERR_NOENT;
}

static int
xv6_dirlink_tx(struct xv6_inode *dp, const char name[DIRSIZ], uint inum)
{
  int lrc = xv6_dirlookup(dp, name, 0, 0);
  if(lrc == FS_OK)
    return FS_ERR_EXIST;
  if(lrc != FS_ERR_NOENT)
    return lrc;

  struct dirent de;
  uint off;
  for(off = 0; off < dp->size; off += sizeof(de)){
    int rr = xv6_read_local(dp, (uchar *)&de, off, sizeof(de));
    if(rr < 0)
      return rr;
    if(rr != (int)sizeof(de))
      return FS_ERR_IO;
    if(de.inum == 0)
      break;
  }

  memset(&de, 0, sizeof(de));
  memmove(de.name, name, DIRSIZ);
  de.inum = (ushort)inum;
  int wrc = xv6_write_local_tx(dp, (const uchar *)&de, off, sizeof(de));
  if(wrc < 0)
    return wrc;
  if(wrc != (int)sizeof(de))
    return FS_ERR_IO;
  return FS_OK;
}

static int
xv6_check_dir_empty(struct xv6_inode *dp)
{
  struct dirent de;
  for(uint off = 2 * sizeof(de); off < dp->size; off += sizeof(de)){
    int rr = xv6_read_local(dp, (uchar *)&de, off, sizeof(de));
    if(rr < 0)
      return rr;
    if(rr != (int)sizeof(de))
      return FS_ERR_IO;
    if(de.inum != 0)
      return FS_ERR_NOTEMPTY;
  }
  return FS_OK;
}

// ---- Superblock validation & orphan reclaim on mount ----

static int
ranges_overlap(uint64 a0, uint64 alen, uint64 b0, uint64 blen)
{
  return a0 < b0 + blen && b0 < a0 + alen;
}

static int
validate_superblock(const struct superblock *sbp)
{
  if(sbp->magic != FSMAGIC)
    return -1;
  if(sbp->size < 4 || sbp->size > 0x7fffffffU || sbp->size > vol_blocks)
    return -1;
  if(sbp->ninodes <= ROOTINO || sbp->ninodes > 65536U)
    return -1;
  if(sbp->nlog < 2 || sbp->logstart < 2 || sbp->logstart >= sbp->size ||
     sbp->nlog > sbp->size - sbp->logstart)
    return -1;

  uint64 ninode_blocks = ((uint64)sbp->ninodes + IPB - 1) / IPB;
  if(sbp->inodestart < 2 || sbp->inodestart >= sbp->size ||
     ninode_blocks > (uint64)sbp->size - sbp->inodestart)
    return -1;

  uint64 nbmap_blocks = ((uint64)sbp->size + BPB - 1) / BPB;
  if(sbp->bmapstart < 2 || sbp->bmapstart >= sbp->size ||
     nbmap_blocks > (uint64)sbp->size - sbp->bmapstart)
    return -1;

  if(ranges_overlap(sbp->logstart, sbp->nlog, sbp->inodestart, ninode_blocks) ||
     ranges_overlap(sbp->logstart, sbp->nlog, sbp->bmapstart, nbmap_blocks) ||
     ranges_overlap(sbp->inodestart, ninode_blocks, sbp->bmapstart, nbmap_blocks))
    return -1;

  return 0;
}

static void
xv6_ireclaim(void)
{
  for(uint inum = 1; inum < sb.ninodes; inum++){
    // Never reclaim an unlinked-while-open inode still pinned by vfsd.
    struct xv6_inode *live = xi_find(inum);
    if(live != 0 && live->vfs_refs > 0)
      continue;
    struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
    if(bp == 0)
      return;
    struct dinode *dip = (struct dinode *)bp->data + (inum % IPB);
    int orphan = (dip->type != 0 && dip->nlink == 0);
    bcache_relse(&bc, bp);
    if(orphan){
      struct xv6_inode *xi = 0;
      if(xi_load(inum, 0, &xi) == FS_OK){
        xv6_reclaim_inode(xi);
        xi_free_slot(xi);
      }
    }
  }
}

// ---- FS_OP_* backend callbacks ----

static void
xv6_op_teardown(void *ctx)
{
  (void)ctx;
  memset(itable, 0, sizeof(itable));
}

static int
xv6_op_mount(void *ctx, uint dev, uint64 vblocks, struct fs_node_info *root_out)
{
  (void)ctx;
  (void)dev;
  vol_blocks = vblocks;

  if(bcache_init(&bc, bbufs, NBUF, blk_cap) < 0)
    return FS_ERR_IO;
  fs_server_attach_bcache(&fs_srv, &bc);
  memset(itable, 0, sizeof(itable));

  struct bbuf *sbp = bcache_read(&bc, 1);
  if(sbp == 0)
    return FS_ERR_IO;
  memmove(&sb, sbp->data, sizeof(sb));
  bcache_relse(&bc, sbp);

  if(validate_superblock(&sb) < 0)
    return FS_ERR_INVAL;

  if(xv6_log_init(&xlog, &bc, &sb) < 0)
    return FS_ERR_IO;

  xv6_ireclaim();

  struct xv6_inode *root = 0;
  int rrc = xi_load(ROOTINO, 1, &root);
  if(rrc != FS_OK || root->type != T_DIR){
    if(root != 0){
      root->vfs_refs = 0;
      xi_free_slot(root);
    }
    return (rrc != FS_OK) ? rrc : FS_ERR_IO;
  }

  xv6_fill_node(root, root_out);
  return FS_OK;
}

static int
xv6_dirlookup_try(struct xv6_inode *dp, const char name[DIRSIZ], uint *inum_out)
{
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;

  for(uint off = 0; off < dp->size; ){
    uint addr = 0;
    int brc = xv6_bmap_try(dp, off / BSIZE, &addr);
    if(brc != FS_OK)
      return brc;
    if(addr == 0)
      return FS_ERR_IO;
    int st = 0;
    struct bbuf *bp = bcache_try_read(&bc, addr, &st);
    if(bp == 0)
      return (st > 0) ? FS_ERR_AGAIN : FS_ERR_IO;

    uint boff = off % BSIZE;
    uint blk_end = min_u(dp->size - (off - boff), BSIZE);
    while(boff + sizeof(struct dirent) <= blk_end){
      struct dirent *de = (struct dirent *)(bp->data + boff);
      if(de->inum != 0 && xv6_namecmp(name, de->name) == 0){
        if(inum_out)
          *inum_out = de->inum;
        bcache_relse(&bc, bp);
        return FS_OK;
      }
      boff += sizeof(struct dirent);
      off += sizeof(struct dirent);
    }
    bcache_relse(&bc, bp);
    if(boff < blk_end)
      return FS_ERR_IO;
  }
  return FS_ERR_NOENT;
}

static int
xv6_op_lookup(void *ctx, uint64 dir_inum, const char *raw_name, uint nlen,
              struct fs_node_info *out)
{
  (void)ctx;
  struct xv6_inode *dp = 0;
  int prc = xi_find_pinned(dir_inum, &dp);
  if(prc != FS_OK)
    return prc;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  if(xv6_encode_name(raw_name, nlen, name) < 0)
    return FS_ERR_INVAL;

  uint inum = 0;
  int lrc = xv6_dirlookup_try(dp, name, &inum);
  if(lrc != FS_OK)
    return lrc;

  // Ensure target inode block is resident before allocating/pinning an itable slot.
  if(xi_find(inum) == 0){
    int st = 0;
    struct bbuf *ibp = bcache_try_read(&bc, IBLOCK(inum, sb), &st);
    if(ibp == 0)
      return (st > 0) ? FS_ERR_AGAIN : FS_ERR_IO;
    bcache_relse(&bc, ibp);
  }

  struct xv6_inode *xi = 0;
  int xrc = xi_load(inum, 1, &xi);
  if(xrc != FS_OK)
    return xrc;
  xv6_fill_node(xi, out);
  return FS_OK;
}

static int
xv6_create_common(uint64 dir_inum, const char *raw_name, uint nlen,
                  short type, short major, short minor, int open_existing,
                  struct fs_node_info *out)
{
  struct xv6_inode *dp = 0;
  int prc = xi_find_pinned(dir_inum, &dp);
  if(prc != FS_OK)
    return prc;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  if(xv6_encode_name(raw_name, nlen, name) < 0)
    return FS_ERR_INVAL;
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0)
    return FS_ERR_INVAL;

  uint existing_inum = 0;
  int lrc = xv6_dirlookup(dp, name, &existing_inum, 0);
  if(lrc == FS_OK){
    struct xv6_inode *ex = 0;
    int xrc = xi_load(existing_inum, 0, &ex);
    if(xrc != FS_OK)
      return xrc;
    if(open_existing && type == T_FILE &&
       (ex->type == T_FILE || ex->type == T_DEVICE)){
      ex->vfs_refs++;
      xv6_fill_node(ex, out);
      return FS_OK;
    }
    xi_release_temp(ex);
    return FS_ERR_EXIST;
  }
  if(lrc != FS_ERR_NOENT)
    return lrc;
  if(type == T_DIR && dp->nlink >= NLINK_MAX)
    return FS_ERR_INVAL;

  // Reserve in-memory tracking slot BEFORE mutating on-disk state.
  struct xv6_inode *xi = xi_alloc_slot();
  if(xi == 0)
    return FS_ERR_NOMEM;

  if(xv6_log_begin(&xlog) < 0){
    xi_free_slot(xi);
    return FS_ERR_IO;
  }

  uint new_inum = 0;
  for(uint inum = 1; inum < sb.ninodes; inum++){
    struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
    if(bp == 0){
      xlog.err = 1;
      xv6_tx_end();
      xi_free_slot(xi);
      return FS_ERR_IO;
    }
    struct dinode *dip = (struct dinode *)bp->data + (inum % IPB);
    if(dip->type == 0){
      memset(dip, 0, sizeof(*dip));
      dip->type = type;
      dip->major = major;
      dip->minor = minor;
      dip->nlink = 1;
      int wrc = xv6_log_write(&xlog, bp);
      bcache_relse(&bc, bp);
      if(wrc < 0){
        xlog.err = 1;
        xv6_tx_end();
        xi_free_slot(xi);
        return FS_ERR_IO;
      }
      new_inum = inum;
      break;
    }
    bcache_relse(&bc, bp);
  }

  if(new_inum == 0){
    xlog.err = 1;
    xv6_tx_end();
    xi_free_slot(xi);
    return FS_ERR_NOSPC;
  }

  xi->inum = new_inum;
  xi->valid = 1;
  xi->vfs_refs = 1;
  xi->type = type;
  xi->major = major;
  xi->minor = minor;
  xi->nlink = 1;
  xi->size = 0;

  int fail_rc = FS_ERR_IO;
  if(type == T_DIR){
    char dot[DIRSIZ];
    char dotdot[DIRSIZ];
    memset(dot, 0, sizeof(dot));
    memset(dotdot, 0, sizeof(dotdot));
    dot[0] = '.';
    dotdot[0] = '.';
    dotdot[1] = '.';
    int drc = xv6_dirlink_tx(xi, dot, xi->inum);
    if(drc == FS_OK)
      drc = xv6_dirlink_tx(xi, dotdot, dp->inum);
    if(drc != FS_OK){
      fail_rc = drc;
      goto fail;
    }
  }

  int drc = xv6_dirlink_tx(dp, name, xi->inum);
  if(drc != FS_OK){
    fail_rc = drc;
    goto fail;
  }

  if(type == T_DIR){
    dp->nlink++;
    if(xv6_iupdate(dp) < 0)
      goto fail;
  }

  if(xv6_tx_end() < 0){
    xi_free_slot(xi);
    return FS_ERR_IO;
  }

  xv6_fill_node(xi, out);
  return FS_OK;

fail:
  xlog.err = 1;
  xv6_tx_end();
  xi_free_slot(xi);
  return fail_rc;
}

static int
xv6_op_create(void *ctx, uint64 dir_inum, const char *name, uint nlen,
              short type, int open_existing, struct fs_node_info *out)
{
  (void)ctx;
  return xv6_create_common(dir_inum, name, nlen, type, 0, 0, open_existing, out);
}

static int
xv6_op_mknod(void *ctx, uint64 dir_inum, const char *name, uint nlen,
             short major, short minor, struct fs_node_info *out)
{
  (void)ctx;
  return xv6_create_common(dir_inum, name, nlen, T_DEVICE, major, minor, 0, out);
}

static int
xv6_op_unlink(void *ctx, uint64 dir_inum, const char *raw_name, uint nlen)
{
  (void)ctx;
  struct xv6_inode *dp = 0;
  int prc = xi_find_pinned(dir_inum, &dp);
  if(prc != FS_OK)
    return prc;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  if(xv6_encode_name(raw_name, nlen, name) < 0)
    return FS_ERR_INVAL;
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0)
    return FS_ERR_INVAL;

  uint off = 0;
  uint inum = 0;
  int lrc = xv6_dirlookup(dp, name, &inum, &off);
  if(lrc != FS_OK)
    return lrc;
  if(inum == dp->inum)
    return FS_ERR_INVAL;

  struct xv6_inode *target = 0;
  int xrc = xi_load(inum, 0, &target);
  if(xrc != FS_OK)
    return xrc;
  if(target->nlink < 1){
    xi_release_temp(target);
    return FS_ERR_IO;
  }
  if(target->type == T_DIR){
    int erc = xv6_check_dir_empty(target);
    if(erc != FS_OK){
      xi_release_temp(target);
      return erc;
    }
  }

  if(xv6_log_begin(&xlog) < 0){
    xi_release_temp(target);
    return FS_ERR_IO;
  }

  struct dirent de;
  memset(&de, 0, sizeof(de));
  if(xv6_write_local_tx(dp, (const uchar *)&de, off, sizeof(de)) != (int)sizeof(de)){
    xlog.err = 1;
    xv6_tx_end();
    xi_release_temp(target);
    return FS_ERR_IO;
  }

  if(target->type == T_DIR){
    dp->nlink--;
    if(xv6_iupdate(dp) < 0){
      xlog.err = 1;
      xv6_tx_end();
      xi_release_temp(target);
      return FS_ERR_IO;
    }
  }

  target->nlink--;
  if(xv6_iupdate(target) < 0){
    xlog.err = 1;
    xv6_tx_end();
    xi_release_temp(target);
    return FS_ERR_IO;
  }

  if(xv6_tx_end() < 0){
    xi_release_temp(target);
    return FS_ERR_IO;
  }

  // If no VFS vnode currently references target, reclaim its disk blocks now
  // in an independent WAL transaction (stays within MAXOPBLOCKS).
  if(target->vfs_refs == 0){
    if(target->nlink == 0)
      xv6_reclaim_inode(target);
    xi_free_slot(target);
  }

  return FS_OK;
}

static int
xv6_op_link(void *ctx, uint64 target_inum, uint64 dir_inum,
            const char *raw_name, uint nlen)
{
  (void)ctx;
  struct xv6_inode *target = 0;
  struct xv6_inode *dp = 0;
  int trc = xi_find_pinned(target_inum, &target);
  if(trc != FS_OK)
    return trc;
  int dprc = xi_find_pinned(dir_inum, &dp);
  if(dprc != FS_OK)
    return dprc;
  if(target->type == T_DIR)
    return FS_ERR_ISDIR;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(target->nlink < 1 || dp->nlink < 1)
    return FS_ERR_NOENT;
  if(target->nlink >= NLINK_MAX)
    return FS_ERR_INVAL;

  char name[DIRSIZ];
  if(xv6_encode_name(raw_name, nlen, name) < 0)
    return FS_ERR_INVAL;

  int lrc = xv6_dirlookup(dp, name, 0, 0);
  if(lrc == FS_OK)
    return FS_ERR_EXIST;
  if(lrc != FS_ERR_NOENT)
    return lrc;

  if(xv6_log_begin(&xlog) < 0)
    return FS_ERR_IO;

  target->nlink++;
  if(xv6_iupdate(target) < 0){
    xlog.err = 1;
    xv6_tx_end();
    return FS_ERR_IO;
  }

  int drc = xv6_dirlink_tx(dp, name, target->inum);
  if(drc != FS_OK){
    xlog.err = 1;
    xv6_tx_end();
    return drc;
  }

  if(xv6_tx_end() < 0)
    return FS_ERR_IO;

  return FS_OK;
}

static int
xv6_op_read(void *ctx, uint64 rcvid, uint64 inum,
            uint *off_io, uint *tot_io, uint n)
{
  (void)ctx;
  struct xv6_inode *xi = 0;
  int prc = xi_find_pinned(inum, &xi);
  if(prc != FS_OK)
    return prc;
  if(xi->type == T_DIR)
    return FS_ERR_ISDIR;

  uint tot = *tot_io;
  uint cur_off = *off_io;
  if(tot >= n || cur_off >= xi->size)
    return (int)tot;
  uint rem = n - tot;
  if(rem > xi->size - cur_off)
    rem = xi->size - cur_off;
  uint end_tot = tot + rem;

  while(tot < end_tot){
    uint bn = cur_off / BSIZE;
    uint addr = 0;
    int brc = xv6_bmap_try(xi, bn, &addr);
    if(brc != FS_OK){
      *off_io = cur_off;
      *tot_io = tot;
      return brc;
    }
    if(addr == 0)
      break;
    int st = 0;
    struct bbuf *bp = bcache_try_read(&bc, addr, &st);
    if(bp == 0){
      if(st > 0){
        // Lookahead prefetch subsequent known blocks in this read request.
        uint end_off = cur_off + (end_tot - tot);
        uint last_bn = (end_off - 1) / BSIZE;
        for(uint pbn = bn + 1; pbn <= last_bn && pbn < bn + BCACHE_PIPE_SLOTS; pbn++){
          uint paddr = 0;
          if(xv6_bmap_try(xi, pbn, &paddr) != FS_OK || paddr == 0)
            break;
          bcache_prefetch(&bc, paddr);
        }
        *off_io = cur_off;
        *tot_io = tot;
        return FS_ERR_AGAIN;
      }
      return FS_ERR_IO;
    }
    uint m = min_u(end_tot - tot, BSIZE - (cur_off % BSIZE));
    int rc = ipc_grant_write(rcvid, 0, tot, bp->data + (cur_off % BSIZE), m);
    bcache_relse(&bc, bp);
    if(rc != EIPC_OK)
      return FS_ERR_INVAL;
    tot += m;
    cur_off += m;
  }

  *off_io = cur_off;
  *tot_io = tot;
  return (int)tot;
}

static int
xv6_readdir_flush(uint64 rcvid, uint *tot_io, uint *blen_io)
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
xv6_op_readdir(void *ctx, uint64 rcvid, uint64 inum, uint *off_io, uint n)
{
  (void)ctx;
  struct xv6_inode *xi = 0;
  int prc = xi_find_pinned(inum, &xi);
  if(prc != FS_OK)
    return prc;
  if(xi->type != T_DIR)
    return FS_ERR_NOTDIR;

  uint cur = *off_io;
  if(cur % sizeof(struct dirent) != 0)
    return FS_ERR_INVAL;
  if(n == 0 || cur >= xi->size)
    return 0;

  uint tot = 0;
  uint blen = 0;
  uint staged_off = cur;

  while(cur < xi->size){
    struct dirent de;
    int rr = xv6_read_local(xi, (uchar *)&de, cur, sizeof(de));
    if(rr < 0){
      if(blen > 0 && xv6_readdir_flush(rcvid, &tot, &blen) == FS_OK)
        *off_io = staged_off;
      return tot ? (int)tot : FS_ERR_IO;
    }
    if(rr < (int)sizeof(de))
      break;

    uint next_cur = cur + (uint)sizeof(de);
    if(de.inum == 0){
      cur = next_cur;
      if(blen == 0 && tot == 0)
        *off_io = cur;
      continue;
    }

    uint nlen = 0;
    while(nlen < DIRSIZ && de.name[nlen] != '\0')
      nlen++;
    if(nlen == 0){
      cur = next_cur;
      continue;
    }

    uint reclen = FS_DIRENT_RECLEN(nlen);
    if(tot + blen + reclen > n){
      if(blen > 0){
        if(xv6_readdir_flush(rcvid, &tot, &blen) != FS_OK)
          return tot ? (int)tot : FS_ERR_INVAL;
        *off_io = staged_off;
      }
      return tot ? (int)tot : FS_ERR_INVAL;
    }

    if(blen + reclen > sizeof(readdir_batch)){
      if(xv6_readdir_flush(rcvid, &tot, &blen) != FS_OK)
        return tot ? (int)tot : FS_ERR_INVAL;
      *off_io = staged_off;
    }

    blen += fs_dirent_pack(readdir_batch + blen, (uint64)de.inum, 0,
                           de.name, nlen);
    cur = next_cur;
    staged_off = cur;
  }

  if(blen > 0){
    if(xv6_readdir_flush(rcvid, &tot, &blen) != FS_OK)
      return tot ? (int)tot : FS_ERR_INVAL;
    *off_io = staged_off;
  } else if(tot == 0){
    *off_io = cur;
  }
  return (int)tot;
}

static int
xv6_op_write(void *ctx, uint64 rcvid, uint64 inum, uint off, uint n)
{
  (void)ctx;
  struct xv6_inode *xi = 0;
  int prc = xi_find_pinned(inum, &xi);
  if(prc != FS_OK)
    return prc;
  if(xi->type == T_DIR)
    return FS_ERR_ISDIR;
  if(xi->type != T_FILE)
    return FS_ERR_INVAL;

  if(n == 0)
    return 0;
  if(off > xi->size || off + n < off || off + n > MAXFILE * BSIZE)
    return FS_ERR_INVAL;

  // Single-threaded xv6fsd has no concurrent overlapping transactions; bound
  // each write transaction by both compile-time LOGBLOCKS and on-disk sb.nlog.
  uint eff_log = min_u((uint)LOGBLOCKS, (sb.nlog > 1) ? (sb.nlog - 1) : 1);
  uint max_tx = (eff_log > 4) ? (uint)(((eff_log - 4) / 2) * BSIZE) : (uint)BSIZE;
  if(max_tx > 16384U)
    max_tx = 16384U;
  uint done = 0;
  int last_err = FS_ERR_IO;

  while(done < n){
    uint n1 = n - done;
    if(n1 > max_tx)
      n1 = max_tx;

    if(xv6_log_begin(&xlog) < 0){
      last_err = FS_ERR_IO;
      break;
    }

    uint tot = 0;
    uint cur_off = off + done;
    int copy_err = 0;
    int tx_abort = 0;

    while(tot < n1){
      uint m = min_u(n1 - tot, BSIZE - (cur_off % BSIZE));
      // Copy caller payload BEFORE allocating disk blocks so invalid user
      // buffers cannot leak or mutate disk blocks.
      if(ipc_grant_read(rcvid, 0, io_buf, done + tot, m) != EIPC_OK){
        copy_err = 1;
        last_err = FS_ERR_INVAL;
        break;
      }
      int full_blk = ((cur_off % BSIZE) == 0 && m == BSIZE);

      uint addr = 0;
      int brc = xv6_bmap(xi, cur_off / BSIZE, 1, &addr);
      if(brc != FS_OK){
        last_err = brc;
        if(brc != FS_ERR_NOSPC)
          tx_abort = 1;
        break;
      }

      struct bbuf *bp = full_blk ? bcache_get(&bc, addr) : bcache_read(&bc, addr);
      if(bp == 0){
        last_err = FS_ERR_IO;
        tx_abort = 1;
        break;
      }
      memmove(bp->data + (cur_off % BSIZE), io_buf, m);
      if(full_blk)
        bp->valid = 1;
      if(xv6_log_write(&xlog, bp) < 0){
        bcache_relse(&bc, bp);
        last_err = FS_ERR_IO;
        tx_abort = 1;
        break;
      }
      bcache_relse(&bc, bp);
      tot += m;
      cur_off += m;
    }

    if(tot == 0 || tx_abort){
      xlog.err = 1;
      xv6_tx_end();
      break;
    }

    if(cur_off > xi->size)
      xi->size = cur_off;
    if(xv6_iupdate(xi) < 0){
      xlog.err = 1;
      xv6_tx_end();
      last_err = FS_ERR_IO;
      break;
    }

    if(xv6_tx_end() < 0){
      last_err = FS_ERR_IO;
      break;
    }

    done += tot;
    if(copy_err || tot != n1)
      break;
  }

  return (done > 0) ? (int)done : last_err;
}

static int
xv6_op_stat(void *ctx, uint64 inum, struct fs_stat_info *out)
{
  (void)ctx;
  struct xv6_inode *xi = 0;
  int prc = xi_find_pinned(inum, &xi);
  if(prc != FS_OK)
    return prc;

  out->type = xi->type;
  out->nlink = xi->nlink;
  out->size = (uint64)xi->size;
  return FS_OK;
}

static int
xv6_op_trunc(void *ctx, uint64 inum)
{
  (void)ctx;
  struct xv6_inode *xi = 0;
  int prc = xi_find_pinned(inum, &xi);
  if(prc != FS_OK)
    return prc;
  if(xi->type == T_DIR)
    return FS_ERR_ISDIR;
  if(xi->type != T_FILE)
    return FS_ERR_INVAL;

  if(xv6_log_begin(&xlog) < 0)
    return FS_ERR_IO;
  int rc = xv6_itrunc_tx(xi);
  if(rc < 0)
    xlog.err = 1;
  if(xv6_tx_end() < 0)
    return FS_ERR_IO;
  return (rc < 0) ? FS_ERR_IO : FS_OK;
}

static void
xv6_op_forget(void *ctx, uint64 inum, uint64 nlookup)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find(inum);
  if(xi != 0 && nlookup > 0){
    if(nlookup >= xi->vfs_refs)
      xi->vfs_refs = 0;
    else
      xi->vfs_refs -= nlookup;

    if(xi->vfs_refs == 0){
      if(xi_ensure_valid(xi) == 0 && xi->nlink == 0)
        xv6_reclaim_inode(xi);
      xi_free_slot(xi);
    }
  }
}

// Minimal rollback unmount (used only when vfs_remount_root() fails mid-mount
// after FS_OP_MOUNT; normal user umount("/") remains blocked in vfsd).
static int
xv6_op_unmount(void *ctx)
{
  (void)ctx;
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && itable[i].vfs_refs > 0)
      return FS_ERR_BUSY;
  }
  memset(itable, 0, sizeof(itable));
  (void)bcache_invalidate(&bc);
  return FS_OK;
}

static const struct fs_ops xv6_ops = {
  .teardown = xv6_op_teardown,
  .mount    = xv6_op_mount,
  .unmount  = xv6_op_unmount,
  .lookup   = xv6_op_lookup,
  .create   = xv6_op_create,
  .mknod    = xv6_op_mknod,
  .unlink   = xv6_op_unlink,
  .link     = xv6_op_link,
  .read     = xv6_op_read,
  .readdir  = xv6_op_readdir,
  .write    = xv6_op_write,
  .stat     = xv6_op_stat,
  .trunc    = xv6_op_trunc,
  .forget   = xv6_op_forget,
};

int
main(void)
{
  int recv_cap = ipc_cap_find(CAP_NAME_SELF);
  blk_cap = ipc_cap_find(CAP_NAME_BLKD);
  if(recv_cap < 0 || blk_cap < 0)
    exit(1);

  if(fs_server_init(&fs_srv, recv_cap, blk_cap, &xv6_ops, 0) < 0)
    exit(1);
  fs_server_run(&fs_srv);
  exit(0);
}

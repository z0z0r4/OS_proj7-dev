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
//       * consoled via console_cap (CONSOLE_OP_WRITE) for WAL/reclaim logs
//     Never holds CAP_VFSD or calls ulib printf/write(1, ...).
//   - Exact nlookup reference counting (vfs_refs) preserves unlink-while-open
//     and orphan reclamation semantics across concurrent VFS callers.
//

#include "kernel/types.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fs.h"
#include "kernel/ipc.h"
#include "abi/blk_abi.h"
#include "abi/console_abi.h"
#include "abi/fs_abi.h"
#include "user/user.h"
#include "user/fs_server.h"
#include "user/bcache.h"
#include "user/xv6fs_log.h"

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
static int console_cap = -1;

static uint64 vol_blocks;
static struct superblock sb;

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct xv6_log xlog;
static struct xv6_inode itable[NINODE];
static uchar io_buf[BSIZE];
static uchar readdir_batch[BSIZE];
static struct fs_server fs_srv;

// ---- Direct consoled diagnostic logger (never uses CAP_VFSD) ----

static void
console_log_str(const char *s)
{
  if(console_cap < 0 || s == 0)
    return;
  uint len = strlen(s);
  if(len == 0)
    return;

  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = CONSOLE_OP_WRITE;
  g.va = (uint64)s;
  g.len = len;
  g.flags = IPC_GRANT_R;
  ipc_call_grant(console_cap, &req, &rep, &g, 1);
}

static void
console_log_ireclaim(uint inum)
{
  char buf[64];
  char tmp[16];
  const char *prefix = "ireclaim: orphaned inode ";
  int pos = 0;

  while(prefix[pos]){
    buf[pos] = prefix[pos];
    pos++;
  }
  int n = 0;
  uint x = inum;
  do {
    tmp[n++] = (char)('0' + (x % 10));
    x /= 10;
  } while(x != 0 && n < (int)sizeof(tmp));
  while(--n >= 0)
    buf[pos++] = tmp[n];
  buf[pos++] = '\n';
  buf[pos] = '\0';

  console_log_str(buf);
}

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

static void
xv6_copy_name(const char *raw, uint nlen, char out[DIRSIZ])
{
  memset(out, 0, DIRSIZ);
  uint copy_len = (nlen < DIRSIZ) ? nlen : DIRSIZ;
  memmove(out, raw, copy_len);
}

// ---- Inode cache management ----

static struct xv6_inode *
xi_find(uint inum)
{
  for(int i = 0; i < NINODE; i++){
    if(itable[i].used && itable[i].inum == inum)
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

static int
xi_ensure_valid(struct xv6_inode *xi)
{
  if(xi == 0 || !xi->used)
    return -1;
  if(xlog.needs_recover){
    if(xv6_log_recover_pending(&xlog) < 0)
      return -1;
    xi_invalidate_all();
  }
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

static struct xv6_inode *
xi_find_pinned(uint inum)
{
  struct xv6_inode *xi = xi_find(inum);
  if(xi == 0 || xi->vfs_refs == 0)
    return 0;
  if(xi_ensure_valid(xi) < 0)
    return 0;
  return xi;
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

static struct xv6_inode *
xi_load(uint inum, int pin)
{
  if(inum == 0 || inum >= sb.ninodes)
    return 0;
  if(xlog.needs_recover){
    if(xv6_log_recover_pending(&xlog) < 0)
      return 0;
    xi_invalidate_all();
  }

  struct xv6_inode *xi = xi_find(inum);
  if(xi != 0){
    if(xi_ensure_valid(xi) < 0)
      return 0;
    if(pin)
      xi->vfs_refs++;
    return xi;
  }

  xi = xi_alloc_slot();
  if(xi == 0)
    return 0;

  struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
  if(bp == 0){
    xi_free_slot(xi);
    return 0;
  }

  struct dinode *dip = (struct dinode *)bp->data + (inum % IPB);
  if(dip->type == 0){
    bcache_relse(&bc, bp);
    xi_free_slot(xi);
    return 0;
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
  return xi;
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

static uint
xv6_balloc(void)
{
  for(uint b = 0; b < sb.size; b += BPB){
    struct bbuf *bp = bcache_read(&bc, BBLOCK(b, sb));
    if(bp == 0)
      return 0;
    for(uint bi = 0; bi < BPB && b + bi < sb.size; bi++){
      uchar m = (uchar)(1U << (bi % 8));
      if((bp->data[bi / 8] & m) == 0){
        bp->data[bi / 8] |= m;
        int rc = xv6_log_write(&xlog, bp);
        bcache_relse(&bc, bp);
        if(rc < 0)
          return 0;
        if(xv6_bzero(b + bi) < 0)
          return 0;
        return b + bi;
      }
    }
    bcache_relse(&bc, bp);
  }
  console_log_str("balloc: out of blocks\n");
  return 0;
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

static uint
xv6_bmap(struct xv6_inode *xi, uint bn, int alloc)
{
  uint addr;

  if(bn < NDIRECT){
    if((addr = xi->addrs[bn]) == 0){
      if(!alloc)
        return 0;
      addr = xv6_balloc();
      if(addr == 0)
        return 0;
      xi->addrs[bn] = addr;
    }
    return addr;
  }
  bn -= NDIRECT;

  if(bn < NINDIRECT){
    if((addr = xi->addrs[NDIRECT]) == 0){
      if(!alloc)
        return 0;
      addr = xv6_balloc();
      if(addr == 0)
        return 0;
      xi->addrs[NDIRECT] = addr;
    }
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      return 0;
    uint *a = (uint *)bp->data;
    if((addr = a[bn]) == 0 && alloc){
      addr = xv6_balloc();
      if(addr != 0){
        a[bn] = addr;
        if(xv6_log_write(&xlog, bp) < 0)
          addr = 0;
      }
    }
    bcache_relse(&bc, bp);
    return addr;
  }

  return 0;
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
    uint addr = xv6_bmap(xi, off / BSIZE, 0);
    if(addr == 0)
      break;
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      return -1;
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
    return -1;
  if(off + n > MAXFILE * BSIZE)
    return -1;

  uint tot = 0;
  while(tot < n){
    uint addr = xv6_bmap(xi, off / BSIZE, 1);
    if(addr == 0)
      break;
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      break;
    uint m = min_u(n - tot, BSIZE - (off % BSIZE));
    memmove(bp->data + (off % BSIZE), src + tot, m);
    if(xv6_log_write(&xlog, bp) < 0){
      bcache_relse(&bc, bp);
      break;
    }
    bcache_relse(&bc, bp);
    tot += m;
    off += m;
  }

  if(off > xi->size)
    xi->size = off;
  if(xv6_iupdate(xi) < 0)
    return -1;
  return (int)tot;
}

static uint
xv6_dirlookup_inum(struct xv6_inode *dp, const char name[DIRSIZ], uint *poff)
{
  if(dp->type != T_DIR)
    return 0;

  struct dirent de;
  for(uint off = 0; off < dp->size; off += sizeof(de)){
    if(xv6_read_local(dp, (uchar *)&de, off, sizeof(de)) != (int)sizeof(de))
      return 0;
    if(de.inum == 0)
      continue;
    if(xv6_namecmp(name, de.name) == 0){
      if(poff)
        *poff = off;
      return de.inum;
    }
  }
  return 0;
}

static int
xv6_dirlink_tx(struct xv6_inode *dp, const char name[DIRSIZ], uint inum)
{
  if(xv6_dirlookup_inum(dp, name, 0) != 0)
    return -1;

  struct dirent de;
  uint off;
  for(off = 0; off < dp->size; off += sizeof(de)){
    if(xv6_read_local(dp, (uchar *)&de, off, sizeof(de)) != (int)sizeof(de))
      return -1;
    if(de.inum == 0)
      break;
  }

  memset(&de, 0, sizeof(de));
  memmove(de.name, name, DIRSIZ);
  de.inum = (ushort)inum;
  if(xv6_write_local_tx(dp, (const uchar *)&de, off, sizeof(de)) != (int)sizeof(de))
    return -1;
  return 0;
}

static int
xv6_isdirempty(struct xv6_inode *dp)
{
  struct dirent de;
  for(uint off = 2 * sizeof(de); off < dp->size; off += sizeof(de)){
    if(xv6_read_local(dp, (uchar *)&de, off, sizeof(de)) != (int)sizeof(de))
      return 0;
    if(de.inum != 0)
      return 0;
  }
  return 1;
}

// ---- Superblock validation & orphan reclaim on mount ----

static int
validate_superblock(const struct superblock *sbp)
{
  if(sbp->magic != FSMAGIC)
    return -1;
  if(sbp->size < 4 || sbp->size > vol_blocks)
    return -1;
  if(sbp->ninodes <= ROOTINO)
    return -1;
  if(sbp->nlog < 2 || sbp->logstart >= sbp->size ||
     sbp->nlog > sbp->size - sbp->logstart)
    return -1;

  uint ninode_blocks = (sbp->ninodes + IPB - 1) / IPB;
  if(sbp->inodestart >= sbp->size || ninode_blocks > sbp->size - sbp->inodestart)
    return -1;

  uint nbmap_blocks = (sbp->size + BPB - 1) / BPB;
  if(sbp->bmapstart >= sbp->size || nbmap_blocks > sbp->size - sbp->bmapstart)
    return -1;

  return 0;
}

static void
xv6_ireclaim(void)
{
  for(uint inum = 1; inum < sb.ninodes; inum++){
    struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
    if(bp == 0)
      return;
    struct dinode *dip = (struct dinode *)bp->data + (inum % IPB);
    int orphan = (dip->type != 0 && dip->nlink == 0);
    bcache_relse(&bc, bp);
    if(orphan){
      console_log_ireclaim(inum);
      struct xv6_inode *xi = xi_load(inum, 0);
      if(xi != 0){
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
  memset(itable, 0, sizeof(itable));

  struct bbuf *sbp = bcache_read(&bc, 1);
  if(sbp == 0)
    return FS_ERR_IO;
  memmove(&sb, sbp->data, sizeof(sb));
  bcache_relse(&bc, sbp);

  if(validate_superblock(&sb) < 0)
    return FS_ERR_INVAL;

  if(xv6_log_init(&xlog, &bc, &sb, console_log_str) < 0)
    return FS_ERR_IO;

  xv6_ireclaim();

  struct xv6_inode *root = xi_load(ROOTINO, 1);
  if(root == 0 || root->type != T_DIR){
    if(root != 0){
      root->vfs_refs = 0;
      xi_free_slot(root);
    }
    return FS_ERR_IO;
  }

  xv6_fill_node(root, root_out);
  return FS_OK;
}

static int
xv6_op_lookup(void *ctx, uint dir_inum, const char *raw_name, uint nlen,
              struct fs_node_info *out)
{
  (void)ctx;
  struct xv6_inode *dp = xi_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;

  char name[DIRSIZ];
  xv6_copy_name(raw_name, nlen, name);

  uint inum = xv6_dirlookup_inum(dp, name, 0);
  if(inum == 0)
    return FS_ERR_NOENT;

  struct xv6_inode *xi = xi_load(inum, 1);
  if(xi == 0)
    return FS_ERR_NOMEM;
  xv6_fill_node(xi, out);
  return FS_OK;
}

static int
xv6_create_common(uint dir_inum, const char *raw_name, uint nlen,
                  short type, short major, short minor, int open_existing,
                  struct fs_node_info *out)
{
  struct xv6_inode *dp = xi_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  xv6_copy_name(raw_name, nlen, name);
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0)
    return FS_ERR_INVAL;

  uint existing_inum = xv6_dirlookup_inum(dp, name, 0);
  if(existing_inum != 0){
    struct xv6_inode *ex = xi_load(existing_inum, 0);
    if(ex == 0)
      return FS_ERR_NOMEM;
    if(open_existing && type == T_FILE &&
       (ex->type == T_FILE || ex->type == T_DEVICE)){
      ex->vfs_refs++;
      xv6_fill_node(ex, out);
      return FS_OK;
    }
    xi_release_temp(ex);
    return FS_ERR_EXIST;
  }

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
    console_log_str("ialloc: no inodes\n");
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

  if(type == T_DIR){
    char dot[DIRSIZ];
    char dotdot[DIRSIZ];
    memset(dot, 0, sizeof(dot));
    memset(dotdot, 0, sizeof(dotdot));
    dot[0] = '.';
    dotdot[0] = '.';
    dotdot[1] = '.';
    if(xv6_dirlink_tx(xi, dot, xi->inum) < 0 ||
       xv6_dirlink_tx(xi, dotdot, dp->inum) < 0)
      goto fail;
  }

  if(xv6_dirlink_tx(dp, name, xi->inum) < 0)
    goto fail;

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
  return FS_ERR_IO;
}

static int
xv6_op_create(void *ctx, uint dir_inum, const char *name, uint nlen,
              short type, int open_existing, struct fs_node_info *out)
{
  (void)ctx;
  return xv6_create_common(dir_inum, name, nlen, type, 0, 0, open_existing, out);
}

static int
xv6_op_mknod(void *ctx, uint dir_inum, const char *name, uint nlen,
             short major, short minor, struct fs_node_info *out)
{
  (void)ctx;
  return xv6_create_common(dir_inum, name, nlen, T_DEVICE, major, minor, 0, out);
}

static int
xv6_op_unlink(void *ctx, uint dir_inum, const char *raw_name, uint nlen)
{
  (void)ctx;
  struct xv6_inode *dp = xi_find_pinned(dir_inum);
  if(dp == 0)
    return FS_ERR_BADF;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  xv6_copy_name(raw_name, nlen, name);
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0)
    return FS_ERR_INVAL;

  uint off = 0;
  uint inum = xv6_dirlookup_inum(dp, name, &off);
  if(inum == 0)
    return FS_ERR_NOENT;
  if(inum == dp->inum)
    return FS_ERR_INVAL;

  struct xv6_inode *target = xi_load(inum, 0);
  if(target == 0)
    return FS_ERR_NOMEM;
  if(target->nlink < 1){
    xi_release_temp(target);
    return FS_ERR_IO;
  }
  if(target->type == T_DIR && !xv6_isdirempty(target)){
    xi_release_temp(target);
    return FS_ERR_NOTEMPTY;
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
xv6_op_link(void *ctx, uint target_inum, uint dir_inum,
            const char *raw_name, uint nlen)
{
  (void)ctx;
  struct xv6_inode *target = xi_find_pinned(target_inum);
  struct xv6_inode *dp = xi_find_pinned(dir_inum);
  if(target == 0 || dp == 0)
    return FS_ERR_BADF;
  if(target->type == T_DIR)
    return FS_ERR_ISDIR;
  if(dp->type != T_DIR)
    return FS_ERR_NOTDIR;
  if(target->nlink < 1 || dp->nlink < 1)
    return FS_ERR_NOENT;

  char name[DIRSIZ];
  xv6_copy_name(raw_name, nlen, name);

  if(xv6_log_begin(&xlog) < 0)
    return FS_ERR_IO;

  target->nlink++;
  if(xv6_iupdate(target) < 0){
    xlog.err = 1;
    xv6_tx_end();
    return FS_ERR_IO;
  }

  if(xv6_dirlink_tx(dp, name, target->inum) < 0){
    xlog.err = 1;
    xv6_tx_end();
    return FS_ERR_EXIST;
  }

  if(xv6_tx_end() < 0)
    return FS_ERR_IO;

  return FS_OK;
}

static int
xv6_op_read(void *ctx, uint64 rcvid, uint inum, uint *off_io, uint n)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find_pinned(inum);
  if(xi == 0)
    return FS_ERR_BADF;
  if(xi->type == T_DIR)
    return FS_ERR_ISDIR;

  uint off = *off_io;
  if(off > xi->size || off + n < off)
    return 0;
  if(off + n > xi->size)
    n = xi->size - off;

  uint tot = 0;
  uint cur_off = off;
  while(tot < n){
    uint addr = xv6_bmap(xi, cur_off / BSIZE, 0);
    if(addr == 0)
      break;
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0)
      return FS_ERR_IO;
    uint m = min_u(n - tot, BSIZE - (cur_off % BSIZE));
    int rc = ipc_grant_write(rcvid, 0, tot, bp->data + (cur_off % BSIZE), m);
    bcache_relse(&bc, bp);
    if(rc != EIPC_OK)
      return FS_ERR_INVAL;
    tot += m;
    cur_off += m;
  }

  *off_io = cur_off;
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
xv6_op_readdir(void *ctx, uint64 rcvid, uint inum, uint *off_io,
               uint n, uint max_entries)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find_pinned(inum);
  if(xi == 0)
    return FS_ERR_BADF;
  if(xi->type != T_DIR)
    return FS_ERR_NOTDIR;

  uint cur = *off_io;
  if(cur % sizeof(struct dirent) != 0)
    return FS_ERR_INVAL;
  if(n == 0 || cur >= xi->size)
    return 0;

  uint tot = 0;
  uint blen = 0;
  uint emitted = 0;
  uint staged_off = cur;

  while(cur < xi->size){
    if(max_entries > 0 && emitted >= max_entries)
      break;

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
    emitted++;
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
xv6_op_write(void *ctx, uint64 rcvid, uint inum, uint off, uint n)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find_pinned(inum);
  if(xi == 0)
    return FS_ERR_BADF;

  if(n == 0)
    return 0;
  if(off > xi->size || off + n < off || off + n > MAXFILE * BSIZE)
    return FS_ERR_INVAL;

  const uint max_tx = (uint)(((MAXOPBLOCKS - 1 - 1 - 2) / 2) * BSIZE);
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

    while(tot < n1){
      uint m = min_u(n1 - tot, BSIZE - (cur_off % BSIZE));
      // Copy caller payload BEFORE allocating disk blocks so invalid user
      // buffers cannot leak or mutate disk blocks.
      if(ipc_grant_read(rcvid, 0, io_buf, done + tot, m) != EIPC_OK){
        copy_err = 1;
        last_err = FS_ERR_INVAL;
        break;
      }

      uint addr = xv6_bmap(xi, cur_off / BSIZE, 1);
      if(addr == 0){
        last_err = FS_ERR_NOSPC;
        break;
      }

      struct bbuf *bp = bcache_read(&bc, addr);
      if(bp == 0){
        last_err = FS_ERR_IO;
        break;
      }
      memmove(bp->data + (cur_off % BSIZE), io_buf, m);
      if(xv6_log_write(&xlog, bp) < 0){
        bcache_relse(&bc, bp);
        last_err = FS_ERR_IO;
        break;
      }
      bcache_relse(&bc, bp);
      tot += m;
      cur_off += m;
    }

    if(cur_off > xi->size)
      xi->size = cur_off;
    if(tot > 0 || xlog.lh.n > 0){
      if(xv6_iupdate(xi) < 0){
        xlog.err = 1;
        xv6_tx_end();
        last_err = FS_ERR_IO;
        break;
      }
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
xv6_op_stat(void *ctx, uint inum, struct fs_stat_info *out)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find_pinned(inum);
  if(xi == 0)
    return FS_ERR_BADF;

  out->type = xi->type;
  out->nlink = xi->nlink;
  out->size = (uint64)xi->size;
  return FS_OK;
}

static int
xv6_op_trunc(void *ctx, uint inum)
{
  (void)ctx;
  struct xv6_inode *xi = xi_find_pinned(inum);
  if(xi == 0)
    return FS_ERR_BADF;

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
xv6_op_forget(void *ctx, uint inum, uint64 nlookup)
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

static const struct fs_ops xv6_ops = {
  .teardown = xv6_op_teardown,
  .mount    = xv6_op_mount,
  .unmount  = 0,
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
main(int argc, char *argv[])
{
  if(argc < 3)
    exit(1);

  int recv_cap = atoi(argv[1]);
  blk_cap = atoi(argv[2]);
  if(argc >= 4)
    console_cap = atoi(argv[3]);

  if(fs_server_init(&fs_srv, recv_cap, blk_cap, &xv6_ops, 0) < 0)
    exit(1);
  fs_server_run(&fs_srv);
  exit(0);
}

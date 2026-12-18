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
#include "user/ipc_loop.h"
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

static int recv_cap = -1;
static int blk_cap = -1;
static int console_cap = -1;

static int mounted;
static uint64 client_badge;       // Capability badge of the VFS session owning this mount
static uint64 vol_blocks;
static struct superblock sb;

static struct bbuf bbufs[NBUF];
static struct bcache bc;
static struct xv6_log xlog;
static struct xv6_inode itable[NINODE];
static uchar io_buf[BSIZE];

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

// ---- IPC reply helpers ----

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
reply_node(uint64 rcvid, const struct xv6_inode *xi)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)xi->inum;
  rep.data[1] = (uint64)(ushort)xi->type;
  rep.data[2] = (uint64)(ushort)xi->major;
  rep.data[3] = (uint64)(ushort)xi->minor;
  ipc_loop_reply(&srv_loop, rcvid, &rep);
}

// ---- Name helpers ----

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
read_name_grant(const struct ipc_request_msg *req, char out[DIRSIZ])
{
  uint32 glen = req->grant_len[0];
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 ||
     glen == 0 || glen > FS_MAXNAME)
    return -1;

  char raw[FS_MAXNAME];
  if(ipc_grant_read(req->rcvid, 0, raw, 0, glen) != EIPC_OK)
    return -1;

  for(uint32 i = 0; i < glen; i++){
    if(raw[i] == '\0' || raw[i] == '/')
      return -1;
  }

  memset(out, 0, DIRSIZ);
  uint32 copy_len = (glen < DIRSIZ) ? glen : DIRSIZ;
  memmove(out, raw, copy_len);
  return 0;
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

// ---- FS_OP_* RPC handlers ----

static int
check_session(const struct ipc_request_msg *req)
{
  if(!mounted)
    return FS_ERR_UNMOUNTED;
  if(req->badge == 0 || req->badge != client_badge)
    return -1;
  return 0;
}

static void
handle_mount(const struct ipc_request_msg *req)
{
  if(req->badge == 0 || req->badge < client_badge){
    reply_status(req->rcvid, -1);
    return;
  }

  if(mounted){
    if(req->badge == client_badge){
      // A single VFS instance mounts this volume at most once.
      reply_status(req->rcvid, -1);
      return;
    }
    // init mints a strictly monotonic non-zero CAP_W badge for each vfsd
    // incarnation (init's own PING handle uses badge == 0).  req->badge >
    // client_badge therefore identifies a replacement VFS session after the
    // previous vfsd died.  The mount path below rebuilds the cache, drops old
    // in-memory pins, replays the WAL, and runs xv6_ireclaim() to free any
    // orphaned disk inodes left behind by the dead client.
    mounted = 0;
    client_badge = req->badge;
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
  vol_blocks = brep.data[0];

  if(bcache_init(&bc, bbufs, NBUF, blk_cap) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  memset(itable, 0, sizeof(itable));

  struct bbuf *sbp = bcache_read(&bc, 1);
  if(sbp == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  memmove(&sb, sbp->data, sizeof(sb));
  bcache_relse(&bc, sbp);

  if(validate_superblock(&sb) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_log_init(&xlog, &bc, &sb, console_log_str) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  xv6_ireclaim();

  struct xv6_inode *root = xi_load(ROOTINO, 1);
  if(root == 0 || root->type != T_DIR){
    if(root != 0){
      root->vfs_refs = 0;
      xi_free_slot(root);
    }
    reply_status(req->rcvid, -1);
    return;
  }

  mounted = 1;
  client_badge = req->badge;
  reply_node(req->rcvid, root);
}

static void
handle_lookup(const struct ipc_request_msg *req)
{
  struct xv6_inode *dp = xi_find_pinned((uint)req->data[0]);
  if(dp == 0 || dp->type != T_DIR){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[DIRSIZ];
  if(read_name_grant(req, name) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uint inum = xv6_dirlookup_inum(dp, name, 0);
  if(inum == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct xv6_inode *xi = xi_load(inum, 1);
  if(xi == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  reply_node(req->rcvid, xi);
}

static void
handle_create_common(const struct ipc_request_msg *req,
                     short type, short major, short minor, int open_existing)
{
  struct xv6_inode *dp = xi_find_pinned((uint)req->data[0]);
  if(dp == 0 || dp->type != T_DIR || dp->nlink < 1){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[DIRSIZ];
  if(read_name_grant(req, name) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uint existing_inum = xv6_dirlookup_inum(dp, name, 0);
  if(existing_inum != 0){
    struct xv6_inode *ex = xi_load(existing_inum, 0);
    if(ex == 0){
      reply_status(req->rcvid, -1);
      return;
    }
    if(open_existing && type == T_FILE &&
       (ex->type == T_FILE || ex->type == T_DEVICE)){
      ex->vfs_refs++;
      reply_node(req->rcvid, ex);
      return;
    }
    xi_release_temp(ex);
    reply_status(req->rcvid, -1);
    return;
  }

  // Reserve in-memory tracking slot BEFORE mutating on-disk state.
  struct xv6_inode *xi = xi_alloc_slot();
  if(xi == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_log_begin(&xlog) < 0){
    xi_free_slot(xi);
    reply_status(req->rcvid, -1);
    return;
  }

  uint new_inum = 0;
  for(uint inum = 1; inum < sb.ninodes; inum++){
    struct bbuf *bp = bcache_read(&bc, IBLOCK(inum, sb));
    if(bp == 0){
      xlog.err = 1;
      xv6_tx_end();
      xi_free_slot(xi);
      reply_status(req->rcvid, -1);
      return;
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
        reply_status(req->rcvid, -1);
        return;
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
    reply_status(req->rcvid, -1);
    return;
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
    reply_status(req->rcvid, -1);
    return;
  }

  reply_node(req->rcvid, xi);
  return;

fail:
  xlog.err = 1;
  xv6_tx_end();
  xi_free_slot(xi);
  reply_status(req->rcvid, -1);
}

static void
handle_unlink(const struct ipc_request_msg *req)
{
  struct xv6_inode *dp = xi_find_pinned((uint)req->data[0]);
  if(dp == 0 || dp->type != T_DIR || dp->nlink < 1){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[DIRSIZ];
  if(read_name_grant(req, name) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  if(xv6_namecmp(name, ".") == 0 || xv6_namecmp(name, "..") == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  uint off = 0;
  uint inum = xv6_dirlookup_inum(dp, name, &off);
  if(inum == 0 || inum == dp->inum){
    reply_status(req->rcvid, -1);
    return;
  }

  struct xv6_inode *target = xi_load(inum, 0);
  if(target == 0){
    reply_status(req->rcvid, -1);
    return;
  }
  if(target->nlink < 1 || (target->type == T_DIR && !xv6_isdirempty(target))){
    xi_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_log_begin(&xlog) < 0){
    xi_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  struct dirent de;
  memset(&de, 0, sizeof(de));
  if(xv6_write_local_tx(dp, (const uchar *)&de, off, sizeof(de)) != (int)sizeof(de)){
    xlog.err = 1;
    xv6_tx_end();
    xi_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(target->type == T_DIR){
    dp->nlink--;
    if(xv6_iupdate(dp) < 0){
      xlog.err = 1;
      xv6_tx_end();
      xi_release_temp(target);
      reply_status(req->rcvid, -1);
      return;
    }
  }

  target->nlink--;
  if(xv6_iupdate(target) < 0){
    xlog.err = 1;
    xv6_tx_end();
    xi_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_tx_end() < 0){
    xi_release_temp(target);
    reply_status(req->rcvid, -1);
    return;
  }

  // If no VFS vnode currently references target, reclaim its disk blocks now
  // in an independent WAL transaction (stays within MAXOPBLOCKS).
  if(target->vfs_refs == 0){
    if(target->nlink == 0)
      xv6_reclaim_inode(target);
    xi_free_slot(target);
  }

  reply_status(req->rcvid, 0);
}

static void
handle_link(const struct ipc_request_msg *req)
{
  struct xv6_inode *target = xi_find_pinned((uint)req->data[0]);
  struct xv6_inode *dp = xi_find_pinned((uint)req->data[1]);
  if(target == 0 || dp == 0 ||
     target->type == T_DIR || target->nlink < 1 ||
     dp->type != T_DIR || dp->nlink < 1){
    reply_status(req->rcvid, -1);
    return;
  }

  char name[DIRSIZ];
  if(read_name_grant(req, name) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_log_begin(&xlog) < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  target->nlink++;
  if(xv6_iupdate(target) < 0){
    xlog.err = 1;
    xv6_tx_end();
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_dirlink_tx(dp, name, target->inum) < 0){
    xlog.err = 1;
    xv6_tx_end();
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_tx_end() < 0){
    reply_status(req->rcvid, -1);
    return;
  }

  reply_status(req->rcvid, 0);
}

static void
handle_read_common(const struct ipc_request_msg *req, int is_readdir)
{
  struct xv6_inode *xi = xi_find_pinned((uint)req->data[0]);
  if(xi == 0 || (is_readdir && xi->type != T_DIR)){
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

  if(off > xi->size || off + n < off){
    rep.status = 0;
    rep.data[0] = (uint64)off;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(off + n > xi->size)
    n = xi->size - off;

  uint tot = 0;
  uint cur_off = off;
  while(tot < n){
    uint addr = xv6_bmap(xi, cur_off / BSIZE, 0);
    if(addr == 0)
      break;
    struct bbuf *bp = bcache_read(&bc, addr);
    if(bp == 0){
      reply_status(req->rcvid, -1);
      return;
    }
    uint m = min_u(n - tot, BSIZE - (cur_off % BSIZE));
    int rc = ipc_grant_write(req->rcvid, 0, tot, bp->data + (cur_off % BSIZE), m);
    bcache_relse(&bc, bp);
    if(rc != EIPC_OK){
      reply_status(req->rcvid, -1);
      return;
    }
    tot += m;
    cur_off += m;
  }

  rep.status = (int)tot;
  rep.data[0] = (uint64)cur_off;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_write(const struct ipc_request_msg *req)
{
  struct xv6_inode *xi = xi_find_pinned((uint)req->data[0]);
  if(xi == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(req->rcvid, -1);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];

  if(n == 0){
    reply_status(req->rcvid, 0);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < n){
    reply_status(req->rcvid, -1);
    return;
  }
  if(off > xi->size || off + n < off || off + n > MAXFILE * BSIZE){
    reply_status(req->rcvid, -1);
    return;
  }

  const uint max_tx = (uint)(((MAXOPBLOCKS - 1 - 1 - 2) / 2) * BSIZE);
  uint done = 0;

  while(done < n){
    uint n1 = n - done;
    if(n1 > max_tx)
      n1 = max_tx;

    if(xv6_log_begin(&xlog) < 0)
      break;

    uint tot = 0;
    uint cur_off = off + done;
    int copy_err = 0;

    while(tot < n1){
      uint m = min_u(n1 - tot, BSIZE - (cur_off % BSIZE));
      // Copy caller payload BEFORE allocating disk blocks so invalid user
      // buffers cannot leak or mutate disk blocks.
      if(ipc_grant_read(req->rcvid, 0, io_buf, done + tot, m) != EIPC_OK){
        copy_err = 1;
        break;
      }

      uint addr = xv6_bmap(xi, cur_off / BSIZE, 1);
      if(addr == 0)
        break;

      struct bbuf *bp = bcache_read(&bc, addr);
      if(bp == 0)
        break;
      memmove(bp->data + (cur_off % BSIZE), io_buf, m);
      if(xv6_log_write(&xlog, bp) < 0){
        bcache_relse(&bc, bp);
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
        break;
      }
    }

    if(xv6_tx_end() < 0)
      break;

    done += tot;
    if(copy_err || tot != n1)
      break;
  }

  reply_status(req->rcvid, (done > 0) ? (int)done : -1);
}

static void
handle_stat(const struct ipc_request_msg *req)
{
  struct xv6_inode *xi = xi_find_pinned((uint)req->data[0]);
  if(xi == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  rep.data[0] = (uint64)(ushort)xi->type;
  rep.data[1] = (uint64)(ushort)xi->nlink;
  rep.data[2] = (uint64)xi->size;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_trunc(const struct ipc_request_msg *req)
{
  struct xv6_inode *xi = xi_find_pinned((uint)req->data[0]);
  if(xi == 0){
    reply_status(req->rcvid, -1);
    return;
  }

  if(xv6_log_begin(&xlog) < 0){
    reply_status(req->rcvid, -1);
    return;
  }
  int rc = xv6_itrunc_tx(xi);
  if(rc < 0)
    xlog.err = 1;
  if(xv6_tx_end() < 0)
    rc = -1;
  reply_status(req->rcvid, rc);
}

static void
handle_forget(const struct ipc_request_msg *req)
{
  uint inum = (uint)req->data[0];
  uint64 nlookup = req->data[1];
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
  reply_status(req->rcvid, 0);
}

int
main(int argc, char *argv[])
{
  if(argc < 3)
    exit(1);

  recv_cap = atoi(argv[1]);
  blk_cap = atoi(argv[2]);
  if(argc >= 4)
    console_cap = atoi(argv[3]);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY)
      continue;
    if(req.rcvid == 0)
      continue;

    if(req.tag == FS_OP_PING){
      reply_status(req.rcvid, 0);
      continue;
    }
    if(req.tag == FS_OP_MOUNT){
      handle_mount(&req);
      continue;
    }
    if(req.tag < FS_OP_UNMOUNT || req.tag > FS_OP_FORGET){
      reply_status(req.rcvid, EIPC_INVAL);
      continue;
    }

    int src = check_session(&req);
    if(src < 0){
      reply_status(req.rcvid, (req.tag == FS_OP_FORGET) ? 0 : src);
      continue;
    }

    switch(req.tag){
    case FS_OP_UNMOUNT:
      reply_status(req.rcvid, -1);
      break;
    case FS_OP_LOOKUP:
      handle_lookup(&req);
      break;
    case FS_OP_CREATE:
      handle_create_common(&req, (short)req.data[1], 0, 0, (int)req.data[2]);
      break;
    case FS_OP_MKNOD:
      handle_create_common(&req, T_DEVICE, (short)req.data[1], (short)req.data[2], 0);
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

// SPDX-License-Identifier: BSD-2-Clause
//
// User-space LRU block cache library (bcache).
//

#include "kernel/types.h"
#include "kernel/ipc.h"
#include "kernel/blk_abi.h"
#include "user/user.h"
#include "user/bcache.h"

static void
list_unlink(struct bbuf *b)
{
  b->next->prev = b->prev;
  b->prev->next = b->next;
}

static void
list_insert_head(struct bbuf *head, struct bbuf *b)
{
  b->next = head->next;
  b->prev = head;
  head->next->prev = b;
  head->next = b;
}

static void
list_insert_tail(struct bbuf *head, struct bbuf *b)
{
  b->prev = head->prev;
  b->next = head;
  head->prev->next = b;
  head->prev = b;
}

static int
bcache_ipc_io(struct bcache *bc, uint64 blockno, uchar *buf, int is_write)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;

  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = is_write ? BLK_OP_WRITE : BLK_OP_READ;
  req.data[0] = blockno;
  req.data[1] = 1;

  g.va = (uint64)buf;
  g.len = BLK_BSIZE;
  g.flags = is_write ? IPC_GRANT_R : IPC_GRANT_W;

  if(ipc_call_grant(bc->blk_cap, &req, &rep, &g, 1) != EIPC_OK)
    return -1;
  if(rep.status != (int)BLK_BSIZE)
    return -1;
  return 0;
}

static int
bcache_do_io(struct bcache *bc, uint64 blockno, uchar *buf, int is_write)
{
  if(bc->io_fn != 0)
    return bc->io_fn(bc->io_ctx, blockno, buf, is_write);
  if(bc->blk_cap < 0)
    return -1;
  return bcache_ipc_io(bc, blockno, buf, is_write);
}

static int
bcache_init_common(struct bcache *bc, struct bbuf *bufs, uint nbufs)
{
  if(bc == 0 || bufs == 0 || nbufs == 0)
    return -1;

  memset(bc, 0, sizeof(*bc));

  bc->bufs = bufs;
  bc->nbufs = nbufs;
  bc->blk_cap = -1;
  bc->head.prev = &bc->head;
  bc->head.next = &bc->head;

  for(uint i = 0; i < nbufs; i++){
    memset(&bufs[i], 0, sizeof(bufs[i]));
    list_insert_tail(&bc->head, &bufs[i]);
  }

  return 0;
}

int
bcache_init(struct bcache *bc, struct bbuf *bufs, uint nbufs, int blk_cap)
{
  if(blk_cap < 0)
    return -1;
  if(bcache_init_common(bc, bufs, nbufs) < 0)
    return -1;
  bc->blk_cap = blk_cap;
  return 0;
}

int
bcache_init_ops(struct bcache *bc, struct bbuf *bufs, uint nbufs,
                bcache_io_fn io_fn, void *io_ctx)
{
  if(io_fn == 0)
    return -1;
  if(bcache_init_common(bc, bufs, nbufs) < 0)
    return -1;
  bc->io_fn = io_fn;
  bc->io_ctx = io_ctx;
  return 0;
}

struct bbuf *
bcache_get(struct bcache *bc, uint64 blockno)
{
  if(bc == 0 || bc->bufs == 0)
    return 0;

  // 1. Check if blockno is already resident or actively borrowed.
  for(struct bbuf *b = bc->head.next; b != &bc->head; b = b->next){
    if((b->valid || b->refcnt > 0) && b->blockno == blockno){
      b->refcnt++;
      return b;
    }
  }

  // 2. Evict the least-recently-used unreferenced buffer.
  for(struct bbuf *b = bc->head.prev; b != &bc->head; b = b->prev){
    if(b->refcnt == 0){
      b->blockno = blockno;
      b->valid = 0;
      b->refcnt = 1;
      return b;
    }
  }

  return 0;
}

struct bbuf *
bcache_read(struct bcache *bc, uint64 blockno)
{
  struct bbuf *b = bcache_get(bc, blockno);
  if(b == 0)
    return 0;

  if(b->valid){
    bc->hits++;
    return b;
  }

  bc->misses++;
  if(bcache_do_io(bc, blockno, b->data, 0) < 0){
    b->valid = 0;
    bcache_relse(bc, b);
    return 0;
  }

  b->valid = 1;
  return b;
}

int
bcache_write(struct bcache *bc, struct bbuf *b)
{
  if(bc == 0 || bc->bufs == 0 || b == 0 || b->refcnt == 0)
    return -1;

  if(bcache_do_io(bc, b->blockno, b->data, 1) < 0){
    b->valid = 0;
    return -1;
  }

  b->valid = 1;
  bc->writes++;
  return 0;
}

void
bcache_relse(struct bcache *bc, struct bbuf *b)
{
  if(bc == 0 || b == 0 || b->refcnt == 0)
    return;

  b->refcnt--;
  if(b->refcnt == 0){
    list_unlink(b);
    if(b->valid)
      list_insert_head(&bc->head, b);
    else
      list_insert_tail(&bc->head, b);
  }
}

void
bcache_pin(struct bcache *bc, struct bbuf *b)
{
  (void)bc;
  if(b == 0)
    return;
  b->refcnt++;
}

void
bcache_unpin(struct bcache *bc, struct bbuf *b)
{
  bcache_relse(bc, b);
}

int
bcache_read_bytes(struct bcache *bc, uint64 off, uchar *dst, uint64 n)
{
  if(bc == 0 || bc->bufs == 0 || (dst == 0 && n != 0) ||
     n > 0x7fffffffUL || off + n < off)
    return -1;

  uint64 tot = 0;
  while(tot < n){
    uint64 boff = off % BLK_BSIZE;
    uint64 m = BLK_BSIZE - boff;
    if(m > n - tot)
      m = n - tot;

    struct bbuf *b = bcache_read(bc, off / BLK_BSIZE);
    if(b == 0)
      return -1;
    memmove(dst + tot, b->data + boff, (uint)m);
    bcache_relse(bc, b);

    tot += m;
    off += m;
  }
  return (int)tot;
}

int
bcache_write_bytes(struct bcache *bc, uint64 off, const uchar *src, uint64 n)
{
  if(bc == 0 || bc->bufs == 0 || (src == 0 && n != 0) ||
     n > 0x7fffffffUL || off + n < off)
    return -1;

  uint64 tot = 0;
  while(tot < n){
    uint64 boff = off % BLK_BSIZE;
    uint64 m = BLK_BSIZE - boff;
    if(m > n - tot)
      m = n - tot;

    // Skip redundant disk read on full-block aligned overwrites.
    struct bbuf *b;
    if(boff == 0 && m == BLK_BSIZE)
      b = bcache_get(bc, off / BLK_BSIZE);
    else
      b = bcache_read(bc, off / BLK_BSIZE);
    if(b == 0)
      return -1;

    memmove(b->data + boff, src + tot, (uint)m);
    int rc = bcache_write(bc, b);
    bcache_relse(bc, b);
    if(rc < 0)
      return -1;

    tot += m;
    off += m;
  }
  return (int)tot;
}

int
bcache_invalidate(struct bcache *bc)
{
  if(bc == 0 || bc->bufs == 0)
    return -1;

  for(uint i = 0; i < bc->nbufs; i++){
    if(bc->bufs[i].refcnt > 0)
      return -1;
  }

  for(uint i = 0; i < bc->nbufs; i++){
    bc->bufs[i].valid = 0;
    bc->bufs[i].blockno = 0;
  }
  return 0;
}

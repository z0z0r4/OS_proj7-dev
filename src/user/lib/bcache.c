// SPDX-License-Identifier: BSD-2-Clause
//
// User-space LRU block cache library (bcache).
//

#include "kernel/include/types.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"
#include "user/lib/user.h"
#include "user/lib/bcache.h"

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

static inline uint
bcache_hash(uint64 blockno)
{
  return (uint)((blockno ^ (blockno >> 7)) & (BCACHE_HASH_BUCKETS - 1U));
}

static void
hash_insert(struct bcache *bc, struct bbuf *b)
{
  if(b->in_hash)
    return;
  uint h = bcache_hash(b->blockno);
  b->hnext = bc->buckets[h];
  bc->buckets[h] = b;
  b->in_hash = 1;
}

static void
hash_remove(struct bcache *bc, struct bbuf *b)
{
  if(!b->in_hash)
    return;
  uint h = bcache_hash(b->blockno);
  struct bbuf **pp = &bc->buckets[h];
  while(*pp != 0){
    if(*pp == b){
      *pp = b->hnext;
      b->hnext = 0;
      b->in_hash = 0;
      return;
    }
    pp = &(*pp)->hnext;
  }
  b->hnext = 0;
  b->in_hash = 0;
}

static struct bbuf *
find_resident(struct bcache *bc, uint64 blockno)
{
  uint h = bcache_hash(blockno);
  for(struct bbuf *b = bc->buckets[h]; b != 0; b = b->hnext){
    if(b->blockno == blockno)
      return b;
  }
  return 0;
}

static int
bcache_ipc_io_batch(struct bcache *bc, uint64 blockno, uint nblocks,
                    uchar *buf, int is_write)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  struct ipc_grant g;

  if(nblocks == 0 || nblocks > BLK_MAX_IO_BLOCKS)
    return -1;

  uint32 nbytes = (uint32)(nblocks * BLK_BSIZE);
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = is_write ? BLK_OP_WRITE : BLK_OP_READ;
  req.data[0] = blockno;
  req.data[1] = nblocks;

  g.va = (uint64)buf;
  g.len = nbytes;
  g.flags = is_write ? IPC_GRANT_R : IPC_GRANT_W;

  if(ipc_call_grant(bc->blk_cap, &req, &rep, &g, 1) != EIPC_OK)
    return -1;
  if(rep.status != (int)nbytes)
    return -1;
  if(nblocks > 1)
    bc->batch_ios++;
  return 0;
}

static int
bcache_do_io_batch(struct bcache *bc, uint64 blockno, uint nblocks,
                   uchar *buf, int is_write)
{
  if(nblocks == 0 || nblocks > BLK_MAX_IO_BLOCKS)
    return -1;
  if(bc->io_fn != 0){
    for(uint i = 0; i < nblocks; i++){
      if(bc->io_fn(bc->io_ctx, blockno + i, buf + i * BLK_BSIZE, is_write) < 0)
        return -1;
    }
    return 0;
  }
  if(bc->blk_cap < 0)
    return -1;
  return bcache_ipc_io_batch(bc, blockno, nblocks, buf, is_write);
}

static int
bcache_do_io(struct bcache *bc, uint64 blockno, uchar *buf, int is_write)
{
  return bcache_do_io_batch(bc, blockno, 1, buf, is_write);
}

static int
bcache_init_common(struct bcache *bc, struct bbuf *bufs, uint nbufs)
{
  if(bc == 0 || bufs == 0 || nbufs == 0 || nbufs > BCACHE_MAX_BUFS)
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
  struct bbuf *b = find_resident(bc, blockno);
  if(b != 0){
    b->refcnt++;
    return b;
  }

  // 2. Evict the least-recently-used unreferenced buffer.
  // Invariant: any buffer with dirty == 1 stays valid == 1 so RAM retains
  // the latest unflushed payload; if flushing the tail fails, skip it rather
  // than head-of-line blocking eviction of clean buffers.
  for(b = bc->head.prev; b != &bc->head; b = b->prev){
    if(b->refcnt == 0){
      if(b->dirty){
        if(bcache_do_io(bc, b->blockno, b->data, 1) < 0){
          b->valid = 1;
          continue;
        }
        b->dirty = 0;
        bc->writes++;
      }
      hash_remove(bc, b);
      b->blockno = blockno;
      b->valid = 0;
      b->dirty = 0;
      b->refcnt = 1;
      hash_insert(bc, b);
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
    // Preserve valid == 1 on dirty buffers (dirty => valid); invalidate only
    // non-dirty direct-write buffers so subsequent reads reload from disk.
    if(!b->dirty)
      b->valid = 0;
    return -1;
  }

  b->valid = 1;
  b->dirty = 0;
  bc->writes++;
  return 0;
}

int
bcache_mark_dirty(struct bcache *bc, struct bbuf *b)
{
  if(bc == 0 || bc->bufs == 0 || b == 0 || b->refcnt == 0)
    return -1;

  b->valid = 1;
  b->dirty = 1;
  return 0;
}

int
bcache_flush(struct bcache *bc)
{
  if(bc == 0 || bc->bufs == 0)
    return -1;

  int flushed_any = 0;

  for(;;){
    uint n = 0;
    for(uint i = 0; i < bc->nbufs && n < BCACHE_MAX_BUFS; i++){
      if(bc->bufs[i].dirty)
        bc->flush_list[n++] = &bc->bufs[i];
    }
    if(n == 0)
      break;

    // Insertion sort dirty pointers by ascending blockno for contiguous batching.
    for(uint i = 1; i < n; i++){
      struct bbuf *key = bc->flush_list[i];
      uint j = i;
      while(j > 0 && bc->flush_list[j - 1]->blockno > key->blockno){
        bc->flush_list[j] = bc->flush_list[j - 1];
        j--;
      }
      bc->flush_list[j] = key;
    }

    for(uint i = 0; i < n; ){
      uint run = 1;
      uint64 start_blk = bc->flush_list[i]->blockno;
      while(i + run < n && run < BLK_MAX_IO_BLOCKS &&
            bc->flush_list[i + run]->blockno == start_blk + run)
        run++;

      int rc;
      if(run == 1){
        rc = bcache_do_io(bc, start_blk, bc->flush_list[i]->data, 1);
      } else {
        for(uint k = 0; k < run; k++)
          memmove(bc->io_stage + k * BLK_BSIZE,
                  bc->flush_list[i + k]->data, BLK_BSIZE);
        rc = bcache_do_io_batch(bc, start_blk, run, bc->io_stage, 1);
      }

      if(rc < 0){
        // Keep dirty buffers valid so unflushed RAM state is never overwritten
        // with stale disk contents; callers mark faulted and invalidate on reset.
        return -1;
      }

      for(uint k = 0; k < run; k++){
        bc->flush_list[i + k]->valid = 1;
        bc->flush_list[i + k]->dirty = 0;
      }
      bc->writes += run;
      flushed_any = 1;
      i += run;
    }
  }

  if(flushed_any)
    bc->flushes++;
  return 0;
}

int
bcache_write_contig(struct bcache *bc, uint64 start_blk,
                    const uchar *src, uint nblocks)
{
  if(bc == 0 || bc->bufs == 0 || (src == 0 && nblocks != 0))
    return -1;

  uint done = 0;
  while(done < nblocks){
    uint run = nblocks - done;
    if(run > BLK_MAX_IO_BLOCKS)
      run = BLK_MAX_IO_BLOCKS;

    uint64 blk = start_blk + done;
    uchar *payload = (uchar *)(src + (uint64)done * BLK_BSIZE);
    if(bcache_do_io_batch(bc, blk, run, payload, 1) < 0){
      for(uint k = 0; k < run; k++){
        struct bbuf *b = find_resident(bc, blk + k);
        if(b != 0){
          b->valid = 0;
          b->dirty = 0;
          if(b->refcnt == 0){
            hash_remove(bc, b);
            list_unlink(b);
            list_insert_tail(&bc->head, b);
          }
        }
      }
      return -1;
    }

    for(uint k = 0; k < run; k++){
      struct bbuf *b = find_resident(bc, blk + k);
      if(b != 0){
        memmove(b->data, payload + k * BLK_BSIZE, BLK_BSIZE);
        b->valid = 1;
        b->dirty = 0;
      }
    }
    bc->writes += run;
    done += run;
  }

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
    if(b->valid || b->dirty){
      list_insert_head(&bc->head, b);
    } else {
      hash_remove(bc, b);
      list_insert_tail(&bc->head, b);
    }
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
    uint64 blk = off / BLK_BSIZE;
    uint64 boff = off % BLK_BSIZE;
    uint64 m = BLK_BSIZE - boff;
    if(m > n - tot)
      m = n - tot;

    struct bbuf *b = bcache_read(bc, blk);
    if(b == 0)
      return -1;
    memmove(dst + tot, b->data + boff, (uint)m);
    bcache_relse(bc, b);

    tot += m;
    off += m;
  }
  return (int)tot;
}

static int
bcache_write_bytes_common(struct bcache *bc, uint64 off, const uchar *src,
                          uint64 n, int sync)
{
  if(bc == 0 || bc->bufs == 0 || (src == 0 && n != 0) ||
     n > 0x7fffffffUL || off + n < off)
    return -1;

  uint64 tot = 0;
  while(tot < n){
    uint64 blk = off / BLK_BSIZE;
    uint64 boff = off % BLK_BSIZE;
    uint64 m = BLK_BSIZE - boff;
    if(m > n - tot)
      m = n - tot;

    // Skip redundant disk read on full-block aligned overwrites.
    struct bbuf *b;
    if(boff == 0 && m == BLK_BSIZE)
      b = bcache_get(bc, blk);
    else
      b = bcache_read(bc, blk);
    if(b == 0)
      return -1;

    memmove(b->data + boff, src + tot, (uint)m);
    int rc = sync ? bcache_write(bc, b) : bcache_mark_dirty(bc, b);
    bcache_relse(bc, b);
    if(rc < 0)
      return -1;

    tot += m;
    off += m;
  }
  return (int)tot;
}

int
bcache_write_bytes(struct bcache *bc, uint64 off, const uchar *src, uint64 n)
{
  return bcache_write_bytes_common(bc, off, src, n, 1);
}

int
bcache_write_bytes_dirty(struct bcache *bc, uint64 off, const uchar *src, uint64 n)
{
  return bcache_write_bytes_common(bc, off, src, n, 0);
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

  memset(bc->buckets, 0, sizeof(bc->buckets));
  for(uint i = 0; i < bc->nbufs; i++){
    bc->bufs[i].valid = 0;
    bc->bufs[i].dirty = 0;
    bc->bufs[i].in_hash = 0;
    bc->bufs[i].hnext = 0;
    bc->bufs[i].blockno = 0;
  }
  return 0;
}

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
  bc->event_cap = -1;
  bc->pipe_cap = -1;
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

void
bcache_attach_async(struct bcache *bc, int event_cap, int pipe_cap)
{
  if(bc == 0)
    return;
  bc->event_cap = event_cap;
  bc->pipe_cap = pipe_cap;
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
    if(b->refcnt == 0 && b->io_state == B_IDLE){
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
      b->io_state = B_IDLE;
      b->io_cookie = 0;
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

  if(b->io_state != B_IDLE){
    bcache_relse(bc, b);
    return 0;
  }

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

static uint64
bcache_next_cookie(struct bcache *bc, struct bbuf *b)
{
  uint64 seq = ++bc->async_seq;
  if(seq == 0)
    seq = ++bc->async_seq;
  uint idx = (uint)(b - bc->bufs);
  return (seq << 8) | (uint64)(idx & 0xffU);
}

static struct bbuf *
find_clean_evictable(struct bcache *bc)
{
  for(struct bbuf *b = bc->head.prev; b != &bc->head; b = b->prev){
    if(b->refcnt == 0 && !b->dirty && b->io_state == B_IDLE)
      return b;
  }
  return 0;
}

static int
submit_async_read_slot(struct bcache *bc, struct bbuf *b, uint64 blockno)
{
  struct ipc_request_msg req;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  req.tag = BLK_OP_READ;
  req.data[0] = blockno;
  req.data[1] = 1;

  g.va = (uint64)b->data;
  g.len = BLK_BSIZE;
  g.flags = IPC_GRANT_W;

  hash_remove(bc, b);
  b->blockno = blockno;
  b->valid = 0;
  b->dirty = 0;
  b->io_state = B_READING;
  b->io_cookie = bcache_next_cookie(bc, b);
  b->refcnt = 1;
  hash_insert(bc, b);

  int rc = ipc_acall(bc->blk_cap, bc->event_cap, b->io_cookie, &req, &g, 1);
  if(rc != EIPC_OK){
    hash_remove(bc, b);
    b->io_state = B_IDLE;
    b->io_cookie = 0;
    b->valid = 0;
    b->refcnt = 0;
    list_unlink(b);
    list_insert_tail(&bc->head, b);
    return rc;
  }

  bc->misses++;
  bc->async_reads++;
  bc->inflight_reads++;
  return EIPC_OK;
}

struct bbuf *
bcache_try_read(struct bcache *bc, uint64 blockno, int *status_out)
{
  if(status_out)
    *status_out = -1;
  if(bc == 0 || bc->bufs == 0)
    return 0;

  struct bbuf *b = find_resident(bc, blockno);
  if(b != 0){
    if(b->io_state == B_READING){
      if(status_out)
        *status_out = 1;
      return 0;
    }
    if(b->io_state == B_ERROR){
      if(status_out)
        *status_out = -1;
      return 0;
    }
    if(b->valid){
      b->refcnt++;
      bc->hits++;
      if(status_out)
        *status_out = 0;
      return b;
    }
  }

  if(bc->event_cap < 0 || bc->io_fn != 0){
    struct bbuf *sb = bcache_read(bc, blockno);
    if(status_out)
      *status_out = (sb != 0) ? 0 : -1;
    return sb;
  }

  if(bc->inflight_reads >= BCACHE_PIPE_SLOTS){
    if(status_out)
      *status_out = 1;
    return 0;
  }

  struct bbuf *victim = (b != 0 && b->refcnt == 0 && !b->dirty && b->io_state == B_IDLE)
                        ? b : find_clean_evictable(bc);
  if(victim == 0){
    if(bc->inflight_reads > 0){
      if(status_out)
        *status_out = 1;
      return 0;
    }
    struct bbuf *sb = bcache_read(bc, blockno);
    if(status_out)
      *status_out = (sb != 0) ? 0 : -1;
    return sb;
  }

  int rc = submit_async_read_slot(bc, victim, blockno);
  if(rc == EIPC_OK){
    if(status_out)
      *status_out = 1;
    return 0;
  }
  if(rc == EIPC_BUSY && bc->inflight_reads > 0){
    if(status_out)
      *status_out = 1;
    return 0;
  }
  if(status_out)
    *status_out = -1;
  return 0;
}

void
bcache_prefetch(struct bcache *bc, uint64 blockno)
{
  if(bc == 0 || bc->bufs == 0 || bc->event_cap < 0 || bc->io_fn != 0)
    return;
  if(bc->inflight_reads >= BCACHE_PIPE_SLOTS)
    return;
  if(find_resident(bc, blockno) != 0)
    return;
  struct bbuf *victim = find_clean_evictable(bc);
  if(victim == 0)
    return;
  (void)submit_async_read_slot(bc, victim, blockno);
}

int
bcache_complete_async(struct bcache *bc, const struct ipc_async_done *done)
{
  if(bc == 0 || bc->bufs == 0 || done == 0 || done->cookie == 0)
    return 0;
  uint idx = (uint)(done->cookie & 0xffULL);
  if(idx >= bc->nbufs)
    return 0;
  struct bbuf *b = &bc->bufs[idx];
  if(b->io_state != B_READING || b->io_cookie != done->cookie)
    return 0;

  if(bc->inflight_reads > 0)
    bc->inflight_reads--;
  b->io_cookie = 0;

  if(done->ipc_ret == EIPC_OK && done->reply.status == (int)BLK_BSIZE){
    b->valid = 1;
    b->io_state = B_IDLE;
    bcache_relse(bc, b);
    return 1;
  }

  // Keep slot pinned in hash as B_ERROR during this wakeup pass so parked
  // waiters immediately observe I/O failure instead of looping on retries.
  b->valid = 0;
  b->io_state = B_ERROR;
  return -1;
}

void
bcache_clear_errors(struct bcache *bc)
{
  if(bc == 0 || bc->bufs == 0)
    return;
  for(uint i = 0; i < bc->nbufs; i++){
    if(bc->bufs[i].io_state == B_ERROR){
      bc->bufs[i].io_state = B_IDLE;
      bc->bufs[i].valid = 0;
      bcache_relse(bc, &bc->bufs[i]);
    }
  }
}

uint
bcache_inflight_count(const struct bcache *bc)
{
  return (bc != 0) ? bc->inflight_reads : 0;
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

static int
bcache_pipe_reap(int pipe_cap, struct ipc_async_done *done, int max_n)
{
  int n = ipc_areap(pipe_cap, done, max_n);
  if(n != 0)
    return n;
  for(;;){
    struct ipc_request_msg ev;
    int rc = ipc_recv(pipe_cap, &ev);
    if(rc != EIPC_OK)
      return rc;
    n = ipc_areap(pipe_cap, done, max_n);
    if(n != 0)
      return n;
  }
}

static int
bcache_flush_pipelined(struct bcache *bc, uint n, int *flushed_any_io)
{
  struct {
    int    active;
    uint   first_idx;
    uint   run;
    uint32 nbytes;
  } slots[BCACHE_PIPE_SLOTS];
  memset(slots, 0, sizeof(slots));

  struct ipc_async_done done[BCACHE_PIPE_SLOTS];
  uint next_i = 0;
  uint inflight = 0;
  int had_err = 0;

  while((next_i < n && !had_err) || inflight > 0){
    while(next_i < n && !had_err && inflight < BCACHE_PIPE_SLOTS){
      uint s = 0;
      while(s < BCACHE_PIPE_SLOTS && slots[s].active)
        s++;
      if(s >= BCACHE_PIPE_SLOTS)
        break;

      uint run = 1;
      uint64 start_blk = bc->flush_list[next_i]->blockno;
      while(next_i + run < n && run < BLK_MAX_IO_BLOCKS &&
            bc->flush_list[next_i + run]->blockno == start_blk + run)
        run++;

      uchar *payload;
      if(run == 1){
        payload = bc->flush_list[next_i]->data;
      } else {
        payload = bc->io_stage[s];
        for(uint k = 0; k < run; k++)
          memmove(payload + k * BLK_BSIZE,
                  bc->flush_list[next_i + k]->data, BLK_BSIZE);
      }

      uint32 nbytes = (uint32)(run * BLK_BSIZE);
      struct ipc_request_msg req;
      struct ipc_grant g;
      memset(&req, 0, sizeof(req));
      req.tag = BLK_OP_WRITE;
      req.data[0] = start_blk;
      req.data[1] = run;
      g.va = (uint64)payload;
      g.len = nbytes;
      g.flags = IPC_GRANT_R;

      int rc = ipc_acall(bc->blk_cap, bc->pipe_cap, (uint64)(s + 1), &req, &g, 1);
      if(rc == EIPC_OK){
        slots[s].active = 1;
        slots[s].first_idx = next_i;
        slots[s].run = run;
        slots[s].nbytes = nbytes;
        inflight++;
        next_i += run;
      } else if(rc == EIPC_BUSY && inflight > 0){
        break;
      } else {
        had_err = 1;
        break;
      }
    }

    if(inflight == 0)
      break;

    int nr = bcache_pipe_reap(bc->pipe_cap, done, (int)BCACHE_PIPE_SLOTS);
    if(nr <= 0){
      had_err = 1;
      break;
    }
    for(int d = 0; d < nr; d++){
      uint s = (done[d].cookie > 0) ? (uint)(done[d].cookie - 1) : BCACHE_PIPE_SLOTS;
      if(s >= BCACHE_PIPE_SLOTS || !slots[s].active)
        continue;
      uint first_idx = slots[s].first_idx;
      uint run = slots[s].run;
      uint32 nbytes = slots[s].nbytes;
      slots[s].active = 0;
      inflight--;

      if(done[d].ipc_ret != EIPC_OK || done[d].reply.status != (int)nbytes){
        // Keep dirty buffers valid so unflushed RAM state is never overwritten
        // with stale disk contents; callers mark faulted and invalidate on reset.
        had_err = 1;
      } else {
        for(uint k = 0; k < run; k++){
          bc->flush_list[first_idx + k]->valid = 1;
          bc->flush_list[first_idx + k]->dirty = 0;
        }
        bc->writes += run;
        bc->async_pipe_writes++;
        if(run > 1)
          bc->batch_ios++;
        *flushed_any_io = 1;
      }
    }
  }

  return had_err ? -1 : 0;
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

    if(bc->io_fn == 0 && bc->pipe_cap >= 0){
      if(bcache_flush_pipelined(bc, n, &flushed_any) < 0)
        return -1;
      continue;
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
          memmove(bc->io_stage[0] + k * BLK_BSIZE,
                  bc->flush_list[i + k]->data, BLK_BSIZE);
        rc = bcache_do_io_batch(bc, start_blk, run, bc->io_stage[0], 1);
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

static void
bcache_apply_write_run_coherency(struct bcache *bc, uint64 blk, uint run,
                                 const uchar *payload, int ok)
{
  if(!ok){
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
    return;
  }

  for(uint k = 0; k < run; k++){
    struct bbuf *b = find_resident(bc, blk + k);
    if(b != 0){
      memmove(b->data, payload + (uint64)k * BLK_BSIZE, BLK_BSIZE);
      b->valid = 1;
      b->dirty = 0;
    }
  }
}

int
bcache_write_runs(struct bcache *bc, const struct bcache_write_run *runs,
                  uint nruns)
{
  if(bc == 0 || bc->bufs == 0 || (runs == 0 && nruns != 0))
    return -1;
  if(nruns == 0)
    return 0;

  for(uint i = 0; i < nruns; i++){
    if(runs[i].nblocks == 0 || runs[i].nblocks > BLK_MAX_IO_BLOCKS ||
       runs[i].src == 0)
      return -1;
  }

  if(bc->io_fn != 0 || bc->pipe_cap < 0 || nruns == 1){
    for(uint i = 0; i < nruns; i++){
      uint64 blk = runs[i].start_blk;
      uint run = runs[i].nblocks;
      uchar *payload = (uchar *)runs[i].src;
      if(bcache_do_io_batch(bc, blk, run, payload, 1) < 0){
        bcache_apply_write_run_coherency(bc, blk, run, payload, 0);
        return -1;
      }
      bcache_apply_write_run_coherency(bc, blk, run, payload, 1);
      bc->writes += run;
    }
    return 0;
  }

  struct {
    int    active;
    uint   run_idx;
    uint32 nbytes;
  } slots[BCACHE_PIPE_SLOTS];
  memset(slots, 0, sizeof(slots));

  struct ipc_async_done done[BCACHE_PIPE_SLOTS];
  uint next_r = 0;
  uint inflight = 0;
  int had_err = 0;

  while((next_r < nruns && !had_err) || inflight > 0){
    while(next_r < nruns && !had_err && inflight < BCACHE_PIPE_SLOTS){
      uint s = 0;
      while(s < BCACHE_PIPE_SLOTS && slots[s].active)
        s++;
      if(s >= BCACHE_PIPE_SLOTS)
        break;

      const struct bcache_write_run *r = &runs[next_r];
      uint32 nbytes = (uint32)(r->nblocks * BLK_BSIZE);
      struct ipc_request_msg req;
      struct ipc_grant g;
      memset(&req, 0, sizeof(req));
      req.tag = BLK_OP_WRITE;
      req.data[0] = r->start_blk;
      req.data[1] = r->nblocks;
      g.va = (uint64)r->src;
      g.len = nbytes;
      g.flags = IPC_GRANT_R;

      int rc = ipc_acall(bc->blk_cap, bc->pipe_cap, (uint64)(s + 1), &req, &g, 1);
      if(rc == EIPC_OK){
        slots[s].active = 1;
        slots[s].run_idx = next_r;
        slots[s].nbytes = nbytes;
        inflight++;
        next_r++;
      } else if(rc == EIPC_BUSY && inflight > 0){
        break;
      } else {
        had_err = 1;
        break;
      }
    }

    if(inflight == 0)
      break;

    int nr = bcache_pipe_reap(bc->pipe_cap, done, (int)BCACHE_PIPE_SLOTS);
    if(nr <= 0){
      had_err = 1;
      break;
    }
    for(int d = 0; d < nr; d++){
      uint s = (done[d].cookie > 0) ? (uint)(done[d].cookie - 1) : BCACHE_PIPE_SLOTS;
      if(s >= BCACHE_PIPE_SLOTS || !slots[s].active)
        continue;
      const struct bcache_write_run *r = &runs[slots[s].run_idx];
      uint32 nbytes = slots[s].nbytes;
      slots[s].active = 0;
      inflight--;

      if(done[d].ipc_ret != EIPC_OK || done[d].reply.status != (int)nbytes){
        bcache_apply_write_run_coherency(bc, r->start_blk, r->nblocks, r->src, 0);
        had_err = 1;
      } else {
        bcache_apply_write_run_coherency(bc, r->start_blk, r->nblocks, r->src, 1);
        bc->writes += r->nblocks;
        bc->async_pipe_writes++;
        if(r->nblocks > 1)
          bc->batch_ios++;
      }
    }
  }

  return had_err ? -1 : 0;
}

int
bcache_write_contig(struct bcache *bc, uint64 start_blk,
                    const uchar *src, uint nblocks)
{
  if(bc == 0 || bc->bufs == 0 || (src == 0 && nblocks != 0))
    return -1;
  if(nblocks == 0)
    return 0;

  // Slice into BLK_MAX_IO_BLOCKS runs and delegate to bcache_write_runs()
  // so multi-batch contiguous writes pipeline up to BCACHE_PIPE_SLOTS deep.
  uint done = 0;
  while(done < nblocks){
    struct bcache_write_run runs[BCACHE_PIPE_SLOTS];
    uint nruns = 0;
    while(done < nblocks && nruns < BCACHE_PIPE_SLOTS){
      uint run = nblocks - done;
      if(run > BLK_MAX_IO_BLOCKS)
        run = BLK_MAX_IO_BLOCKS;
      runs[nruns].start_blk = start_blk + done;
      runs[nruns].nblocks = run;
      runs[nruns].src = src + (uint64)done * BLK_BSIZE;
      nruns++;
      done += run;
    }
    if(bcache_write_runs(bc, runs, nruns) < 0)
      return -1;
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
  if(bc == 0 || bc->bufs == 0 || bc->inflight_reads > 0)
    return -1;

  for(uint i = 0; i < bc->nbufs; i++){
    if(bc->bufs[i].refcnt > 0 || bc->bufs[i].io_state != B_IDLE)
      return -1;
  }

  memset(bc->buckets, 0, sizeof(bc->buckets));
  for(uint i = 0; i < bc->nbufs; i++){
    bc->bufs[i].valid = 0;
    bc->bufs[i].dirty = 0;
    bc->bufs[i].in_hash = 0;
    bc->bufs[i].io_state = B_IDLE;
    bc->bufs[i].io_cookie = 0;
    bc->bufs[i].hnext = 0;
    bc->bufs[i].blockno = 0;
  }
  return 0;
}

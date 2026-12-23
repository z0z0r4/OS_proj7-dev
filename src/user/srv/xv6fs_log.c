// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space physical redo-log (WAL) engine for xv6fsd.
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/fs.h"
#include "user/lib/user.h"
#include "user/lib/bcache.h"
#include "user/srv/xv6fs_log.h"

static void
unpin_range(struct xv6_log *lg, int from_idx, int invalidate)
{
  for(int i = from_idx; i < lg->lh.n; i++){
    struct bbuf *b = bcache_get(lg->bc, (uint64)(uint)lg->lh.block[i]);
    if(b == 0)
      continue;
    if(invalidate)
      b->valid = 0;
    bcache_unpin(lg->bc, b);
    bcache_relse(lg->bc, b);
  }
}

// WAL may only target metadata/data blocks >= 2 (never boot/superblock),
// outside the on-disk log region [start, start + nlog), within fssize and INT_MAX.
static int
xv6_log_bno_valid(const struct xv6_log *lg, uint64 bno)
{
  if(bno < 2 || bno >= lg->fssize || bno > 0x7fffffffULL)
    return 0;
  if(bno >= lg->start && bno < lg->start + lg->nlog)
    return 0;
  return 1;
}

static int
read_head(struct xv6_log *lg)
{
  struct bbuf *buf = bcache_read(lg->bc, lg->start);
  if(buf == 0)
    return -1;

  struct xv6_logheader *lh = (struct xv6_logheader *)buf->data;
  int n = lh->n;
  if(n < 0 || n > LOGBLOCKS || (uint)n >= lg->nlog){
    bcache_relse(lg->bc, buf);
    return -1;
  }

  for(int i = 0; i < n; i++){
    int bno = lh->block[i];
    if(bno < 0 || !xv6_log_bno_valid(lg, (uint64)(uint)bno)){
      bcache_relse(lg->bc, buf);
      return -1;
    }
    lg->lh.block[i] = bno;
  }
  lg->lh.n = n;
  bcache_relse(lg->bc, buf);
  return 0;
}

static int
write_head(struct xv6_log *lg)
{
  struct bbuf *buf = bcache_get(lg->bc, lg->start);
  if(buf == 0)
    return -1;

  memset(buf->data, 0, BSIZE);
  struct xv6_logheader *hb = (struct xv6_logheader *)buf->data;
  hb->n = lg->lh.n;
  for(int i = 0; i < lg->lh.n; i++)
    hb->block[i] = lg->lh.block[i];

  int rc = bcache_write(lg->bc, buf);
  bcache_relse(lg->bc, buf);
  return rc;
}

// Static batch buffer for contiguous WAL log writes (off the 4 KiB user stack).
static uchar log_io_batch[BLK_MAX_IO_BLOCKS * BSIZE];

static int
write_log(struct xv6_log *lg)
{
  int tail = 0;
  while(tail < lg->lh.n){
    uint run = (uint)(lg->lh.n - tail);
    if(run > BLK_MAX_IO_BLOCKS)
      run = BLK_MAX_IO_BLOCKS;

    for(uint k = 0; k < run; k++){
      struct bbuf *from = bcache_read(lg->bc, (uint64)(uint)lg->lh.block[tail + (int)k]);
      if(from == 0)
        return -1;
      memmove(log_io_batch + (uint64)k * BSIZE, from->data, BSIZE);
      bcache_relse(lg->bc, from);
    }

    if(bcache_write_contig(lg->bc, (uint64)(lg->start + (uint)tail + 1),
                           log_io_batch, run) < 0)
      return -1;

    tail += (int)run;
  }
  return 0;
}

static int
install_trans(struct xv6_log *lg, int recovering)
{
  struct bbuf *dbufs[BLK_MAX_IO_BLOCKS];
  for(int tail = 0; tail < lg->lh.n; ){
    uint64 start_blk = (uint64)(uint)lg->lh.block[tail];
    uint run = 1;
    while(tail + (int)run < lg->lh.n && run < BLK_MAX_IO_BLOCKS &&
          (uint64)(uint)lg->lh.block[tail + (int)run] == start_blk + run)
      run++;

    uint got = 0;
    int fail = 0;
    for(; got < run; got++){
      struct bbuf *dbuf = bcache_get(lg->bc, start_blk + got);
      if(dbuf == 0){
        fail = 1;
        break;
      }
      dbufs[got] = dbuf;
      if(recovering || !dbuf->valid){
        struct bbuf *lbuf = bcache_read(lg->bc, (uint64)(lg->start + (uint)tail + 1 + got));
        if(lbuf == 0){
          got++;
          fail = 1;
          break;
        }
        memmove(dbuf->data, lbuf->data, BSIZE);
        bcache_relse(lg->bc, lbuf);
      }
      memmove(log_io_batch + (uint64)got * BSIZE, dbuf->data, BSIZE);
    }
    if(fail){
      for(uint j = 0; j < got; j++)
        bcache_relse(lg->bc, dbufs[j]);
      if(!recovering)
        unpin_range(lg, tail, 1);
      return -1;
    }

    int rc = bcache_write_contig(lg->bc, start_blk, log_io_batch, run);
    for(uint k = 0; k < run; k++){
      if(!recovering)
        bcache_unpin(lg->bc, dbufs[k]);
      bcache_relse(lg->bc, dbufs[k]);
    }
    if(rc < 0){
      if(!recovering)
        unpin_range(lg, tail + (int)run, 1);
      return -1;
    }
    tail += (int)run;
  }
  return 0;
}

int
xv6_log_init(struct xv6_log *lg, struct bcache *bc,
             const struct superblock *sb)
{
  if(lg == 0 || bc == 0 || sb == 0)
    return -1;
  if(sb->nlog < 2 || sb->logstart >= sb->size ||
     sb->nlog > sb->size - sb->logstart)
    return -1;

  memset(lg, 0, sizeof(*lg));
  lg->bc = bc;
  lg->start = sb->logstart;
  lg->nlog = sb->nlog;
  lg->fssize = sb->size;

  if(read_head(lg) < 0)
    return -1;
  if(lg->lh.n > 0){
    if(install_trans(lg, 1) < 0)
      return -1;
  }
  lg->lh.n = 0;
  if(write_head(lg) < 0)
    return -1;
  return 0;
}

int
xv6_log_recover_pending(struct xv6_log *lg)
{
  if(lg == 0 || !lg->needs_recover)
    return 0;
  bcache_invalidate(lg->bc);
  if(read_head(lg) < 0)
    return -1;
  if(lg->lh.n > 0){
    if(install_trans(lg, 1) < 0)
      return -1;
  }
  lg->lh.n = 0;
  if(write_head(lg) < 0)
    return -1;
  lg->needs_recover = 0;
  return 0;
}

int
xv6_log_begin(struct xv6_log *lg)
{
  if(lg == 0 || lg->active)
    return -1;
  if(lg->needs_recover && xv6_log_recover_pending(lg) < 0)
    return -1;
  lg->active = 1;
  lg->err = 0;
  lg->lh.n = 0;
  return 0;
}

int
xv6_log_write(struct xv6_log *lg, struct bbuf *b)
{
  if(lg == 0 || !lg->active || b == 0 || !xv6_log_bno_valid(lg, b->blockno)){
    if(lg)
      lg->err = 1;
    if(b)
      b->valid = 0;
    return -1;
  }

  int bno = (int)b->blockno;
  for(int i = 0; i < lg->lh.n; i++){
    if(lg->lh.block[i] == bno)
      return 0;
  }

  if(lg->lh.n >= LOGBLOCKS || (uint)lg->lh.n >= lg->nlog - 1){
    lg->err = 1;
    b->valid = 0;
    return -1;
  }

  lg->lh.block[lg->lh.n++] = bno;
  bcache_pin(lg->bc, b);
  return 0;
}

int
xv6_log_end(struct xv6_log *lg)
{
  if(lg == 0 || !lg->active)
    return -1;

  int rc = 0;
  if(lg->err){
    unpin_range(lg, 0, 1);
    lg->lh.n = 0;
    lg->active = 0;
    return -1;
  }

  if(lg->lh.n > 0){
    if(write_log(lg) < 0){
      unpin_range(lg, 0, 1);
      lg->lh.n = 0;
      lg->active = 0;
      return -1;
    }
    if(write_head(lg) < 0){
      // Release WAL pins first so bcache_invalidate() succeeds; mark recovery
      // pending in case the commit header reached disk before the failure.
      unpin_range(lg, 0, 1);
      lg->needs_recover = 1;
      bcache_invalidate(lg->bc);
      lg->lh.n = 0;
      lg->active = 0;
      return -1;
    }
    if(install_trans(lg, 0) < 0){
      lg->needs_recover = 1;
      bcache_invalidate(lg->bc);
      lg->lh.n = 0;
      lg->active = 0;
      return -1;
    }
    lg->lh.n = 0;
    if(write_head(lg) < 0){
      lg->needs_recover = 1;
      rc = -1;
    }
  }

  lg->active = 0;
  return rc;
}

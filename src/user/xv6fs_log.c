// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space physical redo-log (WAL) engine for xv6fsd.
//

#include "kernel/types.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "include/fs.h"
#include "user/user.h"
#include "user/bcache.h"
#include "user/xv6fs_log.h"

static char *
append_str(char *p, char *end, const char *s)
{
  while(*s && p + 1 < end)
    *p++ = *s++;
  *p = '\0';
  return p;
}

static char *
append_int(char *p, char *end, int val)
{
  char tmp[16];
  int n = 0;
  uint x;

  if(val < 0){
    if(p + 1 < end)
      *p++ = '-';
    x = (uint)(-(long long)val);
  } else {
    x = (uint)val;
  }

  do {
    tmp[n++] = (char)('0' + (x % 10));
    x /= 10;
  } while(x != 0 && n < (int)sizeof(tmp));

  while(--n >= 0 && p + 1 < end)
    *p++ = tmp[n];
  *p = '\0';
  return p;
}

static void
emit_recover_msg(struct xv6_log *lg, int tail, int dst)
{
  if(lg->msg_fn == 0)
    return;
  char buf[64];
  char *p = buf;
  char *end = buf + sizeof(buf);
  p = append_str(p, end, "recovering tail ");
  p = append_int(p, end, tail);
  p = append_str(p, end, " dst ");
  p = append_int(p, end, dst);
  p = append_str(p, end, "\n");
  lg->msg_fn(buf);
}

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
    if(bno < 0 || (uint)bno >= lg->fssize){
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
  for(int tail = 0; tail < lg->lh.n; tail++){
    if(recovering)
      emit_recover_msg(lg, tail, lg->lh.block[tail]);

    struct bbuf *dbuf = bcache_get(lg->bc, (uint64)(uint)lg->lh.block[tail]);
    if(dbuf == 0){
      if(!recovering)
        unpin_range(lg, tail, 1);
      return -1;
    }

    if(recovering || !dbuf->valid){
      struct bbuf *lbuf = bcache_read(lg->bc, (uint64)(lg->start + (uint)tail + 1));
      if(lbuf == 0){
        bcache_relse(lg->bc, dbuf);
        if(!recovering)
          unpin_range(lg, tail, 1);
        return -1;
      }
      memmove(dbuf->data, lbuf->data, BSIZE);
      bcache_relse(lg->bc, lbuf);
    }

    int rc = bcache_write(lg->bc, dbuf);
    if(!recovering)
      bcache_unpin(lg->bc, dbuf);
    bcache_relse(lg->bc, dbuf);
    if(rc < 0){
      if(!recovering)
        unpin_range(lg, tail + 1, 1);
      return -1;
    }
  }
  return 0;
}

int
xv6_log_init(struct xv6_log *lg, struct bcache *bc,
             const struct superblock *sb, xv6_log_msg_fn msg_fn)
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
  lg->msg_fn = msg_fn;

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
  if(lg == 0 || !lg->active || b == 0 || b->blockno >= lg->fssize){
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
      unpin_range(lg, 0, 1);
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

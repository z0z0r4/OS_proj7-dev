// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space physical redo-log (WAL) engine for xv6fsd.
// Built on top of the user-space LRU block cache (bcache.c).
//
// Preserves strict 4-step WAL commit ordering:
//   1. log_write(): pin modified blocks in bcache (never flush home early)
//   2. write_log(): synchronously write pinned blocks to on-disk log area
//   3. write_head(): synchronously write log header (commit point)
//   4. install_trans(): synchronously copy log blocks to home & unpin,
//      then clear log header via write_head()
//

#ifndef _USER_XV6FS_LOG_H_
#define _USER_XV6FS_LOG_H_

#include "kernel/types.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "user/bcache.h"

struct superblock;

struct xv6_logheader {
  int n;
  int block[LOGBLOCKS];
};

_Static_assert(sizeof(struct xv6_logheader) < BLK_BSIZE,
               "xv6_logheader must fit in one block");

typedef void (*xv6_log_msg_fn)(const char *msg);

struct xv6_log {
  struct bcache *bc;
  uint           start;
  uint           nlog;
  uint           fssize;
  int            active;
  int            err;
  int            needs_recover;
  xv6_log_msg_fn msg_fn;
  struct xv6_logheader lh;
};

// Validate superblock log geometry and replay any committed WAL transaction.
// Returns 0 on success, -1 on corrupt on-disk header or I/O failure.
int xv6_log_init(struct xv6_log *lg, struct bcache *bc,
                 const struct superblock *sb, xv6_log_msg_fn msg_fn);

// Replay any committed on-disk WAL transaction deferred after an install I/O failure.
int xv6_log_recover_pending(struct xv6_log *lg);

// Begin a single-threaded WAL transaction.
int xv6_log_begin(struct xv6_log *lg);

// Record a modified buffer in the current transaction and pin it in bcache.
int xv6_log_write(struct xv6_log *lg, struct bbuf *b);

// Commit the current transaction synchronously (or roll back pins on error).
int xv6_log_end(struct xv6_log *lg);

#endif // _USER_XV6FS_LOG_H_

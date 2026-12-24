// SPDX-License-Identifier: BSD-2-Clause
//
// User-space LRU block cache library (bcache) for single-threaded filesystem
// services (xv6fsd / ext2d / fat32d).
//
// Design properties:
//   - Caller-supplied static buffer pool (zero malloc/kalloc on hot paths).
//   - Per-instance state (struct bcache) with no hidden globals so each FS
//     process owns an isolated cache instance.
//   - Supports both immediate synchronous writes (bcache_write) for WAL
//     ordering and deferred dirty writeback (bcache_mark_dirty + bcache_flush)
//     with contiguous multi-block IPC coalescing up to BLK_MAX_IO_BLOCKS.
//   - Default IPC backend targeting virtio_diskd via blk_abi.h (BLK_OP_READ /
//     BLK_OP_WRITE with ipc_call_grant), plus injectable I/O ops for testing.
//

#ifndef _USER_BCACHE_H_
#define _USER_BCACHE_H_

#include "kernel/include/types.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"

#define BCACHE_MAX_BUFS     128U
#define BCACHE_HASH_BUCKETS 128U
#define BCACHE_PIPE_SLOTS   8U

enum bbuf_io_state {
  B_IDLE    = 0,
  B_READING = 1,
  B_ERROR   = 2,
};

struct bbuf {
  int          valid;           // 1 if data[] holds valid block contents
  int          dirty;           // 1 if data[] has uncommitted modifications
  int          in_hash;         // 1 if linked in bc->buckets[]
  uint8        io_state;        // enum bbuf_io_state (B_IDLE / B_READING / B_ERROR)
  uint64       io_cookie;       // Active ipc_acall cookie while B_READING
  uint64       blockno;         // Logical block index (BLK_BSIZE units)
  uint         refcnt;          // Active borrows + WAL pins + B_READING pin (0 => evictable)
  struct bbuf *hnext;           // Next buffer in hash bucket chain
  struct bbuf *prev;            // LRU doubly-linked list
  struct bbuf *next;
  uchar        data[BLK_BSIZE]; // Cached block payload
};

struct bcache_write_run {
  uint64       start_blk;
  uint         nblocks;         // 1..BLK_MAX_IO_BLOCKS
  const uchar *src;             // Contiguous payload (nblocks * BLK_BSIZE bytes)
};

// Backend single-block I/O callback: return 0 on success, <0 on error.
typedef int (*bcache_io_fn)(void *ctx, uint64 blockno, uchar *buf, int is_write);

struct bcache {
  struct bbuf  *bufs;
  uint          nbufs;
  struct bbuf   head;           // Circular LRU sentinel (next = MRU, prev = LRU)
  struct bbuf  *buckets[BCACHE_HASH_BUCKETS];
  int           blk_cap;        // CAP_W endpoint to block driver (when io_fn == 0)
  int           event_cap;      // Optional CAP_R endpoint for event-loop B_READING
  int           pipe_cap;       // Optional dedicated CAP_R endpoint for pipelined writes
  uint          inflight_reads; // Number of buffers currently in B_READING
  uint64        async_seq;      // Monotonic cookie sequence for B_READING slots
  bcache_io_fn  io_fn;          // Optional custom I/O callback (0 => IPC via blk_cap)
  void         *io_ctx;
  uint64        hits;           // Cached read hits
  uint64        misses;         // Cache read misses (backend reads issued)
  uint64        writes;         // Backend block writes completed
  uint64        flushes;        // bcache_flush() calls that wrote dirty blocks
  uint64        batch_ios;      // Multi-block (>1) backend IPCs completed
  uint64        async_reads;    // Non-blocking BLK_OP_READs submitted via ipc_acall
  uint64        async_pipe_writes; // Pipelined BLK_OP_WRITE RPCs completed via ipc_acall
  uchar         io_stage[BCACHE_PIPE_SLOTS][BLK_MAX_IO_BLOCKS * BLK_BSIZE];
  struct bbuf  *flush_list[BCACHE_MAX_BUFS];
};

// Initialize a block cache backed by a block driver IPC capability (CAP_W).
int bcache_init(struct bcache *bc, struct bbuf *bufs, uint nbufs, int blk_cap);

// Attach optional AsyncCall reply endpoints (event_cap for non-blocking reads,
// pipe_cap for pipelined write barriers). Pass -1 to disable either channel.
void bcache_attach_async(struct bcache *bc, int event_cap, int pipe_cap);

// Initialize a block cache backed by a custom I/O callback (e.g., unit tests).
int bcache_init_ops(struct bcache *bc, struct bbuf *bufs, uint nbufs,
                    bcache_io_fn io_fn, void *io_ctx);

// Acquire a cache slot for blockno (incrementing refcnt) without reading disk
// on a miss (valid == 0 on miss). Evicts LRU unreferenced slot, flushing it
// first if dirty. Returns 0 if all slots are pinned/in-use or eviction flush fails.
struct bbuf *bcache_get(struct bcache *bc, uint64 blockno);

// Return a referenced buffer holding the valid disk contents of blockno.
// Returns 0 on cache exhaustion or backend I/O error (with no slot leak).
struct bbuf *bcache_read(struct bcache *bc, uint64 blockno);

// Non-blocking cache read for event-driven services:
//   - On hit: returns referenced valid bbuf and sets *status_out = 0.
//   - On miss / already B_READING: submits async BLK_OP_READ on event_cap (with
//     dedup for concurrent misses on the same blockno), sets *status_out = 1,
//     and returns 0.
//   - On error (or B_ERROR): sets *status_out = -1 and returns 0.
// Falls back to synchronous bcache_read() when event_cap < 0 or io_fn != 0.
struct bbuf *bcache_try_read(struct bcache *bc, uint64 blockno, int *status_out);

// Best-effort non-blocking prefetch of blockno onto event_cap (no-op if already
// resident/B_READING, event_cap < 0, or pipeline full).
void bcache_prefetch(struct bcache *bc, uint64 blockno);

// Process one reaped ipc_async_done record from event_cap.
// Returns 1 on valid completion, -1 on I/O error (marked B_ERROR until
// bcache_clear_errors()), or 0 if cookie does not belong to this bcache.
int bcache_complete_async(struct bcache *bc, const struct ipc_async_done *done);

// Release temporary B_ERROR buffers after waking parked waiters.
void bcache_clear_errors(struct bcache *bc);

// Number of in-flight B_READING buffers currently awaiting completion on event_cap.
uint bcache_inflight_count(const struct bcache *bc);

// Synchronously write b->data to disk. Marks b->valid = 1, b->dirty = 0 on
// success, or clears b->valid = 0 and returns -1 on error. Caller holds a ref.
int bcache_write(struct bcache *bc, struct bbuf *b);

// Mark b->data dirty for deferred coalesced writeback via bcache_flush() or
// LRU eviction. Sets b->valid = 1, b->dirty = 1. Caller must hold a ref on b.
int bcache_mark_dirty(struct bcache *bc, struct bbuf *b);

// Flush all dirty buffers in ascending block order, coalescing contiguous runs
// up to BLK_MAX_IO_BLOCKS and pipelining up to BCACHE_PIPE_SLOTS concurrent
// async writes when pipe_cap >= 0. Returns 0 on success, -1 on error.
int bcache_flush(struct bcache *bc);

// Write nruns independent contiguous runs (each 1..BLK_MAX_IO_BLOCKS),
// pipelining concurrently over pipe_cap when attached and keeping resident
// cache slots coherent. Returns 0 on success, -1 on error.
int bcache_write_runs(struct bcache *bc, const struct bcache_write_run *runs,
                      uint nruns);

// Write nblocks contiguous blocks starting at start_blk in batched/pipelined
// IPC writes and keep any resident cache slots coherent.
int bcache_write_contig(struct bcache *bc, uint64 start_blk,
                        const uchar *src, uint nblocks);

// Release one reference on b. When refcnt drops to 0, valid buffers move to
// the MRU head and invalid buffers move to the LRU tail for immediate reuse.
void bcache_relse(struct bcache *bc, struct bbuf *b);

// Pin / unpin a buffer in cache (for xv6fs WAL uncommitted dirty blocks).
void bcache_pin(struct bcache *bc, struct bbuf *b);
void bcache_unpin(struct bcache *bc, struct bbuf *b);

// Byte-range helpers across block boundaries (synchronous or deferred dirty).
// Return byte count transferred on success, or -1 on invalid args / I/O error.
int bcache_read_bytes(struct bcache *bc, uint64 off, uchar *dst, uint64 n);
int bcache_write_bytes(struct bcache *bc, uint64 off, const uchar *src, uint64 n);
int bcache_write_bytes_dirty(struct bcache *bc, uint64 off, const uchar *src, uint64 n);

// Invalidate all cached blocks (e.g., on umount / remount / recovery).
// Fails with -1 if any buffer is still referenced or pinned (refcnt > 0).
int bcache_invalidate(struct bcache *bc);

#endif // _USER_BCACHE_H_

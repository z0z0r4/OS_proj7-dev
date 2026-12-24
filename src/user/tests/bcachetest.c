// SPDX-License-Identifier: BSD-2-Clause
//
// Unit and IPC integration tests for the user-space bcache library.
//

#include "kernel/include/types.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"
#include "user/lib/user.h"
#include "user/lib/bcache.h"

#define MOCK_BLOCKS 16U
#define CACHE_SLOTS 4U

// Keep all large buffers and bcache instances in .bss (off user stacks).
static uchar         g_disk[MOCK_BLOCKS][BLK_BSIZE];
static struct bbuf   g_bufs[CACHE_SLOTS];
static struct bbuf   g_async_bufs[8];
static struct bcache bc;
static struct bcache bad_bc;
static uchar         g_wbuf[4096];
static uchar         g_rbuf[4096];

struct mock_dev {
  uchar (*disk)[BLK_BSIZE];
  uint64 nblocks;
  uint64 read_cnt;
  uint64 write_cnt;
  int    fail_read;
  int    fail_write;
  uint64 fail_block; // (uint64)-1 => match any block when fail_* is set
};

static void
fail(const char *msg)
{
  printf("bcachetest: FAIL: %s\n", msg);
  exit(1);
}

static uchar
pattern_byte(uint64 blk, uint64 off)
{
  return (uchar)(((blk + 1) * 53 + (off * 17) + (off >> 3)) & 0xff);
}

static void
reset_mock_disk(struct mock_dev *dev)
{
  memset(dev, 0, sizeof(*dev));
  dev->disk = g_disk;
  dev->nblocks = MOCK_BLOCKS;
  dev->fail_block = (uint64)-1;

  for(uint64 b = 0; b < MOCK_BLOCKS; b++){
    for(uint64 i = 0; i < BLK_BSIZE; i++)
      g_disk[b][i] = pattern_byte(b, i);
  }
}

static int
verify_block_pattern(const uchar *data, uint64 blk)
{
  for(uint64 i = 0; i < BLK_BSIZE; i++){
    if(data[i] != pattern_byte(blk, i))
      return 0;
  }
  return 1;
}

static int
mock_io(void *ctx, uint64 blockno, uchar *buf, int is_write)
{
  struct mock_dev *dev = (struct mock_dev *)ctx;
  if(blockno >= dev->nblocks)
    return -1;

  if(is_write){
    if(dev->fail_write &&
       (dev->fail_block == (uint64)-1 || dev->fail_block == blockno))
      return -1;
    memmove(dev->disk[blockno], buf, BLK_BSIZE);
    dev->write_cnt++;
  } else {
    if(dev->fail_read &&
       (dev->fail_block == (uint64)-1 || dev->fail_block == blockno))
      return -1;
    memmove(buf, dev->disk[blockno], BLK_BSIZE);
    dev->read_cnt++;
  }
  return 0;
}

static void
test_invalid_args(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init(0, g_bufs, CACHE_SLOTS, 0) != -1)
    fail("init accepted null bc");
  if(bcache_init(&bc, 0, CACHE_SLOTS, 0) != -1)
    fail("init accepted null bufs");
  if(bcache_init(&bc, g_bufs, 0, 0) != -1)
    fail("init accepted zero nbufs");
  if(bcache_init(&bc, g_bufs, BCACHE_MAX_BUFS + 1, 0) != -1)
    fail("init accepted nbufs > BCACHE_MAX_BUFS");
  if(bcache_init_ops(&bc, g_bufs, BCACHE_MAX_BUFS + 1, mock_io, &dev) != -1)
    fail("init_ops accepted nbufs > BCACHE_MAX_BUFS");
  if(bcache_init(&bc, g_bufs, CACHE_SLOTS, -1) != -1)
    fail("init accepted negative blk_cap");
  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, 0, 0) != -1)
    fail("init_ops accepted null io_fn");

  memset(&bc, 0, sizeof(bc));
  if(bcache_get(&bc, 0) != 0)
    fail("get succeeded on uninitialized bcache");
  if(bcache_read(&bc, 0) != 0)
    fail("read succeeded on uninitialized bcache");
  if(bcache_write(&bc, &g_bufs[0]) != -1)
    fail("write succeeded on uninitialized bcache");
  if(bcache_read_bytes(&bc, 0, g_rbuf, 0) != -1)
    fail("read_bytes succeeded on uninitialized bcache");
  if(bcache_write_bytes(&bc, 0, g_wbuf, 0) != -1)
    fail("write_bytes succeeded on uninitialized bcache");
  if(bcache_invalidate(&bc) != -1)
    fail("invalidate succeeded on uninitialized bcache");

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("init_ops failed");

  if(bcache_write(&bc, 0) != -1)
    fail("write accepted null bbuf");
  if(bcache_write(&bc, &g_bufs[0]) != -1)
    fail("write accepted unreferenced bbuf");
  if(bcache_read_bytes(&bc, 0, 0, 1) != -1)
    fail("read_bytes accepted null dst with n>0");
  if(bcache_write_bytes(&bc, 0, 0, 1) != -1)
    fail("write_bytes accepted null src with n>0");
  if(bcache_read_bytes(&bc, 0, 0, 0) != 0)
    fail("read_bytes rejected n==0");
  if(bcache_write_bytes(&bc, 0, 0, 0) != 0)
    fail("write_bytes rejected n==0");
  if(bcache_read_bytes(&bc, 0, g_rbuf, 0x80000000UL) != -1)
    fail("read_bytes accepted oversized n");
  if(bcache_write_bytes(&bc, 0, g_wbuf, 0x80000000UL) != -1)
    fail("write_bytes accepted oversized n");
  if(bcache_read_bytes(&bc, (uint64)-10, g_rbuf, 20) != -1)
    fail("read_bytes accepted off+n overflow");
  if(bcache_write_bytes(&bc, (uint64)-10, g_wbuf, 20) != -1)
    fail("write_bytes accepted off+n overflow");

  printf("bcachetest: invalid_args ok\n");
}

static void
test_lru_and_hits(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("lru init_ops failed");

  // Fill all 4 slots with blocks 0, 1, 2, 3.
  // Resulting order (MRU -> LRU): 3 -> 2 -> 1 -> 0.
  for(uint64 blk = 0; blk < CACHE_SLOTS; blk++){
    struct bbuf *b = bcache_read(&bc, blk);
    if(b == 0)
      fail("lru initial read failed");
    if(!verify_block_pattern(b->data, blk))
      fail("lru initial read data mismatch");
    bcache_relse(&bc, b);
  }
  if(dev.read_cnt != 4 || bc.misses != 4 || bc.hits != 0)
    fail("lru initial counters wrong");

  // Touch block 0 (currently LRU) -> moves 0 to MRU.
  // New order (MRU -> LRU): 0 -> 3 -> 2 -> 1 (1 is now LRU).
  struct bbuf *b0 = bcache_read(&bc, 0);
  if(b0 == 0 || !verify_block_pattern(b0->data, 0))
    fail("lru hit on block 0 failed");
  bcache_relse(&bc, b0);
  if(dev.read_cnt != 4 || bc.hits != 1 || bc.misses != 4)
    fail("lru hit counters wrong");

  // Read block 4 -> must evict block 1 (LRU), keeping 0, 2, 3 resident.
  struct bbuf *b4 = bcache_read(&bc, 4);
  if(b4 == 0 || !verify_block_pattern(b4->data, 4))
    fail("lru read block 4 failed");
  bcache_relse(&bc, b4);
  if(dev.read_cnt != 5 || bc.misses != 5)
    fail("lru miss on block 4 not recorded");

  // Confirm 0, 2, 3, 4 are all cache hits.
  uint64 resident[4] = {0, 2, 3, 4};
  for(int i = 0; i < 4; i++){
    struct bbuf *b = bcache_read(&bc, resident[i]);
    if(b == 0 || !verify_block_pattern(b->data, resident[i]))
      fail("lru resident block check failed");
    bcache_relse(&bc, b);
  }
  if(dev.read_cnt != 5 || bc.hits != 5 || bc.misses != 5)
    fail("lru evicted wrong block instead of block 1");

  // Confirm block 1 was indeed evicted (must trigger backend miss).
  struct bbuf *b1 = bcache_read(&bc, 1);
  if(b1 == 0 || !verify_block_pattern(b1->data, 1))
    fail("lru re-read block 1 failed");
  bcache_relse(&bc, b1);
  if(dev.read_cnt != 6 || bc.misses != 6)
    fail("lru block 1 was not evicted");

  printf("bcachetest: lru_and_hits ok\n");
}

static void
test_write_pin_exhaustion(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("pin init_ops failed");

  // Synchronous write-through check on block 2.
  struct bbuf *bw = bcache_read(&bc, 2);
  if(bw == 0)
    fail("pin read block 2 failed");
  for(uint64 i = 0; i < BLK_BSIZE; i++)
    bw->data[i] = (uchar)((i ^ 0xa5) & 0xff);
  if(bcache_write(&bc, bw) != 0)
    fail("pin write block 2 failed");
  bcache_relse(&bc, bw);

  if(dev.write_cnt != 1 || bc.writes != 1)
    fail("write-through did not issue backend write");
  for(uint64 i = 0; i < BLK_BSIZE; i++){
    if(g_disk[2][i] != (uchar)((i ^ 0xa5) & 0xff))
      fail("write-through backing store mismatch");
  }

  // Pin all 4 slots (simulating xv6fs WAL log_write: pin then relse -> refcnt == 1).
  struct bbuf *pinned[CACHE_SLOTS];
  for(uint64 blk = 0; blk < CACHE_SLOTS; blk++){
    struct bbuf *b = bcache_read(&bc, blk);
    if(b == 0)
      fail("pin read failed");
    bcache_pin(&bc, b);
    bcache_relse(&bc, b);
    if(b->refcnt != 1)
      fail("pinned buffer refcnt != 1");
    pinned[blk] = b;
  }

  // Cache is completely pinned: new block must fail cleanly with 0, not crash.
  if(bcache_get(&bc, 5) != 0)
    fail("bcache_get did not fail when all slots pinned");
  if(bcache_read(&bc, 5) != 0)
    fail("bcache_read did not fail when all slots pinned");

  // Invalidation must fail while any slot is pinned.
  if(bcache_invalidate(&bc) != -1)
    fail("invalidate succeeded while slots pinned");

  // Re-reading an already-pinned block must still succeed as a hit.
  uint64 reads_before = dev.read_cnt;
  struct bbuf *bhit = bcache_read(&bc, 2);
  if(bhit != pinned[2] || bhit->refcnt != 2)
    fail("hit on pinned block 2 wrong");
  for(uint64 i = 0; i < BLK_BSIZE; i++){
    if(bhit->data[i] != (uchar)((i ^ 0xa5) & 0xff))
      fail("pinned block 2 data corrupted");
  }
  bcache_relse(&bc, bhit);
  if(dev.read_cnt != reads_before || pinned[2]->refcnt != 1)
    fail("pinned block 2 hit caused backend read or refcnt drift");

  // Unpin only block 1 -> block 5 must evict block 1 while keeping 0, 2, 3 pinned.
  bcache_unpin(&bc, pinned[1]);
  struct bbuf *b5 = bcache_read(&bc, 5);
  if(b5 == 0 || !verify_block_pattern(b5->data, 5))
    fail("read block 5 after unpinning 1 slot failed");
  bcache_relse(&bc, b5);

  reads_before = dev.read_cnt;
  uint64 still_pinned[3] = {0, 2, 3};
  for(int i = 0; i < 3; i++){
    struct bbuf *b = bcache_read(&bc, still_pinned[i]);
    if(b == 0)
      fail("still-pinned block read failed");
    bcache_relse(&bc, b);
  }
  if(dev.read_cnt != reads_before)
    fail("still-pinned block was evicted");

  // Unpin remaining blocks and invalidate cache.
  bcache_unpin(&bc, pinned[0]);
  bcache_unpin(&bc, pinned[2]);
  bcache_unpin(&bc, pinned[3]);

  if(bcache_invalidate(&bc) != 0)
    fail("invalidate failed after all blocks unpinned");

  // Block 0 after invalidate must NOT falsely hit a zeroed slot.
  reads_before = dev.read_cnt;
  struct bbuf *b0 = bcache_read(&bc, 0);
  if(b0 == 0 || !verify_block_pattern(b0->data, 0))
    fail("read block 0 after invalidate failed");
  bcache_relse(&bc, b0);
  if(dev.read_cnt != reads_before + 1)
    fail("block 0 falsely hit after invalidate");

  printf("bcachetest: write_pin_exhaustion ok\n");
}

static void
test_io_errors_no_leak(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("err init_ops failed");

  // Warm 3 slots (blocks 0, 1, 2), leaving 1 invalid slot at the LRU tail.
  for(uint64 blk = 0; blk < 3; blk++){
    struct bbuf *b = bcache_read(&bc, blk);
    if(b == 0)
      fail("err warmup read failed");
    bcache_relse(&bc, b);
  }
  uint64 warm_reads = dev.read_cnt;

  // Inject read errors > CACHE_SLOTS times: no slot leak and warm blocks survive.
  dev.fail_read = 1;
  for(uint64 i = 0; i < CACHE_SLOTS * 2; i++){
    if(bcache_read(&bc, 10 + (i % 4)) != 0)
      fail("read succeeded despite fail_read=1");
  }
  dev.fail_read = 0;

  for(uint64 blk = 0; blk < 3; blk++){
    struct bbuf *b = bcache_read(&bc, blk);
    if(b == 0 || !verify_block_pattern(b->data, blk))
      fail("warm block lost after failed reads");
    bcache_relse(&bc, b);
  }
  if(dev.read_cnt != warm_reads)
    fail("failed reads evicted warm blocks instead of reusing LRU tail");

  // Inject write error: bcache_write must return -1 and clear valid so
  // subsequent read reloads clean backing-store data rather than dirty RAM.
  struct bbuf *b2 = bcache_read(&bc, 2);
  if(b2 == 0)
    fail("err read block 2 failed");
  memset(b2->data, 0xee, BLK_BSIZE);
  dev.fail_write = 1;
  if(bcache_write(&bc, b2) != -1)
    fail("write succeeded despite fail_write=1");
  if(b2->valid != 0)
    fail("failed write did not invalidate buffer");
  bcache_relse(&bc, b2);
  dev.fail_write = 0;

  uint64 reads_before = dev.read_cnt;
  b2 = bcache_read(&bc, 2);
  if(b2 == 0)
    fail("re-read block 2 after failed write failed");
  if(dev.read_cnt != reads_before + 1)
    fail("re-read after failed write served stale dirty buffer");
  if(!verify_block_pattern(b2->data, 2))
    fail("re-read after failed write did not restore clean disk data");
  bcache_relse(&bc, b2);

  if(bcache_invalidate(&bc) != 0)
    fail("slot ref leaked after I/O error tests");

  printf("bcachetest: io_errors_no_leak ok\n");
}

static void
test_byte_range_helpers(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("bytes init_ops failed");

  // 1. Unaligned write & read spanning 4 blocks (blocks 0..3).
  uint64 off = BLK_BSIZE - 137;
  uint64 len = 2500;
  for(uint64 i = 0; i < len; i++)
    g_wbuf[i] = (uchar)((i * 29 + 7) & 0xff);

  if(bcache_write_bytes(&bc, off, g_wbuf, len) != (int)len)
    fail("unaligned write_bytes failed");

  // Verify surrounding bytes in block 0 and block 3 were preserved by RMW.
  for(uint64 i = 0; i < off; i++){
    if(g_disk[0][i] != pattern_byte(0, i))
      fail("unaligned write_bytes clobbered prefix bytes");
  }
  uint64 end_off = off + len;
  uint64 end_blk = end_off / BLK_BSIZE;
  uint64 end_boff = end_off % BLK_BSIZE;
  for(uint64 i = end_boff; i < BLK_BSIZE; i++){
    if(g_disk[end_blk][i] != pattern_byte(end_blk, i))
      fail("unaligned write_bytes clobbered suffix bytes");
  }

  memset(g_rbuf, 0, sizeof(g_rbuf));
  if(bcache_read_bytes(&bc, off, g_rbuf, len) != (int)len)
    fail("unaligned read_bytes failed");
  if(memcmp(g_rbuf, g_wbuf, (uint)len) != 0)
    fail("unaligned read_bytes payload mismatch");

  // 2. Full-block aligned overwrite on uncached blocks 6 and 7 must skip disk reads.
  uint64 full_len = 2 * BLK_BSIZE;
  for(uint64 i = 0; i < full_len; i++)
    g_wbuf[i] = (uchar)((i * 41 + 3) & 0xff);

  uint64 reads_before = dev.read_cnt;
  uint64 writes_before = dev.write_cnt;
  if(bcache_write_bytes(&bc, 6 * BLK_BSIZE, g_wbuf, full_len) != (int)full_len)
    fail("aligned full-block write_bytes failed");
  if(dev.read_cnt != reads_before)
    fail("aligned full-block write_bytes issued redundant disk read");
  if(dev.write_cnt != writes_before + 2)
    fail("aligned full-block write_bytes did not issue 2 writes");

  // Reading blocks 6 and 7 back must hit cache (0 additional disk reads).
  memset(g_rbuf, 0, sizeof(g_rbuf));
  if(bcache_read_bytes(&bc, 6 * BLK_BSIZE, g_rbuf, full_len) != (int)full_len)
    fail("aligned full-block read_bytes failed");
  if(dev.read_cnt != reads_before)
    fail("aligned full-block read_bytes missed cache");
  if(memcmp(g_rbuf, g_wbuf, (uint)full_len) != 0)
    fail("aligned full-block read_bytes payload mismatch");

  // 3. Write failure mid-transfer must propagate -1 without leaking refs.
  dev.fail_write = 1;
  dev.fail_block = 7;
  if(bcache_write_bytes(&bc, 6 * BLK_BSIZE, g_wbuf, full_len) != -1)
    fail("write_bytes succeeded despite write error on block 7");
  dev.fail_write = 0;
  dev.fail_block = (uint64)-1;

  if(bcache_invalidate(&bc) != 0)
    fail("write_bytes error leaked buffer reference");

  printf("bcachetest: byte_range_helpers ok\n");
}

// Mock block server process exercising real bcache_ipc_io() + ipc_call_grant().
static void
mock_blk_server(int srv_cap)
{
  uint64 srv_read_blks = 0;
  uint64 srv_write_blks = 0;
  uint64 srv_read_rpcs = 0;
  uint64 srv_write_rpcs = 0;
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;

  for(;;){
    int rc = ipc_recv(srv_cap, &req);
    if(rc == EIPC_DEAD)
      break;
    if(rc != EIPC_OK)
      exit(2);

    memset(&rep, 0, sizeof(rep));
    if(req.badge == 0){
      rep.status = EIPC_PERM;
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(7);
      continue;
    }
    if(req.tag == BLK_OP_READ){
      uint64 blk = req.data[0];
      uint64 nblks = req.data[1];
      uint64 nbytes = nblks * BLK_BSIZE;
      srv_read_rpcs++;
      srv_read_blks += nblks;
      if(nblks == 0 || nblks > BLK_MAX_IO_BLOCKS ||
         blk >= MOCK_BLOCKS || nblks > MOCK_BLOCKS - blk ||
         req.grant_len[0] < nbytes ||
         (req.grant_flags[0] & IPC_GRANT_W) == 0){
        rep.status = -1;
      } else if(ipc_grant_write(req.rcvid, 0, 0, g_disk[blk], nbytes) != EIPC_OK){
        rep.status = -1;
      } else {
        rep.status = (int)nbytes;
      }
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(3);
    } else if(req.tag == BLK_OP_WRITE){
      uint64 blk = req.data[0];
      uint64 nblks = req.data[1];
      uint64 nbytes = nblks * BLK_BSIZE;
      srv_write_rpcs++;
      srv_write_blks += nblks;
      if(nblks == 0 || nblks > BLK_MAX_IO_BLOCKS ||
         blk >= MOCK_BLOCKS || nblks > MOCK_BLOCKS - blk ||
         req.grant_len[0] < nbytes ||
         (req.grant_flags[0] & IPC_GRANT_R) == 0){
        rep.status = -1;
      } else if(ipc_grant_read(req.rcvid, 0, g_disk[blk], 0, nbytes) != EIPC_OK){
        rep.status = -1;
      } else {
        rep.status = (int)nbytes;
      }
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(4);
    } else if(req.tag == BLK_OP_INFO){
      rep.status = 0;
      rep.data[0] = srv_read_blks;
      rep.data[1] = srv_write_blks;
      rep.data[2] = srv_read_rpcs;
      rep.data[3] = srv_write_rpcs;
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(5);
    } else {
      rep.status = -1;
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(6);
    }
  }

  ipc_close(srv_cap);
  exit(0);
}

static void
test_ipc_backend(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  int ep = ipc_ep_create();
  if(ep < 0)
    fail("ipc_ep_create failed");
  int cli_cap = ipc_cap_mint(ep, CAP_W, BLK_VOL_RAW);
  if(cli_cap < 0)
    fail("ipc_cap_mint cli_cap failed");
  int unbadged_cap = ipc_cap_mint(ep, CAP_W, 0);
  if(unbadged_cap < 0)
    fail("ipc_cap_mint unbadged_cap failed");

  int boot_raw = ipc_ep_create();
  if(boot_raw < 0)
    fail("ipc_ep_create boot_raw failed");
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ipc_close(boot_raw);
  if(boot_srv < 0 || boot_cli < 0)
    fail("ipc_cap_mint boot caps failed");

  int pid = fork();
  if(pid < 0)
    fail("fork failed");
  if(pid == 0){
    ipc_close(cli_cap);
    ipc_close(unbadged_cap);
    struct ipc_request_msg hreq;
    struct ipc_reply_msg hrep;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hrep, 0, sizeof(hrep));
    hreq.tag = 1;
    if(ipc_call_caps(boot_cli, &hreq, &hrep, 1) != EIPC_OK || hrep.status < 0)
      exit(1);
    ipc_close(boot_cli);
    mock_blk_server(hrep.status);
  }

  ipc_close(boot_cli);
  struct ipc_request_msg hreq;
  struct ipc_reply_msg hrep;
  memset(&hreq, 0, sizeof(hreq));
  memset(&hrep, 0, sizeof(hrep));
  if(ipc_recv(boot_srv, &hreq) != EIPC_OK || hreq.rcvid == 0)
    fail("boot_srv handshake recv failed");
  int granted_srv = ipc_grant_cap(hreq.rcvid, ep, CAP_R, 0);
  ipc_close(ep);
  if(granted_srv < 0)
    fail("ipc_grant_cap CAP_R failed");
  hrep.status = granted_srv;
  if(ipc_reply(hreq.rcvid, &hrep) != EIPC_OK)
    fail("boot_srv handshake reply failed");
  ipc_close(boot_srv);

  // Unbadged (badge == 0) CAP_W must be rejected for disk I/O.
  if(bcache_init(&bad_bc, g_bufs, CACHE_SLOTS, unbadged_cap) != 0)
    fail("unbadged bcache_init failed");
  if(bcache_read(&bad_bc, 0) != 0)
    fail("unbadged badge==0 disk read unexpectedly succeeded");
  ipc_close(unbadged_cap);

  // Parent acts as FS service using bcache_init(..., cli_cap).
  if(bcache_init(&bc, g_bufs, CACHE_SLOTS, cli_cap) != 0)
    fail("ipc bcache_init failed");

  // Read blocks 0 and 1 over real IPC grant.
  struct bbuf *b0 = bcache_read(&bc, 0);
  if(b0 == 0 || !verify_block_pattern(b0->data, 0))
    fail("ipc read block 0 failed");
  bcache_relse(&bc, b0);

  struct bbuf *b1 = bcache_read(&bc, 1);
  if(b1 == 0 || !verify_block_pattern(b1->data, 1))
    fail("ipc read block 1 failed");
  for(uint64 i = 0; i < BLK_BSIZE; i++)
    b1->data[i] = (uchar)((i * 11 + 99) & 0xff);
  if(bcache_write(&bc, b1) != 0)
    fail("ipc write block 1 failed");
  bcache_relse(&bc, b1);

  // Re-read block 0 -> must hit cache without IPC.
  b0 = bcache_read(&bc, 0);
  if(b0 == 0 || !verify_block_pattern(b0->data, 0))
    fail("ipc cached hit block 0 failed");
  bcache_relse(&bc, b0);

  // Cross-block write_bytes + read_bytes over IPC (blocks 3..5).
  uint64 off = 3 * BLK_BSIZE + 200;
  uint64 len = 2 * BLK_BSIZE + 50;
  for(uint64 i = 0; i < len; i++)
    g_wbuf[i] = (uchar)((i * 73 + 5) & 0xff);
  if(bcache_write_bytes(&bc, off, g_wbuf, len) != (int)len)
    fail("ipc write_bytes failed");

  // Out-of-range block must fail cleanly over IPC without leaking a slot.
  if(bcache_read(&bc, MOCK_BLOCKS + 5) != 0)
    fail("ipc out-of-range read unexpectedly succeeded");

  // Invalidate cache so subsequent reads MUST go back to the remote server.
  if(bcache_invalidate(&bc) != 0)
    fail("ipc bcache_invalidate failed");

  // Verify block 1 modification persisted in remote server memory.
  b1 = bcache_read(&bc, 1);
  if(b1 == 0)
    fail("ipc reload block 1 failed");
  for(uint64 i = 0; i < BLK_BSIZE; i++){
    if(b1->data[i] != (uchar)((i * 11 + 99) & 0xff))
      fail("ipc persisted block 1 mismatch");
  }
  bcache_relse(&bc, b1);

  // Verify cross-block range persisted in remote server memory.
  memset(g_rbuf, 0, sizeof(g_rbuf));
  if(bcache_read_bytes(&bc, off, g_rbuf, len) != (int)len)
    fail("ipc reload read_bytes failed");
  if(memcmp(g_rbuf, g_wbuf, (uint)len) != 0)
    fail("ipc reload read_bytes mismatch");

  // Exercise dirty writeback coalescing over real IPC (blocks 6, 7, 8 -> 1 batch RPC).
  for(uint64 blk = 6; blk <= 8; blk++){
    struct bbuf *bd = bcache_get(&bc, blk);
    if(bd == 0)
      fail("ipc dirty get failed");
    memset(bd->data, (int)(0xA0 + blk), BLK_BSIZE);
    if(bcache_mark_dirty(&bc, bd) != 0)
      fail("ipc mark_dirty failed");
    bcache_relse(&bc, bd);
  }
  if(bcache_flush(&bc) != 0)
    fail("ipc bcache_flush failed");
  if(bcache_invalidate(&bc) != 0)
    fail("ipc post-flush invalidate failed");
  for(uint64 blk = 6; blk <= 8; blk++){
    struct bbuf *br = bcache_read(&bc, blk);
    if(br == 0 || br->data[0] != (uchar)(0xA0 + blk) ||
       br->data[BLK_BSIZE - 1] != (uchar)(0xA0 + blk))
      fail("ipc flushed dirty block mismatch");
    bcache_relse(&bc, br);
  }

  // Exercise contiguous multi-block write over real IPC (blocks 12, 13, 14 -> 1 batch RPC).
  for(uint k = 0; k < 3; k++)
    memset(g_wbuf + k * BLK_BSIZE, (int)(0xC0 + k), BLK_BSIZE);
  if(bcache_write_contig(&bc, 12, g_wbuf, 3) != 0)
    fail("ipc bcache_write_contig failed");
  if(bcache_invalidate(&bc) != 0)
    fail("ipc post-contig invalidate failed");
  for(uint k = 0; k < 3; k++){
    struct bbuf *br = bcache_read(&bc, 12 + k);
    if(br == 0 || br->data[0] != (uchar)(0xC0 + k) ||
       br->data[BLK_BSIZE - 1] != (uchar)(0xC0 + k))
      fail("ipc write_contig block mismatch");
    bcache_relse(&bc, br);
  }

  // Check exact server-side block & RPC counts prove multi-block write batching.
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = BLK_OP_INFO;
  if(ipc_call(cli_cap, &req, &rep) != EIPC_OK || rep.status != 0)
    fail("ipc BLK_OP_INFO query failed");
  if(rep.data[0] != bc.misses)
    fail("ipc server read block count != bc.misses");
  if(rep.data[2] != bc.misses)
    fail("ipc server read RPC count != bc.misses");
  if(rep.data[1] != bc.writes)
    fail("ipc server write block count != bc.writes");
  if(bc.batch_ios < 2)
    fail("ipc expected batched write I/Os");
  if(rep.data[3] >= rep.data[1])
    fail("ipc write RPC count not reduced by batching");
  if(bc.hits < 1)
    fail("ipc expected at least one cache hit");

  // Close client capability so mock server receives EIPC_DEAD and exits cleanly.
  ipc_close(cli_cap);

  int status = -1;
  if(wait(&status) != pid || status != 0)
    fail("ipc mock server exited abnormally");

  // Subsequent read on closed cap must fail cleanly without crashing.
  if(bcache_invalidate(&bc) != 0)
    fail("ipc post-close invalidate failed");
  if(bcache_read(&bc, 0) != 0)
    fail("ipc read succeeded after cli_cap closed");

  printf("bcachetest: ipc_backend ok\n");
}

static void
test_dirty_flush_and_eviction(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  if(bcache_init_ops(&bc, g_bufs, CACHE_SLOTS, mock_io, &dev) != 0)
    fail("dirty test init_ops failed");

  // Mark 3 out-of-order blocks dirty: zero immediate backend writes.
  uint64 order[3] = { 5, 3, 4 };
  for(int i = 0; i < 3; i++){
    struct bbuf *b = bcache_get(&bc, order[i]);
    if(b == 0)
      fail("dirty get failed");
    memset(b->data, (int)(0x30 + order[i]), BLK_BSIZE);
    if(bcache_mark_dirty(&bc, b) != 0)
      fail("mark_dirty failed");
    bcache_relse(&bc, b);
  }
  if(dev.write_cnt != 0)
    fail("mark_dirty wrote eagerly to backend");

  // Flush writes all 3 dirty blocks and increments bc.flushes.
  if(bcache_flush(&bc) != 0)
    fail("bcache_flush failed");
  if(dev.write_cnt != 3 || bc.flushes != 1)
    fail("bcache_flush write/flush count mismatch");
  for(uint64 blk = 3; blk <= 5; blk++){
    if(g_disk[blk][0] != (uchar)(0x30 + blk))
      fail("bcache_flush did not persist block");
  }

  // Dirty victim must be written back automatically on LRU eviction.
  struct bbuf *b0 = bcache_get(&bc, 0);
  if(b0 == 0)
    fail("eviction dirty get 0 failed");
  memset(b0->data, 0x77, BLK_BSIZE);
  if(bcache_mark_dirty(&bc, b0) != 0)
    fail("eviction mark_dirty 0 failed");
  bcache_relse(&bc, b0);

  // Touch 4 other blocks so block 0 becomes LRU victim and gets evicted.
  for(uint64 blk = 10; blk < 14; blk++){
    struct bbuf *bx = bcache_read(&bc, blk);
    if(bx == 0)
      fail("eviction read failed");
    bcache_relse(&bc, bx);
  }
  if(g_disk[0][0] != 0x77)
    fail("dirty victim was not flushed on LRU eviction");

  // Contiguous write updates both disk and overlapping resident cache slots.
  struct bbuf *b10 = bcache_read(&bc, 10);
  if(b10 == 0)
    fail("contig pre-read 10 failed");
  bcache_relse(&bc, b10);

  memset(g_wbuf, 0x5A, 2 * BLK_BSIZE);
  if(bcache_write_contig(&bc, 10, g_wbuf, 2) != 0)
    fail("bcache_write_contig failed");
  b10 = bcache_read(&bc, 10);
  if(b10 == 0 || b10->data[0] != 0x5A || g_disk[11][0] != 0x5A)
    fail("bcache_write_contig coherency mismatch");
  bcache_relse(&bc, b10);

  // Regression H-09: dirty writeback failure must keep valid == 1 && dirty == 1
  // and skip the dirty LRU tail instead of head-of-line blocking clean evictions.
  if(bcache_invalidate(&bc) != 0)
    fail("dirty_eviction pre-invalidate failed");
  struct bbuf *d0 = bcache_get(&bc, 0);
  if(d0 == 0)
    fail("dirty-tail get 0 failed");
  memset(d0->data, 0xA5, BLK_BSIZE);
  if(bcache_mark_dirty(&bc, d0) != 0)
    fail("dirty-tail mark_dirty 0 failed");
  bcache_relse(&bc, d0);

  // Fill remaining 3 slots with clean blocks 1..3 so dirty block 0 sits at LRU tail.
  for(uint64 blk = 1; blk < 4; blk++){
    struct bbuf *c = bcache_read(&bc, blk);
    if(c == 0)
      fail("dirty-tail clean read failed");
    bcache_relse(&bc, c);
  }

  // Inject write error: reading block 4 must skip dirty block 0 and evict clean block 1.
  dev.fail_write = 1;
  struct bbuf *b4 = bcache_read(&bc, 4);
  if(b4 == 0)
    fail("bcache_get deadlocked on dirty LRU tail writeback failure");
  bcache_relse(&bc, b4);

  // Failed bcache_flush must also preserve valid == 1 && dirty == 1 on block 0.
  if(bcache_flush(&bc) != -1)
    fail("bcache_flush succeeded despite fail_write=1");

  // Re-reading block 0 must return the unflushed 0xA5 RAM payload (not stale disk).
  d0 = bcache_read(&bc, 0);
  if(d0 == 0 || !d0->valid || !d0->dirty || d0->data[0] != 0xA5)
    fail("dirty block lost valid/dirty state or payload after writeback failure");
  bcache_relse(&bc, d0);

  dev.fail_write = 0;
  if(bcache_flush(&bc) != 0 || g_disk[0][0] != 0xA5)
    fail("dirty block failed to flush once write error cleared");
  if(bcache_invalidate(&bc) != 0)
    fail("dirty_eviction post-invalidate leaked ref");

  printf("bcachetest: dirty_flush_and_eviction ok\n");
}

// Pipelined mock block server that holds a batch of `hold_n` concurrent I/O
// requests before replying in reverse order (a synchronous client would hang).
static void
mock_async_blk_server(int srv_cap)
{
  struct ipc_request_msg held[8];
  int nheld = 0;
  int hold_target = 0;

  for(;;){
    struct ipc_request_msg req;
    int rc = ipc_recv(srv_cap, &req);
    if(rc == EIPC_DEAD)
      break;
    if(rc != EIPC_OK)
      exit(2);

    if(req.tag == BLK_OP_INFO){
      // data[0] configures how many concurrent requests to batch before replying
      hold_target = (int)req.data[0];
      if(hold_target < 1)
        hold_target = 1;
      if(hold_target > 8)
        hold_target = 8;
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = 0;
      if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
        exit(3);
      continue;
    }

    held[nheld++] = req;
    if(nheld < hold_target)
      continue;

    // Reply in reverse order to stress out-of-order completion handling.
    for(int i = nheld - 1; i >= 0; i--){
      struct ipc_request_msg *r = &held[i];
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      uint64 blk = r->data[0];
      uint64 nblks = r->data[1];
      uint64 nbytes = nblks * BLK_BSIZE;

      if(r->tag == BLK_OP_READ){
        if(nblks == 0 || nblks > BLK_MAX_IO_BLOCKS ||
           blk >= MOCK_BLOCKS || nblks > MOCK_BLOCKS - blk ||
           r->grant_len[0] < nbytes || (r->grant_flags[0] & IPC_GRANT_W) == 0){
          rep.status = -1;
        } else if(ipc_grant_write(r->rcvid, 0, 0, g_disk[blk], nbytes) != EIPC_OK){
          rep.status = -1;
        } else {
          rep.status = (int)nbytes;
        }
      } else if(r->tag == BLK_OP_WRITE){
        if(nblks == 0 || nblks > BLK_MAX_IO_BLOCKS ||
           blk >= MOCK_BLOCKS || nblks > MOCK_BLOCKS - blk ||
           r->grant_len[0] < nbytes || (r->grant_flags[0] & IPC_GRANT_R) == 0){
          rep.status = -1;
        } else if(ipc_grant_read(r->rcvid, 0, g_disk[blk], 0, nbytes) != EIPC_OK){
          rep.status = -1;
        } else {
          rep.status = (int)nbytes;
        }
      } else {
        rep.status = -1;
      }
      if(ipc_reply(r->rcvid, &rep) != EIPC_OK)
        exit(4);
    }
    nheld = 0;
  }

  ipc_close(srv_cap);
  exit(0);
}

static void
set_mock_hold(int cli_cap, int hold_n)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.tag = BLK_OP_INFO;
  req.data[0] = (uint64)hold_n;
  if(ipc_call(cli_cap, &req, &rep) != EIPC_OK || rep.status != 0)
    fail("set_mock_hold failed");
}

static void
test_async_pipeline_and_try_read(void)
{
  struct mock_dev dev;
  reset_mock_disk(&dev);

  int ep = ipc_ep_create();
  if(ep < 0)
    fail("async ep create failed");
  int cli_cap = ipc_cap_mint(ep, CAP_W, BLK_VOL_RAW);
  int boot_raw = ipc_ep_create();
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ipc_close(boot_raw);
  if(cli_cap < 0 || boot_srv < 0 || boot_cli < 0)
    fail("async cap mint failed");

  int pid = fork();
  if(pid < 0)
    fail("async fork failed");
  if(pid == 0){
    ipc_close(cli_cap);
    struct ipc_request_msg hreq;
    struct ipc_reply_msg hrep;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hrep, 0, sizeof(hrep));
    hreq.tag = 1;
    if(ipc_call_caps(boot_cli, &hreq, &hrep, 1) != EIPC_OK || hrep.status < 0)
      exit(1);
    ipc_close(boot_cli);
    mock_async_blk_server(hrep.status);
  }
  ipc_close(boot_cli);
  struct ipc_request_msg hreq;
  struct ipc_reply_msg hrep;
  if(ipc_recv(boot_srv, &hreq) != EIPC_OK)
    fail("async boot recv failed");
  int granted = ipc_grant_cap(hreq.rcvid, ep, CAP_R, 0);
  ipc_close(ep);
  if(granted < 0)
    fail("async grant_cap failed");
  memset(&hrep, 0, sizeof(hrep));
  hrep.status = granted;
  if(ipc_reply(hreq.rcvid, &hrep) != EIPC_OK)
    fail("async boot reply failed");
  ipc_close(boot_srv);

  int ev_ep = ipc_ep_create();
  int ev_cap = ipc_cap_mint(ev_ep, CAP_R, 0);
  ipc_close(ev_ep);
  int pipe_ep = ipc_ep_create();
  int pipe_cap = ipc_cap_mint(pipe_ep, CAP_R, 0);
  ipc_close(pipe_ep);
  if(ev_cap < 0 || pipe_cap < 0)
    fail("async reply caps failed");

  if(bcache_init(&bc, g_async_bufs, 8, cli_cap) != 0)
    fail("async bcache_init failed");
  bcache_attach_async(&bc, ev_cap, pipe_cap);

  // 1. Pipelined bcache_flush(): hold_target = 4 disjoint dirty blocks (0, 2, 4, 6).
  //    Server will NOT reply until all 4 BLK_OP_WRITEs arrive concurrently!
  set_mock_hold(cli_cap, 4);
  uint64 dblks[4] = { 0, 2, 4, 6 };
  for(int i = 0; i < 4; i++){
    struct bbuf *b = bcache_get(&bc, dblks[i]);
    if(b == 0)
      fail("async flush get failed");
    memset(b->data, (int)(0xD0 + i), BLK_BSIZE);
    if(bcache_mark_dirty(&bc, b) != 0)
      fail("async flush mark_dirty failed");
    bcache_relse(&bc, b);
  }
  if(bcache_flush(&bc) != 0)
    fail("pipelined bcache_flush failed");
  if(bc.async_pipe_writes != 4)
    fail("pipelined bcache_flush did not issue 4 async pipe writes");
  if(bcache_invalidate(&bc) != 0)
    fail("post-async-flush invalidate failed");

  // 2. Warm block 5 synchronously (hold_target = 1), then require hold_target = 4
  //    for concurrent bcache_try_read + dedup + bcache_prefetch + cache-hit interleaving!
  set_mock_hold(cli_cap, 1);
  struct bbuf *b5 = bcache_read(&bc, 5);
  if(b5 == 0 || !verify_block_pattern(b5->data, 5))
    fail("warm block 5 failed");
  bcache_relse(&bc, b5);

  set_mock_hold(cli_cap, 4);
  int st = 0;
  if(bcache_try_read(&bc, 0, &st) != 0 || st != 1)
    fail("try_read cold block 0 did not return pending");
  // Second try_read on block 0 MUST deduplicate (still 1 inflight, not 2!)
  if(bcache_try_read(&bc, 0, &st) != 0 || st != 1 || bcache_inflight_count(&bc) != 1)
    fail("try_read duplicate miss did not deduplicate");

  // Launch 3 more concurrent prefetches (blocks 2, 4, 6) so server sees all 4!
  bcache_prefetch(&bc, 2);
  bcache_prefetch(&bc, 4);
  bcache_prefetch(&bc, 6);
  if(bcache_inflight_count(&bc) != 4)
    fail("expected 4 concurrent inflight async reads");

  // Cached block 5 MUST hit immediately while 4 disk reads are in flight!
  struct bbuf *hit5 = bcache_try_read(&bc, 5, &st);
  if(hit5 == 0 || st != 0 || !verify_block_pattern(hit5->data, 5))
    fail("cached hit failed while async reads inflight");
  bcache_relse(&bc, hit5);

  // Reap all 4 out-of-order async read completions.
  int done_cnt = 0;
  while(done_cnt < 4){
    struct ipc_request_msg ev;
    if(ipc_recv(ev_cap, &ev) != EIPC_OK || ev.tag != IPC_TAG_NOTIFY)
      fail("async read recv notify failed");
    struct ipc_async_done done[4];
    int n = ipc_areap(ev_cap, done, 4);
    if(n <= 0)
      fail("async read areap <= 0");
    for(int k = 0; k < n; k++){
      if(bcache_complete_async(&bc, &done[k]) != 1)
        fail("bcache_complete_async expected success");
    }
    done_cnt += n;
  }
  if(bcache_inflight_count(&bc) != 0)
    fail("inflight_reads != 0 after reaping 4 completions");

  // All 4 blocks must now hit cache with the payloads persisted in step 1!
  for(int i = 0; i < 4; i++){
    struct bbuf *b = bcache_try_read(&bc, dblks[i], &st);
    if(b == 0 || st != 0 || b->data[0] != (uchar)(0xD0 + i) ||
       b->data[BLK_BSIZE - 1] != (uchar)(0xD0 + i))
      fail("post-async-read block data mismatch");
    bcache_relse(&bc, b);
  }

  // 3. B_ERROR propagation without retry loop + clean release on bcache_clear_errors().
  set_mock_hold(cli_cap, 1);
  if(bcache_try_read(&bc, MOCK_BLOCKS + 3, &st) != 0 || st != 1)
    fail("try_read bad block did not submit async read");
  {
    struct ipc_request_msg ev;
    if(ipc_recv(ev_cap, &ev) != EIPC_OK)
      fail("recv bad block notify failed");
    struct ipc_async_done done;
    if(ipc_areap(ev_cap, &done, 1) != 1)
      fail("areap bad block failed");
    if(bcache_complete_async(&bc, &done) != -1)
      fail("bad block completion did not return -1");
  }
  // During wakeup pass, try_read on bad block must immediately return error (-1), not retry!
  if(bcache_try_read(&bc, MOCK_BLOCKS + 3, &st) != 0 || st != -1)
    fail("B_ERROR did not propagate immediate error without retry");
  bcache_clear_errors(&bc);
  if(bcache_invalidate(&bc) != 0)
    fail("bcache_clear_errors leaked ref");

  ipc_close(ev_cap);
  ipc_close(pipe_cap);
  ipc_close(cli_cap);
  int wstatus = -1;
  if(wait(&wstatus) != pid || wstatus != 0)
    fail("async mock server exited abnormally");

  printf("bcachetest: async_pipeline_and_try_read ok\n");
}

int
main(void)
{
  test_invalid_args();
  test_lru_and_hits();
  test_write_pin_exhaustion();
  test_io_errors_no_leak();
  test_byte_range_helpers();
  test_dirty_flush_and_eviction();
  test_ipc_backend();
  test_async_pipeline_and_try_read();

  printf("bcachetest: ALL_OK\n");
  exit(0);
}

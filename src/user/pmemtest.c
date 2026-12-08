#include "kernel/types.h"
#include "include/stat.h"
#include "kernel/ipc.h"
#include "user/user.h"

#define PGSIZE      4096UL
#define PMEM_FAILED ((uint64)-1)

static void
fail(const char *msg)
{
  printf("pmemtest: FAIL: %s\n", msg);
  exit(1);
}

static int
valid_ram_bus_pa(uint64 pa)
{
  if((pa & (PGSIZE - 1)) != 0)
    return 0;
#ifdef ARCH_LOONGARCH
  // Pure bus physical address: DMWIN_MASK / DMWIN_UC_MASK must be stripped.
  if((pa >> 48) != 0)
    return 0;
  return pa >= 0x90000000UL && pa < 0x98000000UL;
#else
  return pa >= 0x80000000UL && pa < 0x88000000UL;
#endif
}

static void
test_single_page(void)
{
  uint64 pa = 0;
  uint64 va = pmem_alloc(1, &pa);
  if(va == PMEM_FAILED)
    fail("single-page pmem_alloc failed");
  if((va & (PGSIZE - 1)) != 0)
    fail("single-page va not page-aligned");
  if(!valid_ram_bus_pa(pa))
    fail("single-page pa invalid or has direct-map bits");

  volatile uchar *p = (volatile uchar *)va;
  for(uint64 i = 0; i < PGSIZE; i++){
    if(p[i] != 0)
      fail("single-page memory not zero-initialized");
  }
  for(uint64 i = 0; i < PGSIZE; i++)
    p[i] = (uchar)((i * 37 + 13) & 0xff);
  for(uint64 i = 0; i < PGSIZE; i++){
    if(p[i] != (uchar)((i * 37 + 13) & 0xff))
      fail("single-page readback mismatch");
  }

  if(pmem_free(va, 1) != 0)
    fail("single-page pmem_free failed");
  if(pmem_free(va, 1) != -1)
    fail("single-page double pmem_free should fail");
}

static void
test_multipage_noncontig(void)
{
  // Pages returned by pmem_alloc(4, ...) are virtually contiguous and each
  // individually 4 KiB-aligned, NOT guaranteed to be physically contiguous
  // across pages. Verify every per-page bus PA independently.
  uint64 pas[4];
  memset(pas, 0, sizeof(pas));
  uint64 va = pmem_alloc(4, pas);
  if(va == PMEM_FAILED)
    fail("multipage pmem_alloc failed");
  if((va & (PGSIZE - 1)) != 0)
    fail("multipage va not page-aligned");

  for(int i = 0; i < 4; i++){
    if(!valid_ram_bus_pa(pas[i]))
      fail("multipage pa invalid");
    for(int j = 0; j < i; j++){
      if(pas[i] == pas[j])
        fail("multipage duplicate physical page returned");
    }
  }

  volatile uchar *buf = (volatile uchar *)va;
  for(uint64 i = 0; i < 4 * PGSIZE; i++){
    if(buf[i] != 0)
      fail("multipage memory not zero-initialized");
  }
  for(uint64 pg = 0; pg < 4; pg++){
    for(uint64 off = 0; off < PGSIZE; off++)
      buf[pg * PGSIZE + off] = (uchar)((pg * 53 + off) & 0xff);
  }
  for(uint64 pg = 0; pg < 4; pg++){
    for(uint64 off = 0; off < PGSIZE; off++){
      if(buf[pg * PGSIZE + off] != (uchar)((pg * 53 + off) & 0xff))
        fail("multipage readback mismatch");
    }
  }

  // Partial or misaligned frees must be rejected.
  if(pmem_free(va, 1) != -1)
    fail("partial pmem_free (len=1) should fail");
  if(pmem_free(va, 3) != -1)
    fail("partial pmem_free (len=3) should fail");
  if(pmem_free(va + PGSIZE, 3) != -1)
    fail("offset pmem_free should fail");
  if(pmem_free(va + 16, 4) != -1)
    fail("unaligned pmem_free should fail");

  if(pmem_free(va, 4) != 0)
    fail("exact multipage pmem_free failed");
}

static void
test_invalid_args_and_rollback(void)
{
  uint64 pas[65];
  memset(pas, 0, sizeof(pas));

  if(pmem_alloc(0, pas) != PMEM_FAILED)
    fail("npages=0 should fail");
  if(pmem_alloc(65, pas) != PMEM_FAILED)
    fail("npages>PMEM_MAX_PAGES should fail");
  if(pmem_alloc(1, (uint64 *)0) != PMEM_FAILED)
    fail("null pas_out should fail");
  if(pmem_alloc(2, (uint64 *)0xdeadbeef0000UL) != PMEM_FAILED)
    fail("unmapped pas_out should fail");

  // pas_out inside DEV_DMA must be rejected.
  uint64 valid_pa = 0;
  uint64 dma_va = pmem_alloc(1, &valid_pa);
  if(dma_va == PMEM_FAILED)
    fail("setup alloc for pas_out range check failed");
  if(pmem_alloc(1, (uint64 *)dma_va) != PMEM_FAILED)
    fail("pas_out inside DEV_DMA should fail");
  if(pmem_free(dma_va, 1) != 0)
    fail("cleanup alloc for pas_out range check failed");

  // Partially-valid pas_out straddling end of mapped heap: page 0 copyout
  // succeeds, page 1 copyout fails -> kernel must roll back cleanly with no leak.
  uint64 cur = (uint64)sbrk(0);
  uint64 pad = (PGSIZE - (cur & (PGSIZE - 1))) & (PGSIZE - 1);
  if(pad > 0 && sbrk((int)pad) == SBRK_ERROR)
    fail("sbrk pad failed");
  char *tail_page = sbrk((int)PGSIZE);
  if(tail_page == SBRK_ERROR)
    fail("sbrk tail page failed");
  uint64 *straddle = (uint64 *)(tail_page + PGSIZE - sizeof(uint64));
  for(int i = 0; i < 8; i++){
    if(pmem_alloc(2, straddle) != PMEM_FAILED)
      fail("straddling pas_out should fail");
  }

  if(pmem_free(0, 1) != -1)
    fail("pmem_free(0, 1) should fail");
  if(pmem_free(PGSIZE, 1) != -1)
    fail("pmem_free(low va) should fail");
  if(pmem_free(dma_va, 0) != -1)
    fail("pmem_free(npages=0) should fail");
}

static void
test_slots_quota_and_reuse(void)
{
  uint64 vas[8];
  uint64 pa = 0;

  // 1. Fill all NPMEM=8 slots; 9th must fail.
  for(int i = 0; i < 8; i++){
    vas[i] = pmem_alloc(1, &pa);
    if(vas[i] == PMEM_FAILED)
      fail("slot fill failed");
    for(int j = 0; j < i; j++){
      if(vas[i] == vas[j])
        fail("duplicate va allocated");
    }
  }
  if(pmem_alloc(1, &pa) != PMEM_FAILED)
    fail("9th mapping should exceed NPMEM");
  for(int i = 0; i < 8; i++){
    if(pmem_free(vas[i], 1) != 0)
      fail("slot free failed");
  }

  // Watermark resets to DEV_DMA_BASE after all slots are freed.
  uint64 again = pmem_alloc(1, &pa);
  if(again == PMEM_FAILED)
    fail("realloc after full free failed");
  if(again != vas[0])
    fail("watermark did not reset to DEV_DMA_BASE");
  if(pmem_free(again, 1) != 0)
    fail("watermark test free failed");

  // 2. Interleaved free/alloc must never collide.
  uint64 v0 = pmem_alloc(1, &pa);
  uint64 v1 = pmem_alloc(1, &pa);
  if(v0 == PMEM_FAILED || v1 == PMEM_FAILED || v1 <= v0)
    fail("interleaved initial alloc failed");
  if(pmem_free(v0, 1) != 0)
    fail("interleaved free v0 failed");
  uint64 v2 = pmem_alloc(1, &pa);
  uint64 v3 = pmem_alloc(1, &pa);
  if(v2 == PMEM_FAILED || v3 == PMEM_FAILED || v2 <= v1 || v3 <= v2)
    fail("interleaved realloc order mismatch");
  if(pmem_free(v1, 1) != 0 || pmem_free(v2, 1) != 0 || pmem_free(v3, 1) != 0)
    fail("interleaved cleanup failed");

  // 3. Total page quota (PMEM_MAX_PAGES = 64).
  uint64 pas32[32];
  uint64 q0 = pmem_alloc(32, pas32);
  uint64 q1 = pmem_alloc(32, pas32);
  if(q0 == PMEM_FAILED || q1 == PMEM_FAILED)
    fail("quota 32+32 alloc failed");
  if(pmem_alloc(1, &pa) != PMEM_FAILED)
    fail("alloc exceeding PMEM_MAX_PAGES should fail");
  if(pmem_free(q0, 32) != 0)
    fail("quota free q0 failed");
  q0 = pmem_alloc(32, pas32);
  if(q0 == PMEM_FAILED)
    fail("quota realloc after free failed");
  if(pmem_free(q0, 32) != 0 || pmem_free(q1, 32) != 0)
    fail("quota cleanup failed");
}

static void
test_guard_page(void)
{
  int st = 0;
  int pid = fork();
  if(pid < 0)
    fail("fork for guard page test failed");
  if(pid == 0){
    uint64 pa = 0;
    uint64 va = pmem_alloc(1, &pa);
    if(va == PMEM_FAILED)
      exit(2);
    // Writing to the trailing unmapped guard page must trap and kill child.
    *(volatile uchar *)(va + PGSIZE) = 0x5a;
    exit(0);
  }
  if(wait(&st) != pid || st == 0)
    fail("trailing guard page write did not fault");
}

static void
test_ipc_grant_direct_copy(void)
{
  int ep = ipc_ep_create();
  if(ep < 0)
    fail("ipc_ep_create failed");
  int cli_cap = ipc_cap_mint(ep, CAP_W, 0);
  int srv_cap = ipc_cap_mint(ep, CAP_R, 0);
  ipc_close(ep);
  if(cli_cap < 0 || srv_cap < 0)
    fail("ipc_cap_mint failed");

  // Allocate a 2-page pmem buffer and copy 512 bytes spanning the page
  // boundary directly via ipc_grant_read / ipc_grant_write (zero bounce copy).
  uint64 pas[2];
  uint64 dma_va = pmem_alloc(2, pas);
  if(dma_va == PMEM_FAILED)
    fail("pmem_alloc for ipc_grant test failed");

  int pid = fork();
  if(pid < 0)
    fail("fork for ipc_grant test failed");
  if(pid == 0){
    ipc_close(srv_cap);
    uchar buf[512];
    for(int i = 0; i < 512; i++)
      buf[i] = (uchar)((i ^ 0x5a) & 0xff);

    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    struct ipc_grant g;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.tag = 0x42;
    g.va = (uint64)buf;
    g.len = sizeof(buf);
    g.flags = IPC_GRANT_R | IPC_GRANT_W;

    if(ipc_call_grant(cli_cap, &req, &rep, &g, 1) != EIPC_OK || rep.status != 0)
      exit(2);
    for(int i = 0; i < 512; i++){
      uchar expected = (uchar)(((i ^ 0x5a) ^ 0xff) & 0xff);
      if(buf[i] != expected)
        exit(3);
    }
    ipc_close(cli_cap);
    exit(0);
  }

  ipc_close(cli_cap);
  struct ipc_request_msg req;
  if(ipc_recv(srv_cap, &req) != EIPC_OK || req.tag != 0x42)
    fail("ipc_recv in grant test failed");

  uchar *cross = (uchar *)(dma_va + PGSIZE - 128);
  if(ipc_grant_read(req.rcvid, 0, cross, 0, 512) != EIPC_OK)
    fail("ipc_grant_read directly into pmem buffer failed");
  for(int i = 0; i < 512; i++){
    if(cross[i] != (uchar)((i ^ 0x5a) & 0xff))
      fail("ipc_grant_read data mismatch in pmem buffer");
    cross[i] ^= 0xff;
  }
  if(ipc_grant_write(req.rcvid, 0, 0, cross, 512) != EIPC_OK)
    fail("ipc_grant_write directly from pmem buffer failed");

  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = 0;
  if(ipc_reply(req.rcvid, &rep) != EIPC_OK)
    fail("ipc_reply in grant test failed");

  int st = 0;
  if(wait(&st) != pid || st != 0)
    fail("ipc_grant client child failed");
  ipc_close(srv_cap);
  if(pmem_free(dma_va, 2) != 0)
    fail("pmem_free after ipc_grant test failed");
}

static void
test_lifecycle(void)
{
  int st = 0;

  // 1. exit() without pmem_free() must clean up pagetable and reclaim pages.
  for(int iter = 0; iter < 4; iter++){
    int pid = fork();
    if(pid < 0)
      fail("fork for exit test failed");
    if(pid == 0){
      uint64 pas[8];
      uint64 va = pmem_alloc(8, pas);
      if(va == PMEM_FAILED)
        exit(2);
      *(volatile uchar *)va = 0x33;
      *(volatile uchar *)(va + 7 * PGSIZE) = 0x44;
      exit(0);
    }
    if(wait(&st) != pid || st != 0)
      fail("child exit with active pmem failed");
  }

  // 2. fork() must NOT inherit parent's pmem mapping (no COW, no PTE leak).
  uint64 pa = 0;
  uint64 pva = pmem_alloc(1, &pa);
  if(pva == PMEM_FAILED)
    fail("parent pmem_alloc failed");
  *(volatile uchar *)pva = 0xab;

  int pid = fork();
  if(pid < 0)
    fail("fork for non-inherit free test failed");
  if(pid == 0){
    if(pmem_free(pva, 1) != -1)
      exit(3);
    exit(0);
  }
  if(wait(&st) != pid || st != 0)
    fail("child pmem_free of parent va should have failed");

  pid = fork();
  if(pid < 0)
    fail("fork for non-inherit fault test failed");
  if(pid == 0){
    // Child must NOT have pva mapped at all.
    *(volatile uchar *)pva = 0xcd;
    exit(0);
  }
  if(wait(&st) != pid || st == 0)
    fail("child access to parent pmem va did not fault");

  if(*(volatile uchar *)pva != 0xab)
    fail("parent pmem corrupted after fork");
  *(volatile uchar *)pva = 0xef;
  if(*(volatile uchar *)pva != 0xef)
    fail("parent pmem write after fork failed");
  if(pmem_free(pva, 1) != 0)
    fail("parent pmem_free after fork failed");

  // 3. exec() with active pmem must clean old pagetable cleanly.
  pid = fork();
  if(pid < 0)
    fail("fork for exec test failed");
  if(pid == 0){
    uint64 pas[2];
    uint64 va = pmem_alloc(2, pas);
    if(va == PMEM_FAILED)
      exit(4);
    *(volatile uchar *)va = 0x77;
    char *argv[] = { "pmemtest", "--exec-ok", 0 };
    exec("pmemtest", argv);
    exit(5);
  }
  if(wait(&st) != pid || st != 0)
    fail("child exec with active pmem failed");
}

int
main(int argc, char *argv[])
{
  if(argc == 2 && strcmp(argv[1], "--exec-ok") == 0)
    exit(0);

  test_single_page();
  test_multipage_noncontig();
  test_invalid_args_and_rollback();
  test_slots_quota_and_reuse();
  test_guard_page();
  test_ipc_grant_direct_copy();
  test_lifecycle();

  printf("pmemtest: ALL_OK\n");
  exit(0);
}

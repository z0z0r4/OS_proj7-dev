// SPDX-License-Identifier: BSD-2-Clause
//
// Focused verification suite for user-space console stack (uartd + consoled + vfsd).
// Covers devinfo(), UART0_IRQ exclusive authority gating, edge-case
// reads/writes, lazy-page fault-in across grants, and multi-writer concurrency.
//

#include "kernel/include/types.h"
#include "kernel/include/memlayout.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "kernel/include/ipc.h"
#include "kernel/include/devdrv.h"
#include "kernel/include/syscall.h"
#include "abi/pm_abi.h"
#include "user/lib/user.h"

#define DUMMY_MMIO_PA 0x10000000UL
#define DUMMY_MMIO_SZ 4096UL
#define BULK_TX_SZ    6000

static char bulk_tx_buf[BULK_TX_SZ];

static void
fail(const char *msg)
{
  printf("constest: FAIL: %s\n", msg);
  exit(1);
}

static void
test_devinfo_and_security(void)
{
  struct dev_info info;
  memset(&info, 0, sizeof(info));

  // Unprivileged processes must be denied devinfo() so hardware PAs/IRQs never leak.
  if(devinfo(DEV_ID_UART0, &info) != -1)
    fail("unprivileged devinfo(DEV_ID_UART0) should fail");
  if(devinfo(DEV_ID_BLK0, &info) != -1)
    fail("unprivileged devinfo(DEV_ID_BLK0) should fail");
  if(info.pa != 0 || info.size != 0 || info.irq != 0)
    fail("rejected devinfo() leaked hardware descriptor fields");
  if(devinfo(999, &info) != -1)
    fail("devinfo(invalid) should fail");
  if(devinfo(DEV_ID_UART0, (struct dev_info *)0) != -1)
    fail("devinfo(NULL) should fail");

  // Unprivileged processes must not grant/hijack/manipulate UART0_IRQ/DEV_ID_UART0.
  struct proc_priv priv;
  memset(&priv, 0, sizeof(priv));
  priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_IRQ | SYSCALL_MASK_DEV;
  priv.irq_mask = (1ULL << UART0_IRQ);
  priv.dev_mask = (1U << DEV_ID_UART0);
  if(proc_set_priv(getpid(), &priv) != -1)
    fail("unprivileged proc_set_priv should fail");

  int ep = ipc_ep_create();
  if(ep < 0)
    fail("ipc_ep_create failed");
  int rcap = ipc_cap_mint(ep, CAP_R, 0);
  if(rcap < 0)
    fail("ipc_cap_mint CAP_R failed");

  if(irq_bind(UART0_IRQ, rcap, 1) != -1)
    fail("unprivileged irq_bind(UART0_IRQ) should return -1");
  if(irq_ack(UART0_IRQ, rcap) != -1)
    fail("unprivileged irq_ack should return -1");
  if(irq_enable(UART0_IRQ, rcap) != -1)
    fail("unprivileged irq_enable should return -1");
  if(irq_disable(UART0_IRQ, rcap) != -1)
    fail("unprivileged irq_disable should return -1");
  if(irq_unbind(UART0_IRQ, rcap) != -1)
    fail("unprivileged irq_unbind should return -1");

  ipc_close(rcap);
  ipc_close(ep);

  if(dvmmap(DUMMY_MMIO_PA, DUMMY_MMIO_SZ) != (uint64)-1)
    fail("unprivileged dvmmap should fail");
  uint64 pa = 0;
  if(pmem_alloc(1, &pa) != (uint64)-1)
    fail("unprivileged pmem_alloc should fail");
}

static void
test_write_edge_cases(void)
{
  char dummy = 'x';
  if(write(1, &dummy, 0) != 0)
    fail("write(1, valid, 0) != 0");
  if(write(1, (void *)0xdeadbeef000UL, 16) != -1)
    fail("write(1, bad_va, 16) should fail");

  // Lazy sbrk page write (exercises vmfault_proc via ipc_grant_read).
  char *lazy = sbrklazy(4096);
  if(lazy == SBRK_ERROR)
    fail("sbrklazy failed");
  const char *tok = "CT_LAZY_OK\n";
  int tlen = strlen(tok);
  memmove(lazy, tok, tlen);
  if(write(1, lazy, tlen) != tlen)
    fail("lazy page console write failed");

  // Multi-chunk write exceeding stage buffers.
  char big[1200];
  memset(big, '.', sizeof(big));
  big[0] = '[';
  big[sizeof(big) - 2] = ']';
  big[sizeof(big) - 1] = '\n';
  if(write(1, big, sizeof(big)) != (int)sizeof(big))
    fail("large console write failed");
}

static void
test_init_kill_protection(void)
{
  if(findpid("init") != 1)
    fail("init not found before kill test");

  // Ordinary users must not be able to terminate the system supervisor.
  if(kill(1) != -1)
    fail("kill(1) should be rejected");

  // Give init a scheduling window: if killed was wrongly set, its trap
  // return path would call kexit() and panic before this check.
  pause(2);
  if(findpid("init") != 1)
    fail("init disappeared after rejected kill(1)");

  // Rejection must be idempotent and still leave no side effects.
  if(kill(1) != -1)
    fail("second kill(1) should be rejected");
  pause(2);
  if(findpid("init") != 1)
    fail("init disappeared after second rejected kill(1)");

  // The ordinary fork/wait path must remain usable afterwards.
  int pid = fork();
  if(pid < 0)
    fail("fork after rejected kill(1) failed");
  if(pid == 0)
    exit(0);
  if(wait(0) != pid)
    fail("wait after rejected kill(1) failed");
}

static void
test_read_edge_and_kill(void)
{
  char buf[16];
  if(read(0, buf, 0) != 0)
    fail("read(0, valid, 0) != 0");

  // Blocked reader killed by parent must exit promptly without wedging console.
  int pid = fork();
  if(pid < 0)
    fail("fork blocked reader failed");
  if(pid == 0){
    char c;
    int r = read(0, &c, 1);
    exit(r < 0 ? 0 : 2);
  }
  pause(2);
  if(kill(pid) != 0)
    fail("kill blocked reader failed");
  int st = -1;
  if(wait(&st) != pid)
    fail("wait killed reader failed");
}

static void
test_concurrent_writers(void)
{
  const int nkids = 4;
  int pids[4];
  for(int i = 0; i < nkids; i++){
    pids[i] = fork();
    if(pids[i] < 0)
      fail("fork concurrent writer failed");
    if(pids[i] == 0){
      char line[32];
      memset(line, 'A' + i, 24);
      line[24] = '\n';
      for(int j = 0; j < 8; j++){
        if(write(1, line, 25) != 25)
          exit(1);
      }
      exit(0);
    }
  }
  for(int i = 0; i < nkids; i++){
    int st = -1;
    if(wait(&st) < 0 || st != 0)
      fail("concurrent writer child failed");
  }
}

static void
test_bulk_write_and_kill_isolation(void)
{
  // Exceed uartd TX_BUF_SZ (4096 B) across concurrent writers while exercising
  // pipes, filesystem ops, fork/exit hooks, and mid-write kill cleanup in vfsd.
  for(int i = 0; i < BULK_TX_SZ; i++)
    bulk_tx_buf[i] = ((i % 80) == 79) ? '\n' : ('a' + (i % 26));
  bulk_tx_buf[BULK_TX_SZ - 1] = '\n';

  int victim = fork();
  if(victim < 0)
    fail("fork killed bulk writer failed");
  if(victim == 0){
    for(int r = 0; r < 8; r++){
      if(write(1, bulk_tx_buf, BULK_TX_SZ) != BULK_TX_SZ)
        exit(1);
    }
    exit(0);
  }

  int writer = fork();
  if(writer < 0)
    fail("fork completing bulk writer failed");
  if(writer == 0){
    if(write(1, bulk_tx_buf, BULK_TX_SZ) != BULK_TX_SZ)
      exit(1);
    exit(0);
  }

  // Concurrent pipe, filesystem, and fork/exit activity through vfsd while
  // console TX is saturated.
  int pfd[2];
  if(pipe(pfd) < 0)
    fail("pipe during bulk console write failed");
  const char *ptok = "CT_PIPE_ASYNC_71";
  int plen = strlen(ptok);
  if(write(pfd[1], ptok, plen) != plen)
    fail("pipe write during bulk console write failed");
  char pbuf[32];
  memset(pbuf, 0, sizeof(pbuf));
  if(read(pfd[0], pbuf, plen) != plen || strcmp(pbuf, ptok) != 0)
    fail("pipe readback during bulk console write failed");
  close(pfd[0]);
  close(pfd[1]);

  int ffd = open("/ct_async_probe", O_CREATE | O_RDWR | O_TRUNC);
  if(ffd < 0)
    fail("file open during bulk console write failed");
  if(write(ffd, ptok, plen) != plen)
    fail("file write during bulk console write failed");
  close(ffd);
  ffd = open("/ct_async_probe", O_RDONLY);
  if(ffd < 0)
    fail("file reopen during bulk console write failed");
  memset(pbuf, 0, sizeof(pbuf));
  if(read(ffd, pbuf, plen) != plen || strcmp(pbuf, ptok) != 0)
    fail("file readback during bulk console write failed");
  close(ffd);
  if(unlink("/ct_async_probe") < 0)
    fail("file unlink during bulk console write failed");

  // Kill the looping bulk writer mid-flight and reap both children in any order.
  (void)kill(victim);
  int got_victim = 0;
  int got_writer = 0;
  for(int i = 0; i < 2; i++){
    int st = -1;
    int wpid = wait(&st);
    if(wpid == victim){
      got_victim = 1;
    } else if(wpid == writer){
      if(st != 0)
        fail("completing bulk writer exited with error");
      got_writer = 1;
    } else {
      fail("wait returned unexpected child pid");
    }
  }
  if(!got_victim || !got_writer)
    fail("missing bulk writer child exit");

  const char *post = "\nconstest: POST_KILL_WRITE_OK\n";
  int post_len = strlen(post);
  if(write(1, post, post_len) != post_len)
    fail("post-kill console write failed");

  printf("constest: ASYNC_TX_OK=%d\n", BULK_TX_SZ);
}

int
main(void)
{
  test_devinfo_and_security();
  test_write_edge_cases();
  test_init_kill_protection();
  test_read_edge_and_kill();
  test_concurrent_writers();
  test_bulk_write_and_kill_isolation();

  printf("constest: ALL_OK\n");
  exit(0);
}

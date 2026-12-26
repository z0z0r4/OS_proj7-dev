// SPDX-License-Identifier: BSD-2-Clause
//
// Security verification for pinned DMA physical memory (pmem_alloc / pmem_free).
// Because pmem_alloc() is restricted to the DEV_ID_BLK0 driver granted
// SYSCALL_MASK_DMA via proc_set_priv() (XV6-SEC-002), an ordinary shell-launched
// process must be denied allocating pinned physical pages or freeing DMA VAs.
//

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/devdrv.h"
#include "kernel/include/syscall.h"
#include "abi/pm_abi.h"
#include "user/lib/user.h"

#define PMEM_FAILED ((uint64)-1)

static void
fail(const char *msg)
{
  printf("pmemtest: FAIL: %s\n", msg);
  exit(1);
}

int
main(void)
{
  uint64 pa = 0;
  uint64 pas[4];
  memset(pas, 0, sizeof(pas));

  struct proc_priv priv;
  memset(&priv, 0, sizeof(priv));
  priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_DEV | SYSCALL_MASK_DMA;
  priv.dev_mask = (1U << DEV_ID_BLK0);
  if(proc_set_priv(getpid(), &priv) != -1)
    fail("unprivileged proc_set_priv(DEV_ID_BLK0) unexpectedly succeeded");

  // Unprivileged processes must be rejected for valid and invalid requests alike.
  if(pmem_alloc(1, &pa) != PMEM_FAILED)
    fail("unprivileged single-page pmem_alloc unexpectedly succeeded");
  if(pmem_alloc(4, pas) != PMEM_FAILED)
    fail("unprivileged multi-page pmem_alloc unexpectedly succeeded");
  if(pmem_alloc(0, &pa) != PMEM_FAILED)
    fail("zero-page pmem_alloc unexpectedly succeeded");
  if(pmem_alloc(1, (uint64 *)0) != PMEM_FAILED)
    fail("NULL pas_out pmem_alloc unexpectedly succeeded");
  if(pmem_free(0, 1) != -1)
    fail("unprivileged pmem_free(0) unexpectedly succeeded");

  printf("pmemtest: ALL_OK\n");
  exit(0);
}

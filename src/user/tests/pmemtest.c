// SPDX-License-Identifier: BSD-2-Clause
//
// Security verification for pinned DMA physical memory (pmem_alloc / pmem_free).
// Because pmem_alloc() is restricted to PFLAG_SERVICE drivers and initproc
// (XV6-SEC-002), an ordinary shell-launched process must be denied allocating
// pinned physical pages or freeing unowned DMA virtual addresses.
//

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/devdrv.h"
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

  if(dev_grant(getpid(), DEV_ID_BLK0) != -1)
    fail("unprivileged dev_grant(DEV_ID_BLK0) unexpectedly succeeded");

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

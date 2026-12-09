// SPDX-License-Identifier: BSD-2-Clause
//
// Security verification for user-space MMIO mapping (dvmmap / dvmunmap).
// Because dvmmap() is restricted to PFLAG_SERVICE drivers and initproc
// (XV6-SEC-001), an ordinary shell-launched process must be denied mapping
// both whitelisted device MMIO ranges and arbitrary physical addresses.
//

#include "kernel/types.h"
#include "include/stat.h"
#include "kernel/devdrv.h"
#include "user/user.h"

#define MAP_FAILED ((uint64)-1)

static void
fail(const char *msg)
{
  printf("dvmmaptest: FAIL: %s\n", msg);
  exit(1);
}

int
main(void)
{
  struct dev_info uart_info, blk_info;
  if(devinfo(DEV_ID_UART0, &uart_info) != 0)
    fail("devinfo(DEV_ID_UART0) failed");
  if(devinfo(DEV_ID_BLK0, &blk_info) != 0)
    fail("devinfo(DEV_ID_BLK0) failed");

  // Unprivileged processes must be rejected even for whitelisted device ranges.
  if(dvmmap(uart_info.pa, uart_info.size) != MAP_FAILED)
    fail("unprivileged uart0 dvmmap unexpectedly succeeded");
  if(dvmmap(blk_info.pa, blk_info.size) != MAP_FAILED)
    fail("unprivileged blk0 dvmmap unexpectedly succeeded");

  // Invalid sizes, wraparound, and non-whitelisted addresses must also fail.
  if(dvmmap(uart_info.pa, 0) != MAP_FAILED)
    fail("zero-size dvmmap unexpectedly succeeded");
  if(dvmmap((uint64)-0x1000UL, 0x2000UL) != MAP_FAILED)
    fail("wraparound dvmmap unexpectedly succeeded");
  if(dvmunmap(0, 4096) != -1)
    fail("unprivileged dvmunmap(0) unexpectedly succeeded");

  printf("dvmmaptest: ALL_OK\n");
  exit(0);
}

// SPDX-License-Identifier: BSD-2-Clause
//
// Security verification for user-space MMIO mapping (dvmmap / dvmunmap).
// Because dvmmap() is restricted to drivers granted SYSCALL_MASK_DEV + dev_mask
// via proc_set_priv() (XV6-SEC-001), an ordinary shell-launched process must be
// denied mapping both whitelisted device MMIO ranges and arbitrary physical addresses.
//

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/devdrv.h"
#include "kernel/include/syscall.h"
#include "abi/pm_abi.h"
#include "user/lib/user.h"

#define MAP_FAILED      ((uint64)-1)
#define DUMMY_MMIO_PA_A 0x10000000UL
#define DUMMY_MMIO_PA_B 0x20000000UL
#define DUMMY_MMIO_SZ   4096UL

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
  memset(&uart_info, 0, sizeof(uart_info));
  memset(&blk_info, 0, sizeof(blk_info));
  if(devinfo(DEV_ID_UART0, &uart_info) != -1)
    fail("unprivileged devinfo(DEV_ID_UART0) unexpectedly succeeded");
  if(devinfo(DEV_ID_BLK0, &blk_info) != -1)
    fail("unprivileged devinfo(DEV_ID_BLK0) unexpectedly succeeded");
  if(uart_info.pa != 0 || blk_info.pa != 0)
    fail("rejected devinfo() leaked physical addresses");

  struct proc_priv priv;
  memset(&priv, 0, sizeof(priv));
  priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_DEV;
  priv.dev_mask = (1U << DEV_ID_UART0);
  if(proc_set_priv(getpid(), &priv) != -1)
    fail("unprivileged proc_set_priv(DEV_ID_UART0) unexpectedly succeeded");
  priv.dev_mask = (1U << DEV_ID_BLK0);
  if(proc_set_priv(getpid(), &priv) != -1)
    fail("unprivileged proc_set_priv(DEV_ID_BLK0) unexpectedly succeeded");
  if(proc_set_priv(getpid(), 0) != -1)
    fail("unprivileged proc_set_priv(NULL) unexpectedly succeeded");

  // Unprivileged processes must be rejected for page-aligned device/physical ranges.
  if(dvmmap(DUMMY_MMIO_PA_A, DUMMY_MMIO_SZ) != MAP_FAILED)
    fail("unprivileged dvmmap(PA_A) unexpectedly succeeded");
  if(dvmmap(DUMMY_MMIO_PA_B, DUMMY_MMIO_SZ) != MAP_FAILED)
    fail("unprivileged dvmmap(PA_B) unexpectedly succeeded");

  // Invalid sizes, wraparound, and unmapping must also fail.
  if(dvmmap(DUMMY_MMIO_PA_A, 0) != MAP_FAILED)
    fail("zero-size dvmmap unexpectedly succeeded");
  if(dvmmap((uint64)-0x1000UL, 0x2000UL) != MAP_FAILED)
    fail("wraparound dvmmap unexpectedly succeeded");
  if(dvmunmap(0, 4096) != -1)
    fail("unprivileged dvmunmap(0) unexpectedly succeeded");

  printf("dvmmaptest: ALL_OK\n");
  exit(0);
}

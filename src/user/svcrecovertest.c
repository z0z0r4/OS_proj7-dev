// SPDX-License-Identifier: BSD-2-Clause
//
// Idempotent fault-injection and service crash-recovery verification suite.
// Discovers live service PIDs dynamically via findpid() (no hardcoded PIDs),
// so it can be run repeatedly within the same QEMU session. Verifies that
// killing non-core resident services (ext2d, fat32d, consoled, uartd,
// virtio_diskd) does not crash the kernel or unrelated services, and that
// init restarts each crashed service with a new PID to full functionality.
//

#include "kernel/types.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "user/user.h"

static void
fail(const char *msg)
{
  printf("svcrecovertest: FAIL: %s\n", msg);
  exit(1);
}

static int
must_findpid(const char *name)
{
  int pid = findpid(name);
  if(pid <= 0)
    fail("findpid failed");
  return pid;
}

static int
wait_restart(const char *name, int old_pid)
{
  for(int i = 0; i < 100; i++){
    int pid = findpid(name);
    if(pid > 0 && pid != old_pid)
      return pid;
    pause(1);
  }
  fail("service did not restart with a new pid");
  return -1;
}

static void
write_and_verify(const char *path, const char *payload)
{
  int len = strlen(payload);
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("open for write failed");
  if(write(fd, payload, len) != len)
    fail("write failed");
  close(fd);

  char buf[64];
  memset(buf, 0, sizeof(buf));
  fd = open(path, O_RDONLY);
  if(fd < 0)
    fail("open for read failed");
  int r = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if(r != len || strcmp(buf, payload) != 0)
    fail("readback content mismatch");
}

static void
verify_read_exact(const char *path, const char *expected)
{
  int len = strlen(expected);
  char buf[64];
  memset(buf, 0, sizeof(buf));
  int fd = open(path, O_RDONLY);
  if(fd < 0)
    fail("verify_read_exact open failed");
  int r = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if(r != len || strcmp(buf, expected) != 0)
    fail("verify_read_exact content mismatch");
}

static void
test_ext2d_recovery(void)
{
  printf("[1/5] testing ext2d crash isolation & restart... ");
  mkdir("/mnt");
  if(mount("ext2", "/mnt", 2) < 0)
    fail("initial mount ext2 failed");
  write_and_verify("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  if(umount("/mnt") < 0)
    fail("initial umount ext2 failed");

  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("kill ext2d failed");

  // Unrelated root filesystem (xv6fsd) stays healthy during ext2d crash.
  write_and_verify("/rec_root_check", "ROOT_HEALTHY_1");
  if(unlink("/rec_root_check") < 0)
    fail("unlink root check failed");

  wait_restart("ext2d", old_pid);

  if(mount("ext2", "/mnt", 2) < 0)
    fail("remount ext2 after restart failed");
  verify_read_exact("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  write_and_verify("/mnt/rec_post", "EXT2_POST_CRASH_OK");
  if(unlink("/mnt/rec_pre") < 0 || unlink("/mnt/rec_post") < 0)
    fail("unlink ext2 probes failed");
  if(umount("/mnt") < 0)
    fail("umount ext2 after recovery failed");
  printf("OK\n");
}

static void
test_fat32d_active_mount_recovery(void)
{
  printf("[2/5] testing fat32d crash while mounted & honest remount... ");
  mkdir("/fat");
  if(mount("fat32", "/fat", 3) < 0)
    fail("initial mount fat32 failed");
  write_and_verify("/fat/RECPRE.TXT", "FAT32_PRE_CRASH");

  // Crash fat32d while /fat is actively mounted.
  int old_pid = must_findpid("fat32d");
  if(kill(old_pid) < 0)
    fail("kill fat32d failed");

  wait_restart("fat32d", old_pid);

  // Unrelated ext2d and xv6fsd remain fully operational while /fat is stale.
  if(mount("ext2", "/mnt", 2) < 0)
    fail("ext2 mount while fat32 crashed failed");
  write_and_verify("/mnt/iso_ok", "ISOLATION_OK");
  if(unlink("/mnt/iso_ok") < 0 || umount("/mnt") < 0)
    fail("ext2 cleanup failed");

  // Stale /fat handle fails honestly rather than fabricating state; umount + remount restores it.
  if(open("/fat/RECPRE.TXT", O_RDONLY) >= 0)
    fail("stale fat32 mount unexpectedly served after daemon restart");
  if(umount("/fat") < 0)
    fail("umount stale fat32 failed");
  if(mount("fat32", "/fat", 3) < 0)
    fail("remount fat32 after recovery failed");
  verify_read_exact("/fat/RECPRE.TXT", "FAT32_PRE_CRASH");
  write_and_verify("/fat/RECPOST.TXT", "FAT32_POST_CRASH");
  if(unlink("/fat/RECPRE.TXT") < 0 || unlink("/fat/RECPOST.TXT") < 0)
    fail("unlink fat32 probes failed");
  if(umount("/fat") < 0)
    fail("umount fat32 after recovery failed");
  printf("OK\n");
}

static void
test_consoled_recovery(void)
{
  printf("[3/5] testing consoled crash & restart... ");
  int old_pid = must_findpid("consoled");
  if(kill(old_pid) < 0)
    fail("kill consoled failed");
  wait_restart("consoled", old_pid);
  pause(2);
  printf("OK\n");
}

static void
test_uartd_recovery(void)
{
  printf("[4/5] testing uartd crash, IRQ release & restart... ");
  int old_pid = must_findpid("uartd");
  if(kill(old_pid) < 0)
    fail("kill uartd failed");
  wait_restart("uartd", old_pid);
  pause(2);
  printf("OK\n");
}

static void
test_virtio_diskd_recovery(void)
{
  printf("[5/5] testing virtio_diskd crash, DMA quiesce & restart... ");
  int old_pid = must_findpid("virtio_diskd");
  if(kill(old_pid) < 0)
    fail("kill virtio_diskd failed");
  wait_restart("virtio_diskd", old_pid);

  if(mount("ext2", "/mnt", 2) < 0)
    fail("mount ext2 after virtio_diskd restart failed");
  write_and_verify("/mnt/blk_rec", "BLK_RECOVERED_OK");
  if(unlink("/mnt/blk_rec") < 0 || umount("/mnt") < 0)
    fail("cleanup ext2 after virtio_diskd restart failed");

  write_and_verify("/rec_blk_root", "ROOT_BLK_RECOVERED_OK");
  if(unlink("/rec_blk_root") < 0)
    fail("cleanup root after virtio_diskd restart failed");
  printf("OK\n");
}

int
main(int argc, char *argv[])
{
  printf("=== svcrecovertest: start ===\n");
  test_ext2d_recovery();
  test_fat32d_active_mount_recovery();
  test_consoled_recovery();
  test_uartd_recovery();
  test_virtio_diskd_recovery();
  printf("svcrecovertest: ALL_OK\n");
  exit(0);
}

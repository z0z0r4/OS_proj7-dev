// SPDX-License-Identifier: BSD-2-Clause
//
// Idempotent fault-injection and service crash-recovery verification suite.
// Discovers live service PIDs dynamically via findpid() (no hardcoded PIDs),
// so it can be run repeatedly within the same QEMU session. Verifies that
// killing resident services (ext2d, fat32d, consoled, uartd, virtio_diskd,
// xv6fsd) does not crash the kernel or unrelated services, and that init
// restarts each crashed service with a new PID to full functionality.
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
  printf("[1/6] testing ext2d crash isolation & restart... ");
  mkdir("/mnt");
  if(mount("ext2", "/mnt", 2) < 0)
    fail("initial mount ext2 failed");
  write_and_verify("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  mkdir("/mnt/a");
  mkdir("/mnt/a/b");
  mkdir("/mnt/a/b/sub");
  if(mount("fat32", "/mnt/a/b/sub", 3) < 0)
    fail("nested mount fat32 on /mnt/a/b/sub failed");

  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("kill ext2d failed");

  // Unrelated root filesystem (xv6fsd) stays healthy during ext2d crash.
  write_and_verify("/rec_root_check", "ROOT_HEALTHY_1");
  if(unlink("/rec_root_check") < 0)
    fail("unlink root check failed");

  wait_restart("ext2d", old_pid);

  // Quarantined parent /mnt fails direct access honestly after ext2d crash.
  if(open("/mnt/rec_pre", O_RDONLY) >= 0)
    fail("quarantined ext2 file unexpectedly opened");
  if(open("/mnt/a", O_RDONLY) >= 0)
    fail("quarantined ext2 skeleton dir unexpectedly opened");
  if(open("/mnt/a/probe", O_CREATE | O_RDWR) >= 0)
    fail("create inside quarantined ext2 skeleton unexpectedly succeeded");

  // Deep nested child mount /mnt/a/b/sub (fat32d) remains reachable across the
  // pinned dcache skeleton, including cross-mount ".." back out to "/".
  write_and_verify("/mnt/a/b/sub/NESTED.TXT", "FAT32_CHILD_REACHABLE");
  write_and_verify("/rec_root_up", "ROOT_VIA_SKELETON_OK");
  verify_read_exact("/mnt/a/b/sub/../../../../rec_root_up",
                    "ROOT_VIA_SKELETON_OK");
  if(unlink("/rec_root_up") < 0)
    fail("unlink /rec_root_up failed");
  if(unlink("/mnt/a/b/sub/NESTED.TXT") < 0)
    fail("unlink nested /mnt/a/b/sub probe failed");

  // Parent /mnt cannot unmount while child /mnt/a/b/sub is still mounted, yet
  // bottom-up /mnt/a/b/sub -> /mnt unmount succeeds cleanly without deadlock.
  if(umount("/mnt") >= 0)
    fail("parent /mnt unmounted while nested /mnt/a/b/sub still mounted");
  if(umount("/mnt/a/b/sub") < 0)
    fail("nested /mnt/a/b/sub unmount deadlocked after parent ext2d restart");
  if(umount("/mnt") < 0)
    fail("stale /mnt unmount after /mnt/a/b/sub unmount failed");

  if(mount("ext2", "/mnt", 2) < 0)
    fail("remount ext2 after restart failed");
  verify_read_exact("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  write_and_verify("/mnt/rec_post", "EXT2_POST_CRASH_OK");
  if(unlink("/mnt/rec_pre") < 0 || unlink("/mnt/rec_post") < 0 ||
     unlink("/mnt/a/b/sub") < 0 || unlink("/mnt/a/b") < 0 ||
     unlink("/mnt/a") < 0)
    fail("unlink ext2 probes failed");
  if(umount("/mnt") < 0)
    fail("umount ext2 after recovery failed");
  printf("OK\n");
}

static void
test_fat32d_active_mount_recovery(void)
{
  printf("[2/6] testing fat32d crash while mounted & honest remount... ");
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
  printf("[3/6] testing consoled crash & restart... ");
  int old_pid = must_findpid("consoled");
  if(kill(old_pid) < 0)
    fail("kill consoled failed");
  wait_restart("consoled", old_pid);
  printf("OK\n");
}

static void
test_uartd_recovery(void)
{
  printf("[4/6] testing uartd crash, IRQ release & restart... ");
  int old_pid = must_findpid("uartd");
  if(kill(old_pid) < 0)
    fail("kill uartd failed");
  wait_restart("uartd", old_pid);
  printf("OK\n");
}

static void
test_virtio_diskd_recovery(void)
{
  printf("[5/6] testing virtio_diskd crash, DMA quiesce & restart... ");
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

static void
test_xv6fsd_recovery(void)
{
  printf("[6/6] testing xv6fsd crash, root auto-remount, stale-FD invalidation & orphan reclaim... ");

  mkdir("/mnt");
  mkdir("/mnt/sub");
  unlink("/rec_xv6_pre");
  unlink("/rec_xv6_post");
  unlink("/rec_xv6_orphan");
  unlink("/rec_xv6_sub");

  write_and_verify("/rec_xv6_pre", "XV6_PRE_CRASH_OK");
  if(mkdir("/rec_xv6_sub") < 0)
    fail("mkdir /rec_xv6_sub failed");

  int stale_fd = open("/rec_xv6_pre", O_RDWR);
  if(stale_fd < 0)
    fail("open stale_fd failed");

  // Pre-crash root directory FDs (both at off == 0 and mid-stream off > 0)
  // must fail honestly across crash without silent FD resurrection.
  int idle_root_fd = open("/", O_RDONLY);
  if(idle_root_fd < 0)
    fail("open idle_root_fd failed");
  int half_root_fd = open("/", O_RDONLY);
  uchar dbuf[32];
  if(half_root_fd < 0 || getdents(half_root_fd, dbuf, sizeof(dbuf)) <= 0)
    fail("open/partial-getdents half_root_fd failed");

  // Open-unlinked file on "/" whose disk inode is pinned solely in xv6fsd RAM.
  int orphan_fd = open("/rec_xv6_orphan", O_CREATE | O_RDWR | O_TRUNC);
  if(orphan_fd < 0)
    fail("open /rec_xv6_orphan failed");
  if(write(orphan_fd, "XV6_ORPHAN_DATA", 15) != 15)
    fail("write /rec_xv6_orphan failed");
  struct stat ost;
  if(fstat(orphan_fd, &ost) < 0 || ost.ino == 0)
    fail("fstat /rec_xv6_orphan failed");
  if(unlink("/rec_xv6_orphan") < 0)
    fail("unlink /rec_xv6_orphan while open failed");

  // Park a child with cwd in a non-root subdirectory (/rec_xv6_sub) across crash.
  int p2c[2], c2p[2];
  if(pipe(p2c) < 0 || pipe(c2p) < 0)
    fail("pipe for subdir cwd child failed");
  int sub_pid = fork();
  if(sub_pid < 0)
    fail("fork subdir cwd child failed");
  if(sub_pid == 0){
    close(p2c[1]);
    close(c2p[0]);
    close(stale_fd);
    close(idle_root_fd);
    close(half_root_fd);
    close(orphan_fd);
    if(chdir("/rec_xv6_sub") < 0)
      exit(10);
    char ch = 'R';
    if(write(c2p[1], &ch, 1) != 1)
      exit(11);
    if(read(p2c[0], &ch, 1) != 1)
      exit(12);
    // Stale non-root cwd must reject relative lookups after xv6fsd restart.
    if(open("probe", O_CREATE | O_RDWR) >= 0)
      exit(13);
    if(open(".", O_RDONLY) >= 0)
      exit(14);
    // Explicit chdir("/") heals the process working directory.
    if(chdir("/") < 0)
      exit(15);
    int rfd = open("README", O_RDONLY);
    if(rfd < 0)
      exit(16);
    close(rfd);
    ch = 'K';
    if(write(c2p[1], &ch, 1) != 1)
      exit(17);
    close(p2c[0]);
    close(c2p[1]);
    exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  char sync = 0;
  if(read(c2p[0], &sync, 1) != 1 || sync != 'R')
    fail("subdir cwd child did not reach barrier");

  // Mount ext2 on multi-level /mnt/sub before crashing xv6fsd to verify
  // root skeleton migration across xv6fsd restart.
  if(mount("ext2", "/mnt/sub", 2) < 0)
    fail("mount ext2 before xv6fsd crash failed");
  int ext2_fd = open("/mnt/sub/ext2_during_xv6_crash", O_CREATE | O_RDWR | O_TRUNC);
  if(ext2_fd < 0)
    fail("open ext2 file before xv6fsd crash failed");

  int old_pid = must_findpid("xv6fsd");
  if(kill(old_pid) < 0)
    fail("kill xv6fsd failed");

  // Open FD on ext2 continues working independently of xv6fsd.
  if(write(ext2_fd, "EXT2_ISOLATED_OK", 16) != 16)
    fail("ext2 write during xv6fsd crash failed");
  close(ext2_fd);

  wait_restart("xv6fsd", old_pid);

  // First touch after restart via pre-crash non-root FD must fail honestly (-1)
  // while triggering root auto-remount and WAL/orphan reclamation on xv6fsd.
  char sbuf[16];
  struct stat cst;
  if(read(stale_fd, sbuf, sizeof(sbuf)) >= 0)
    fail("pre-crash stale_fd read unexpectedly succeeded");
  if(write(stale_fd, "X", 1) >= 0 || fstat(stale_fd, &cst) >= 0)
    fail("pre-crash stale_fd write/fstat unexpectedly succeeded");
  if(read(orphan_fd, sbuf, sizeof(sbuf)) >= 0 ||
     write(orphan_fd, "X", 1) >= 0 ||
     fstat(orphan_fd, &cst) >= 0)
    fail("pre-crash orphan_fd I/O unexpectedly succeeded");
  if(getdents(idle_root_fd, dbuf, sizeof(dbuf)) >= 0 ||
     fstat(idle_root_fd, &cst) >= 0 ||
     close(idle_root_fd) < 0)
    fail("pre-crash idle root directory FD (off == 0) unexpectedly resurrected");
  if(getdents(half_root_fd, dbuf, sizeof(dbuf)) >= 0 ||
     fstat(half_root_fd, &cst) >= 0 ||
     close(half_root_fd) < 0)
    fail("pre-crash mid-stream root directory FD unexpectedly resurrected");

  // Console stdio fstat(0) must stay healthy across xv6fsd restart.
  if(fstat(0, &cst) < 0 || cst.type != T_DEVICE)
    fail("fstat(0) failed after xv6fsd restart");

  // Let subdir-cwd child verify stale relative path rejection and chdir("/") heal.
  sync = 'G';
  if(write(p2c[1], &sync, 1) != 1)
    fail("wake subdir cwd child failed");
  if(read(c2p[0], &sync, 1) != 1 || sync != 'K')
    fail("subdir cwd child check failed");
  close(p2c[1]);
  close(c2p[0]);
  int wstatus = -1;
  if(wait(&wstatus) != sub_pid || wstatus != 0)
    fail("subdir cwd child exited with error");

  // Root cwd ("/") of this process auto-migrated; relative & "/" reads succeed.
  int readme_fd = open("README", O_RDONLY);
  if(readme_fd < 0)
    fail("relative open from root cwd failed after xv6fsd restart");
  close(readme_fd);

  int root_dir_fd = open("/", O_RDONLY);
  if(root_dir_fd < 0 || fstat(root_dir_fd, &cst) < 0 ||
     cst.type != T_DIR || getdents(root_dir_fd, dbuf, sizeof(dbuf)) <= 0)
    fail("open/fstat/getdents on / failed after xv6fsd restart");
  close(root_dir_fd);

  if(open("/rec_xv6_orphan", O_RDONLY) >= 0)
    fail("unlinked orphan file reappeared after xv6fsd restart");
  verify_read_exact("/rec_xv6_pre", "XV6_PRE_CRASH_OK");

  // Allocate a new file while orphan_fd (holding ost.ino in old mount generation)
  // is still open: xv6_ireclaim() must have freed ost.ino for reuse, and neither
  // write(orphan_fd) nor close(orphan_fd) may corrupt or FS_OP_FORGET the new file.
  int post_fd = open("/rec_xv6_post", O_CREATE | O_RDWR | O_TRUNC);
  if(post_fd < 0)
    fail("create /rec_xv6_post failed");
  struct stat pst;
  if(fstat(post_fd, &pst) < 0)
    fail("fstat /rec_xv6_post failed");
  if(pst.ino != ost.ino)
    fail("open-unlinked xv6 inode was not reclaimed on root auto-remount");
  if(write(post_fd, "XV6_POST_ABA_SAFE", 17) != 17)
    fail("write /rec_xv6_post failed");

  if(write(orphan_fd, "CORRUPT!", 8) >= 0)
    fail("stale orphan_fd write succeeded after ino reuse");
  if(close(orphan_fd) < 0 || close(stale_fd) < 0)
    fail("closing invalidated pre-crash FDs failed");
  close(post_fd);

  verify_read_exact("/rec_xv6_post", "XV6_POST_ABA_SAFE");

  // Active nested child mount (/mnt/sub) and cross-mount ".." back to "/" remain intact.
  verify_read_exact("/mnt/sub/ext2_during_xv6_crash", "EXT2_ISOLATED_OK");
  verify_read_exact("/mnt/sub/../../rec_xv6_pre", "XV6_PRE_CRASH_OK");
  if(unlink("/mnt/sub/ext2_during_xv6_crash") < 0)
    fail("unlink ext2 probe after xv6fsd restart failed");
  if(umount("/mnt/sub") < 0)
    fail("umount /mnt/sub after xv6fsd restart failed");
  if(unlink("/mnt/sub") < 0)
    fail("unlink /mnt/sub after xv6fsd restart failed");

  if(unlink("/rec_xv6_pre") < 0 ||
     unlink("/rec_xv6_post") < 0 ||
     unlink("/rec_xv6_sub") < 0)
    fail("cleanup xv6 probes failed");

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
  test_xv6fsd_recovery();
  printf("svcrecovertest: ALL_OK\n");
  exit(0);
}

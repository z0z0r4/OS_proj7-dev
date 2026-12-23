// SPDX-License-Identifier: BSD-2-Clause
//
// Idempotent fault-injection and service crash-recovery verification suite.
// Discovers live service PIDs dynamically via findpid() (no hardcoded PIDs),
// verifies that killing resident services (ext2d, fat32d, consoled, uartd,
// virtio_diskd, xv6fsd) never crashes the kernel, vfsd, or unrelated services,
// confirms init restarts each crashed service with a new PID, and asserts a
// completely clean post-recovery mount/dcache/FD state at completion.
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "include/fs_param.h"
#include "user/lib/user.h"

_Static_assert(NVNODE == 3 * NINODE,
               "svcrecovertest saturation assumes NVNODE == 3 * NINODE");
_Static_assert(NDENTRY == NVNODE,
               "svcrecovertest saturation assumes NDENTRY == NVNODE");

static void
fail(const char *msg)
{
  printf("svcrecovertest: FAIL: %s\n", msg);
  exit(1);
}

static void
append_component(char *path, const char *comp)
{
  uint len = strlen(path);
  uint clen = strlen(comp);
  if(len + 1 + clen + 1 > MAXPATH)
    fail("path buffer overflow while building test path");
  path[len] = '/';
  memmove(path + len + 1, comp, clen + 1);
}

static void
append_rel_component(char *path, const char *comp)
{
  uint len = strlen(path);
  uint clen = strlen(comp);
  uint need = len + (len > 0 ? 1 : 0) + clen + 1;
  if(need > MAXPATH)
    fail("relative path buffer overflow while building test path");
  if(len > 0)
    path[len++] = '/';
  memmove(path + len, comp, clen + 1);
}

static void
strip_last_component(char *path)
{
  uint len = strlen(path);
  if(len == 0)
    fail("cannot strip empty path");
  uint cut = len;
  while(cut > 0 && path[cut - 1] != '/')
    cut--;
  if(cut == 0){
    path[0] = '\0';
    return;
  }
  if(cut == 1)
    path[0] = '\0';
  else
    path[cut - 1] = '\0';
}

static int
path_opens(const char *path)
{
  int fd = open(path, O_RDONLY);
  if(fd < 0)
    return 0;
  close(fd);
  return 1;
}

static void
wait_path_ready(const char *path, const char *msg)
{
  for(int i = 0; i < 100; i++){
    if(path_opens(path))
      return;
    pause(1);
  }
  fail(msg);
}

static void
verify_stale_file_fd(int fd, const char *msg)
{
  char buf[16];
  struct stat st;
  if(read(fd, buf, sizeof(buf)) >= 0)
    fail(msg);
  if(write(fd, "X", 1) >= 0)
    fail(msg);
  if(fstat(fd, &st) >= 0)
    fail(msg);
  if(close(fd) < 0)
    fail("closing invalidated file FD failed");
}

static void
verify_stale_dir_fd(int fd, const char *msg)
{
  uchar dbuf[64];
  struct stat st;
  if(getdents(fd, dbuf, sizeof(dbuf)) >= 0)
    fail(msg);
  if(fstat(fd, &st) >= 0)
    fail(msg);
  if(close(fd) < 0)
    fail("closing invalidated directory FD failed");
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
cleanup_startup_probes(void)
{
  umount("/mnt/a/b/sub");
  umount("/mnt/sub");
  umount("/mnt");
  umount("/fat");
  unlink("/mnt/a/b/sub");
  unlink("/mnt/a/b");
  unlink("/mnt/a");
  unlink("/mnt/sub");
  unlink("/mnt");
  unlink("/fat");
  unlink("/rec_root_check");
  unlink("/rec_root_up");
  unlink("/rec_blk_root");
  unlink("/rec_xv6_pre");
  unlink("/rec_xv6_post");
  unlink("/rec_xv6_orphan");
  unlink("/rec_xv6_sub");
}

static int
test_ext2d_recovery(void)
{
  printf("[1/9] testing ext2d auto-recovery, stale FD invalidation & nested mount... ");
  if(mkdir("/mnt") < 0)
    fail("mkdir /mnt for ext2d test failed");
  if(mount("ext2", "/mnt", 2) < 0)
    fail("initial mount ext2 failed");
  write_and_verify("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  if(mkdir("/mnt/a") < 0 || mkdir("/mnt/a/b") < 0 || mkdir("/mnt/a/b/sub") < 0)
    fail("mkdir nested /mnt/a/b/sub failed");
  if(mount("fat32", "/mnt/a/b/sub", 3) < 0)
    fail("nested mount fat32 on /mnt/a/b/sub failed");

  int stale_file_fd = open("/mnt/rec_pre", O_RDWR);
  if(stale_file_fd < 0)
    fail("open pre-crash ext2 file FD failed");
  char lead[4];
  if(read(stale_file_fd, lead, sizeof(lead)) != (int)sizeof(lead))
    fail("pre-crash ext2 file read failed");
  int stale_dir_fd = open("/mnt", O_RDONLY);
  if(stale_dir_fd < 0)
    fail("open pre-crash ext2 directory FD failed");
  uchar dbuf[64];
  if(getdents(stale_dir_fd, dbuf, sizeof(dbuf)) <= 0)
    fail("pre-crash ext2 getdents failed");

  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("kill ext2d failed");

  // Unrelated root filesystem (xv6fsd) stays healthy during ext2d crash.
  write_and_verify("/rec_root_check", "ROOT_HEALTHY_1");
  if(unlink("/rec_root_check") < 0)
    fail("unlink root check failed");

  int new_pid = wait_restart("ext2d", old_pid);
  wait_path_ready("/mnt/rec_pre", "ext2 mount was not automatically recovered");

  // Old FDs stay invalidated across the recovery mount generation change.
  verify_stale_file_fd(stale_file_fd, "stale ext2 file FD resurrected after recovery");
  verify_stale_dir_fd(stale_dir_fd, "stale ext2 directory FD resurrected after recovery");

  // New path access succeeds with pre-crash contents, and a fresh open starts
  // at offset 0 rather than inheriting the stale FD's business state.
  verify_read_exact("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  int fresh_fd = open("/mnt/rec_pre", O_RDWR);
  if(fresh_fd < 0)
    fail("fresh open of auto-recovered ext2 file failed");
  char fresh_buf[32];
  memset(fresh_buf, 0, sizeof(fresh_buf));
  int fresh_n = read(fresh_fd, fresh_buf, sizeof(fresh_buf) - 1);
  if(fresh_n != 17 || memcmp(fresh_buf, "EXT2_PRE_CRASH_OK", 17) != 0)
    fail("fresh ext2 FD inherited stale offset or session state");
  close(fresh_fd);
  int ad = open("/mnt/a", O_RDONLY);
  if(ad < 0)
    fail("recovered ext2 skeleton dir /mnt/a not accessible");
  close(ad);

  // Deep nested child mount /mnt/a/b/sub (fat32d) remains reachable across the
  // migrated dcache skeleton, including cross-mount ".." back out to "/".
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
    fail("nested /mnt/a/b/sub unmount deadlocked after parent ext2d recovery");
  if(umount("/mnt") < 0)
    fail("stale /mnt unmount after /mnt/a/b/sub unmount failed");

  // Explicit mount/umount semantics remain intact after automatic recovery.
  if(mount("ext2", "/mnt", 2) < 0)
    fail("explicit remount ext2 after auto-recovery failed");
  verify_read_exact("/mnt/rec_pre", "EXT2_PRE_CRASH_OK");
  write_and_verify("/mnt/rec_post", "EXT2_POST_CRASH_OK");
  if(unlink("/mnt/rec_pre") < 0 || unlink("/mnt/rec_post") < 0 ||
     unlink("/mnt/a/b/sub") < 0 || unlink("/mnt/a/b") < 0 ||
     unlink("/mnt/a") < 0)
    fail("unlink ext2 probes failed");
  if(umount("/mnt") < 0)
    fail("umount ext2 after recovery failed");
  if(unlink("/mnt") < 0)
    fail("unlink /mnt after ext2 recovery failed");
  printf("OK\n");
  return new_pid;
}

static int
test_fat32d_active_mount_recovery(void)
{
  printf("[2/9] testing fat32d auto-recovery & stale FD invalidation... ");
  if(mkdir("/fat") < 0 || mkdir("/mnt") < 0)
    fail("mkdir /fat or /mnt for fat32d test failed");
  if(mount("fat32", "/fat", 3) < 0)
    fail("initial mount fat32 failed");
  write_and_verify("/fat/RECPRE.TXT", "FAT32_PRE_CRASH");

  int stale_file_fd = open("/fat/RECPRE.TXT", O_RDWR);
  if(stale_file_fd < 0)
    fail("open pre-crash fat32 file FD failed");
  char lead[4];
  if(read(stale_file_fd, lead, sizeof(lead)) != (int)sizeof(lead))
    fail("pre-crash fat32 file read failed");
  int stale_dir_fd = open("/fat", O_RDONLY);
  if(stale_dir_fd < 0)
    fail("open pre-crash fat32 directory FD failed");
  uchar dbuf[64];
  if(getdents(stale_dir_fd, dbuf, sizeof(dbuf)) <= 0)
    fail("pre-crash fat32 getdents failed");

  // Crash fat32d while /fat is actively mounted.
  int old_pid = must_findpid("fat32d");
  if(kill(old_pid) < 0)
    fail("kill fat32d failed");

  int new_pid = wait_restart("fat32d", old_pid);

  // Unrelated ext2d and xv6fsd remain fully operational during fat32d recovery.
  if(mount("ext2", "/mnt", 2) < 0)
    fail("ext2 mount while fat32 crashed failed");
  write_and_verify("/mnt/iso_ok", "ISOLATION_OK");
  if(unlink("/mnt/iso_ok") < 0 || umount("/mnt") < 0 || unlink("/mnt") < 0)
    fail("ext2 cleanup failed");

  wait_path_ready("/fat/RECPRE.TXT", "fat32 mount was not automatically recovered");
  verify_stale_file_fd(stale_file_fd, "stale fat32 file FD resurrected after recovery");
  verify_stale_dir_fd(stale_dir_fd, "stale fat32 directory FD resurrected after recovery");
  verify_read_exact("/fat/RECPRE.TXT", "FAT32_PRE_CRASH");
  int fresh_fd = open("/fat/RECPRE.TXT", O_RDWR);
  if(fresh_fd < 0)
    fail("fresh open of auto-recovered fat32 file failed");
  char fresh_buf[32];
  memset(fresh_buf, 0, sizeof(fresh_buf));
  int fresh_n = read(fresh_fd, fresh_buf, sizeof(fresh_buf) - 1);
  if(fresh_n != 15 || memcmp(fresh_buf, "FAT32_PRE_CRASH", 15) != 0)
    fail("fresh fat32 FD inherited stale offset or session state");
  close(fresh_fd);

  write_and_verify("/fat/RECPOST.TXT", "FAT32_POST_CRASH");
  if(unlink("/fat/RECPOST.TXT") < 0)
    fail("unlink fat32 post-recovery probe failed");

  // Explicit unmount + remount still preserves the recovered volume contents.
  if(umount("/fat") < 0)
    fail("explicit umount of auto-recovered fat32 failed");
  if(mount("fat32", "/fat", 3) < 0)
    fail("explicit remount fat32 after auto-recovery failed");
  verify_read_exact("/fat/RECPRE.TXT", "FAT32_PRE_CRASH");
  if(unlink("/fat/RECPRE.TXT") < 0)
    fail("unlink fat32 pre-crash probe failed");
  if(umount("/fat") < 0)
    fail("umount fat32 after recovery failed");
  if(unlink("/fat") < 0)
    fail("unlink /fat after fat32 recovery failed");
  printf("OK\n");
  return new_pid;
}

static int
test_consoled_recovery(void)
{
  printf("[3/9] testing consoled crash & restart... ");
  int old_pid = must_findpid("consoled");
  if(kill(old_pid) < 0)
    fail("kill consoled failed");
  int new_pid = wait_restart("consoled", old_pid);
  struct stat st;
  if(fstat(0, &st) < 0 || st.type != T_DEVICE)
    fail("fstat(0) failed after consoled restart");
  if(write(1, "OK\n", 3) != 3)
    fail("console write failed after consoled restart");
  return new_pid;
}

static int
test_uartd_recovery(void)
{
  printf("[4/9] testing uartd crash, IRQ release & restart... ");
  int old_pid = must_findpid("uartd");
  if(kill(old_pid) < 0)
    fail("kill uartd failed");
  int new_pid = wait_restart("uartd", old_pid);
  struct stat st;
  if(fstat(0, &st) < 0 || st.type != T_DEVICE)
    fail("fstat(0) failed after uartd restart");
  if(write(1, "OK\n", 3) != 3)
    fail("console write failed after uartd restart");
  return new_pid;
}

static int
test_virtio_diskd_recovery(void)
{
  printf("[5/9] testing virtio_diskd crash, DMA quiesce & restart... ");
  if(mkdir("/mnt") < 0)
    fail("mkdir /mnt for virtio_diskd test failed");
  int old_pid = must_findpid("virtio_diskd");
  if(kill(old_pid) < 0)
    fail("kill virtio_diskd failed");
  int new_pid = wait_restart("virtio_diskd", old_pid);

  if(mount("ext2", "/mnt", 2) < 0)
    fail("mount ext2 after virtio_diskd restart failed");
  write_and_verify("/mnt/blk_rec", "BLK_RECOVERED_OK");
  if(unlink("/mnt/blk_rec") < 0 || umount("/mnt") < 0 || unlink("/mnt") < 0)
    fail("cleanup ext2 after virtio_diskd restart failed");

  write_and_verify("/rec_blk_root", "ROOT_BLK_RECOVERED_OK");
  if(unlink("/rec_blk_root") < 0)
    fail("cleanup root after virtio_diskd restart failed");
  printf("OK\n");
  return new_pid;
}

static int
test_xv6fsd_recovery(void)
{
  printf("[6/9] testing xv6fsd crash, root auto-remount, stale-FD invalidation & orphan reclaim... ");

  if(mkdir("/mnt") < 0 || mkdir("/mnt/sub") < 0)
    fail("mkdir /mnt/sub for xv6fsd test failed");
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

  int new_pid = wait_restart("xv6fsd", old_pid);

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
  if(unlink("/mnt/sub") < 0 || unlink("/mnt") < 0)
    fail("unlink /mnt/sub or /mnt after xv6fsd restart failed");

  if(unlink("/rec_xv6_pre") < 0 ||
     unlink("/rec_xv6_post") < 0 ||
     unlink("/rec_xv6_sub") < 0)
    fail("cleanup xv6 probes failed");

  printf("OK\n");
  return new_pid;
}

static int
test_recovery_failure_rollback(void)
{
  printf("[7/9] testing failed recovery keeps mount dead & rolls back cleanly... ");
  char xpath[MAXPATH];
  char epath[MAXPATH];
  char fchain[MAXPATH];
  memset(xpath, 0, sizeof(xpath));
  memset(epath, 0, sizeof(epath));
  memset(fchain, 0, sizeof(fchain));

  // Saturate all three backend caches and the VFS vnode/dentry tables with
  // pinned directory chains (95 dirs per filesystem: 1 root + 95 = NINODE=96,
  // total 288 = NVNODE = NDENTRY). Each chain leaf is pinned by a mountpoint
  // or by a child process cwd, so vfsd cannot allocate the replacement root
  // vnode/dentry during automatic recovery.
  for(int i = 0; i < 94; i++){
    append_component(xpath, "d");
    if(mkdir(xpath) < 0)
      fail("failure test: mkdir xv6 saturation chain failed");
  }
  append_component(xpath, "mnt");
  if(mkdir(xpath) < 0)
    fail("failure test: mkdir xv6 mountpoint failed");
  if(mount("ext2", xpath, 2) < 0)
    fail("failure test: mount ext2 on deep skeleton failed");

  strcpy(epath, xpath);
  for(int i = 0; i < 94; i++){
    append_component(epath, "d");
    if(mkdir(epath) < 0)
      fail("failure test: mkdir ext2 saturation chain failed");
  }
  append_component(epath, "fat");
  if(mkdir(epath) < 0)
    fail("failure test: mkdir ext2 mountpoint failed");
  if(mount("fat32", epath, 3) < 0)
    fail("failure test: mount fat32 on deep ext2 skeleton failed");

  if(chdir(epath) < 0)
    fail("failure test: chdir into nested fat32 root failed");
  for(int i = 0; i < 95; i++){
    append_rel_component(fchain, "d");
    if(mkdir(fchain) < 0)
      fail("failure test: mkdir fat32 saturation chain failed");
  }

  int p2c[2], c2p[2];
  if(pipe(p2c) < 0 || pipe(c2p) < 0)
    fail("failure test: pipe for fat32 leaf pin failed");
  int pin_pid = fork();
  if(pin_pid < 0)
    fail("failure test: fork fat32 leaf pin child failed");
  if(pin_pid == 0){
    close(p2c[1]);
    close(c2p[0]);
    if(chdir(fchain) < 0)
      exit(20);
    char ch = 'R';
    if(write(c2p[1], &ch, 1) != 1)
      exit(21);
    if(read(p2c[0], &ch, 1) != 1)
      exit(22);
    exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  char sync = 0;
  if(read(c2p[0], &sync, 1) != 1 || sync != 'R')
    fail("failure test: pin child did not reach barrier");
  if(chdir("/") < 0)
    fail("failure test: chdir back to root failed");

  // Ensure the ext2 recovery attempt fails in the staging phase after
  // FS_OP_MOUNT succeeded, and that the failed mount stays dead.
  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("failure test: kill ext2d failed");
  (void)wait_restart("ext2d", old_pid);
  pause(10);
  if(open(xpath, O_RDONLY) >= 0)
    fail("ext2 mount became live despite failed recovery staging");
  int fat_root_fd = open(epath, O_RDONLY);
  if(fat_root_fd < 0)
    fail("nested fat32 child lost after failed parent recovery");
  close(fat_root_fd);

  // Release the pinned cwd and unwind the fat32 chain so enough VFS slots
  // become free for a second, successful recovery attempt.
  char wake = 'X';
  if(write(p2c[1], &wake, 1) != 1)
    fail("failure test: wake pin child failed");
  close(p2c[1]);
  close(c2p[0]);
  int wstatus = -1;
  if(wait(&wstatus) != pin_pid || wstatus != 0)
    fail("failure test: pin child failed");

  if(chdir(epath) < 0)
    fail("failure test: chdir nested fat32 root for cleanup failed");
  for(int i = 0; i < 95; i++){
    if(unlink(fchain) < 0)
      fail("failure test: unlink fat32 saturation dir failed");
    strip_last_component(fchain);
  }
  if(chdir("/") < 0)
    fail("failure test: chdir root after fat32 cleanup failed");
  if(umount(epath) < 0)
    fail("failure test: umount fat32 after failed recovery failed");

  // Retry recovery after resource pressure is released; the same mount must
  // recover cleanly without confused half-initialized state.
  int old_pid2 = must_findpid("ext2d");
  if(kill(old_pid2) < 0)
    fail("failure test: second kill ext2d failed");
  int new_pid2 = wait_restart("ext2d", old_pid2);
  int recovered = 0;
  for(int i = 0; i < 100; i++){
    int fd = open(xpath, O_RDONLY);
    if(fd >= 0){
      close(fd);
      recovered = 1;
      break;
    }
    pause(1);
  }
  if(!recovered)
    fail("ext2 mount did not recover after resource pressure was released");
  char probe[MAXPATH];
  strcpy(probe, xpath);
  append_component(probe, "d");
  int dfd = open(probe, O_RDONLY);
  if(dfd < 0)
    fail("recovered ext2 skeleton directory not accessible");
  close(dfd);

  // Remove the ext2 chain while mounted, then unwind the xv6 chain.
  for(int i = 0; i < 95; i++){
    if(unlink(epath) < 0)
      fail("failure test: unlink ext2 saturation dir failed");
    strip_last_component(epath);
  }
  if(umount(xpath) < 0)
    fail("failure test: umount recovered ext2 mount failed");
  for(int i = 0; i < 95; i++){
    if(unlink(xpath) < 0)
      fail("failure test: unlink xv6 saturation dir failed");
    strip_last_component(xpath);
  }
  printf("OK\n");
  return new_pid2;
}

static int
test_plan_build_failure_rollback(void)
{
  printf("[7b] testing skeleton plan build failure rollback... ");
  if(NVNODE != 3 * NINODE || NDENTRY != NVNODE ||
     DENTRY_CACHE_PER_MNT <= 0 || NINODE < 4)
    fail("plan failure test: unexpected VFS resource constants");

  const int m = NINODE;
  const char *comp = "d";
  char xpath[MAXPATH];
  char epath[MAXPATH];
  char fchain[MAXPATH];
  memset(xpath, 0, sizeof(xpath));
  memset(epath, 0, sizeof(epath));
  memset(fchain, 0, sizeof(fchain));

  // Occupy every VFS vnode/dentry and backend node slot naturally:
  // xv6 root + (M-3) main dirs + 2 direct extra dirs,
  // ext2 root + (M-1) dirs (deepest is the fat32 mountpoint),
  // fat32 root + (M-1) dirs (deepest pinned by a child process cwd).
  for(int i = 0; i < m - 4; i++){
    append_component(xpath, comp);
    if(mkdir(xpath) < 0)
      fail("plan failure test: mkdir xv6 saturation chain failed");
  }
  append_component(xpath, "mnt");
  if(mkdir(xpath) < 0)
    fail("plan failure test: mkdir xv6 mountpoint failed");
  if(mount("ext2", xpath, 2) < 0)
    fail("plan failure test: mount ext2 on deep skeleton failed");

  strcpy(epath, xpath);
  for(int i = 0; i < m - 2; i++){
    append_component(epath, comp);
    if(mkdir(epath) < 0)
      fail("plan failure test: mkdir ext2 saturation chain failed");
  }
  append_component(epath, "fat");
  if(mkdir(epath) < 0)
    fail("plan failure test: mkdir ext2 mountpoint failed");
  if(mount("fat32", epath, 3) < 0)
    fail("plan failure test: mount fat32 on deep ext2 skeleton failed");

  if(mkdir("/x7b_0") < 0 || mkdir("/x7b_1") < 0)
    fail("plan failure test: mkdir xv6 extra leaves failed");

  if(chdir(epath) < 0)
    fail("plan failure test: chdir into nested fat32 root failed");
  for(int i = 0; i < m - 1; i++){
    append_rel_component(fchain, comp);
    if(mkdir(fchain) < 0)
      fail("plan failure test: mkdir fat32 saturation chain failed");
  }

  int p2c[2], c2p[2];
  if(pipe(p2c) < 0 || pipe(c2p) < 0)
    fail("plan failure test: pipe for fat32 leaf pin failed");
  int pin_pid = fork();
  if(pin_pid < 0)
    fail("plan failure test: fork fat32 leaf pin child failed");
  if(pin_pid == 0){
    close(p2c[1]);
    close(c2p[0]);
    if(chdir(fchain) < 0)
      exit(20);
    char ch = 'R';
    if(write(c2p[1], &ch, 1) != 1)
      exit(21);
    if(read(p2c[0], &ch, 1) != 1)
      exit(22);
    exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  char sync = 0;
  if(read(c2p[0], &sync, 1) != 1 || sync != 'R')
    fail("plan failure test: pin child did not reach barrier");
  if(chdir("/") < 0)
    fail("plan failure test: chdir back to root failed");

  // Free exactly two VFS vnode/dentry slots (and two xv6 backend slots) while
  // keeping the pinned chains saturated.
  if(unlink("/x7b_0") < 0 || unlink("/x7b_1") < 0)
    fail("plan failure test: unlink xv6 extra leaves failed");

  // First crash must fail inside vfs_skel_plan_build after the first fresh
  // skeleton vnode allocation, and leave the mount dead.
  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("plan failure test: kill ext2d failed");
  (void)wait_restart("ext2d", old_pid);
  pause(10);
  if(path_opens(xpath))
    fail("plan failure test: ext2 mount became live despite plan failure");
  if(!path_opens(epath))
    fail("plan failure test: nested fat32 child lost after failed parent recovery");

  // Release the pinned cwd and delete all but the first-level fat32 directory,
  // restoring exactly M free VFS vnode slots for the next recovery.
  char wake = 'X';
  if(write(p2c[1], &wake, 1) != 1)
    fail("plan failure test: wake pin child failed");
  close(p2c[1]);
  close(c2p[0]);
  int wstatus = -1;
  if(wait(&wstatus) != pin_pid || wstatus != 0)
    fail("plan failure test: pin child failed");

  if(chdir(epath) < 0)
    fail("plan failure test: chdir nested fat32 root for cleanup failed");
  for(int i = 0; i < m - 2; i++){
    if(unlink(fchain) < 0)
      fail("plan failure test: unlink fat32 saturation dir failed");
    strip_last_component(fchain);
  }
  if(chdir("/") < 0)
    fail("plan failure test: chdir root after fat32 cleanup failed");

  // Retry recovery with the fat32 mount still active. Success requires all M
  // VFS vnode slots (new root + M-1 fresh skeleton vnodes) and no leaks from
  // the failed staging attempt.
  int old_pid2 = must_findpid("ext2d");
  if(kill(old_pid2) < 0)
    fail("plan failure test: second kill ext2d failed");
  int new_pid2 = wait_restart("ext2d", old_pid2);
  int recovered = 0;
  for(int i = 0; i < 100; i++){
    int fd = open(xpath, O_RDONLY);
    if(fd >= 0){
      close(fd);
      recovered = 1;
      break;
    }
    pause(1);
  }
  if(!recovered)
    fail("plan failure test: ext2 mount did not recover with fat32 retained");
  int fat_root_fd = open(epath, O_RDONLY);
  if(fat_root_fd < 0)
    fail("plan failure test: retained fat32 child mount unreachable");
  close(fat_root_fd);

  char probe[MAXPATH];
  strcpy(probe, epath);
  strip_last_component(probe);
  int deep_fd = open(probe, O_RDONLY);
  if(deep_fd < 0)
    fail("plan failure test: recovered ext2 deep skeleton dir inaccessible");
  close(deep_fd);

  char fkeep[MAXPATH];
  strcpy(fkeep, epath);
  append_component(fkeep, "d");
  int keep_fd = open(fkeep, O_RDONLY);
  if(keep_fd < 0)
    fail("plan failure test: retained fat32 first-level dir unreachable");
  close(keep_fd);
  char ffile[MAXPATH];
  strcpy(ffile, fkeep);
  append_component(ffile, "keep.txt");
  write_and_verify(ffile, "FAT32_KEEP_OK");
  if(unlink(ffile) < 0)
    fail("plan failure test: unlink retained fat32 data failed");

  // Complete cleanup: remove the remaining fat32 directory, unmount fat32,
  // then unwind the ext2 chain (freeing a backend slot for an ext2 file op)
  // and the xv6 saturation chain.
  if(unlink(fkeep) < 0)
    fail("plan failure test: unlink retained fat32 dir failed");
  if(umount(epath) < 0)
    fail("plan failure test: umount fat32 after recovery failed");
  for(int i = 0; i < m - 1; i++){
    if(unlink(epath) < 0)
      fail("plan failure test: unlink ext2 saturation dir failed");
    strip_last_component(epath);
  }
  char efile[MAXPATH];
  strcpy(efile, xpath);
  append_component(efile, "ext2_probe");
  write_and_verify(efile, "EXT2_ROOT_OK");
  if(unlink(efile) < 0)
    fail("plan failure test: unlink recovered ext2 root probe failed");
  if(umount(xpath) < 0)
    fail("plan failure test: umount recovered ext2 mount failed");
  for(int i = 0; i < m - 3; i++){
    if(unlink(xpath) < 0)
      fail("plan failure test: unlink xv6 saturation dir failed");
    strip_last_component(xpath);
  }
  printf("OK\n");
  return new_pid2;
}

static int
kill_ext2d_settled(void)
{
  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("kill ext2d failed");
  int new_pid = wait_restart("ext2d", old_pid);
  pause(2);
  if(must_findpid("ext2d") != new_pid)
    fail("restarted ext2d pid flapped before settling");
  return new_pid;
}

static int
test_delayed_restart_after_umount(void)
{
  printf("[8/9] testing explicit umount before delayed RESTART is not recreated... ");

  // Reset the rapid-restart window, then raise ext2d's crash streak so init's
  // existing backoff deterministically delays the replacement daemon (and its
  // readiness PING + RESTART notification) by 8 ticks.
  pause(55);
  for(int i = 0; i < 4; i++)
    (void)kill_ext2d_settled();

  if(mkdir("/mnt") < 0)
    fail("delayed RESTART test: mkdir /mnt failed");
  if(mount("ext2", "/mnt", 2) < 0)
    fail("delayed RESTART test: mount ext2 failed");
  write_and_verify("/mnt/e_pre", "EXT2_DELAYED_OK");

  int old_pid = must_findpid("ext2d");
  if(kill(old_pid) < 0)
    fail("delayed RESTART test: kill ext2d failed");

  int gone = 0;
  for(int i = 0; i < 30; i++){
    if(findpid("ext2d") <= 0){
      gone = 1;
      break;
    }
    pause(1);
  }
  if(!gone)
    fail("delayed RESTART test: ext2d did not exit");
  if(findpid("ext2d") > 0)
    fail("delayed RESTART test: replacement spawned before explicit umount");
  if(umount("/mnt") < 0)
    fail("delayed RESTART test: explicit umount during backoff failed");
  if(findpid("ext2d") > 0)
    fail("delayed RESTART test: replacement spawned during explicit umount");

  int new_pid = wait_restart("ext2d", old_pid);
  pause(10);
  if(mount("ext2", "/mnt", 2) < 0)
    fail("delayed RESTART test: mount was auto-recreated or explicit mount failed");
  verify_read_exact("/mnt/e_pre", "EXT2_DELAYED_OK");
  if(unlink("/mnt/e_pre") < 0 || umount("/mnt") < 0 || unlink("/mnt") < 0)
    fail("delayed RESTART test: cleanup failed");

  // Let the crash streak window expire before any later ext2 activity.
  pause(55);
  printf("OK\n");
  return new_pid;
}

static void
test_vfs_mount_getdents_and_concurrent_recovery(int *ext2_pid_io, int *blk_pid_io)
{
  printf("[8b] testing short getdents, overlapping mount/dotdot, and concurrent blk+ext2 crash... ");

  // 1. M-12: getdents() with 1..16 byte buffer must return -1 (not false EOF 0),
  //    while 0-byte buffer still returns 0.
  int dfd = open("/", O_RDONLY);
  if(dfd < 0)
    fail("[8b] open / failed");
  char tiny[16];
  if(getdents(dfd, tiny, 0) != 0)
    fail("[8b] getdents(0) did not return 0");
  if(getdents(dfd, tiny, sizeof(tiny)) != -1)
    fail("[8b] getdents(16) did not return -1");
  close(dfd);

  // 2. H-05: reject mounting over an ancestor whose subtree holds a mount,
  //    and ensure '..' from a covered subtree descends into the mounted root.
  if(mkdir("/ov") < 0 || mkdir("/ov/sub") < 0)
    fail("[8b] mkdir /ov/sub failed");
  if(mount("ext2", "/ov/sub", 2) < 0)
    fail("[8b] mount ext2 on /ov/sub failed");
  if(mount("fat32", "/ov", 3) >= 0)
    fail("[8b] overlapping ancestor mount on /ov unexpectedly succeeded");
  if(umount("/ov/sub") < 0)
    fail("[8b] umount /ov/sub failed");

  int p2c[2], c2p[2];
  if(pipe(p2c) < 0 || pipe(c2p) < 0)
    fail("[8b] pipe failed");
  int pid = fork();
  if(pid < 0)
    fail("[8b] fork dotdot child failed");
  if(pid == 0){
    close(p2c[1]);
    close(c2p[0]);
    if(chdir("/ov/sub") < 0)
      exit(1);
    char ok = 'R';
    if(write(c2p[1], &ok, 1) != 1)
      exit(2);
    char go = 0;
    if(read(p2c[0], &go, 1) != 1)
      exit(3);
    int pfd = open("..", O_RDONLY);
    if(pfd < 0)
      exit(4);
    struct stat pst;
    if(fstat(pfd, &pst) < 0 || pst.dev != 2)
      exit(5);
    close(pfd);
    exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  char ready = 0;
  if(read(c2p[0], &ready, 1) != 1 || ready != 'R')
    fail("[8b] dotdot child did not reach /ov/sub");
  if(mount("ext2", "/ov", 2) < 0)
    fail("[8b] mount ext2 on /ov failed");
  char go = 'G';
  if(write(p2c[1], &go, 1) != 1)
    fail("[8b] signal dotdot child failed");
  close(p2c[1]);
  close(c2p[0]);
  int st = -1;
  if(wait(&st) != pid || st != 0)
    fail("[8b] '..' from covered subtree escaped into shadowed underlying dir");
  if(umount("/ov") < 0 || unlink("/ov/sub") < 0 || unlink("/ov") < 0)
    fail("[8b] cleanup /ov failed");

  // 3. H-08: concurrent virtio_diskd + ext2d crash must still auto-recover
  //    the active ext2 mount once virtio_diskd finishes restarting.
  if(mkdir("/mnt") < 0)
    fail("[8b] mkdir /mnt failed");
  if(mount("ext2", "/mnt", 2) < 0)
    fail("[8b] mount ext2 for concurrent crash failed");
  write_and_verify("/mnt/conc_ok", "CONC_BLK_EXT2_OK_88");

  int old_blk = must_findpid("virtio_diskd");
  int old_ext2 = must_findpid("ext2d");
  if(kill(old_blk) < 0 || kill(old_ext2) < 0)
    fail("[8b] concurrent kill virtio_diskd + ext2d failed");

  int new_blk = wait_restart("virtio_diskd", old_blk);
  int new_ext2 = wait_restart("ext2d", old_ext2);
  int recovered = 0;
  for(int tries = 0; tries < 60; tries++){
    int fd = open("/mnt/conc_ok", O_RDONLY);
    if(fd >= 0){
      char buf[32];
      int n = read(fd, buf, sizeof(buf) - 1);
      close(fd);
      if(n == (int)strlen("CONC_BLK_EXT2_OK_88")){
        buf[n] = '\0';
        if(strcmp(buf, "CONC_BLK_EXT2_OK_88") == 0){
          recovered = 1;
          break;
        }
      }
    }
    pause(2);
  }
  if(!recovered)
    fail("[8b] ext2 mount remained dead after concurrent virtio_diskd + ext2d crash");

  if(unlink("/mnt/conc_ok") < 0 || umount("/mnt") < 0 || unlink("/mnt") < 0)
    fail("[8b] cleanup after concurrent crash failed");

  *ext2_pid_io = new_ext2;
  *blk_pid_io = new_blk;
  printf("OK\n");
}

static void
verify_post_recovery_clean_state(int vfsd_pid, int ext2_pid, int fat32_pid,
                                 int consoled_pid, int uart_pid,
                                 int blk_pid, int xv6_pid)
{
  printf("[9/9] verifying post-recovery clean state... ");

  if(must_findpid("vfsd") != vfsd_pid)
    fail("vfsd pid changed unexpectedly across backend/driver crashes");
  if(must_findpid("ext2d") != ext2_pid ||
     must_findpid("fat32d") != fat32_pid ||
     must_findpid("consoled") != consoled_pid ||
     must_findpid("uartd") != uart_pid ||
     must_findpid("virtio_diskd") != blk_pid ||
     must_findpid("xv6fsd") != xv6_pid)
    fail("restarted service pid flapped after recovery");

  const char *stale_paths[] = {
    "/mnt", "/fat", "/rec_root_check", "/rec_root_up",
    "/rec_blk_root", "/rec_xv6_pre", "/rec_xv6_post",
    "/rec_xv6_orphan", "/rec_xv6_sub"
  };
  for(int i = 0; i < (int)(sizeof(stale_paths) / sizeof(stale_paths[0])); i++){
    if(open(stale_paths[i], O_RDONLY) >= 0)
      fail("leftover probe or mountpoint remained on root after recovery");
  }

  // Confirm fresh concurrent mount/I/O/umount/unlink succeeds cleanly across
  // all recovered filesystems with zero lingering dcache or mtable pins.
  if(mkdir("/mnt") < 0 || mkdir("/fat") < 0)
    fail("clean-state mkdir /mnt or /fat failed");
  if(mount("ext2", "/mnt", 2) < 0 || mount("fat32", "/fat", 3) < 0)
    fail("clean-state mount ext2/fat32 failed");
  write_and_verify("/mnt/clean_ext2", "CLEAN_EXT2_OK");
  write_and_verify("/fat/CLEAN.TXT", "CLEAN_FAT32_OK");
  if(unlink("/mnt/clean_ext2") < 0 || unlink("/fat/CLEAN.TXT") < 0)
    fail("clean-state probe unlink failed");
  if(umount("/mnt") < 0 || umount("/fat") < 0)
    fail("clean-state umount ext2/fat32 failed");
  if(unlink("/mnt") < 0 || unlink("/fat") < 0)
    fail("clean-state mountpoint unlink failed");

  struct stat st;
  if(fstat(0, &st) < 0 || st.type != T_DEVICE)
    fail("clean-state fstat(0) failed");

  printf("OK\n");
}

int
main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  printf("=== svcrecovertest: start ===\n");
  cleanup_startup_probes();
  int vfsd_pid = must_findpid("vfsd");
  int ext2_pid = test_ext2d_recovery();
  int fat32_pid = test_fat32d_active_mount_recovery();
  int consoled_pid = test_consoled_recovery();
  int uart_pid = test_uartd_recovery();
  int blk_pid = test_virtio_diskd_recovery();
  int xv6_pid = test_xv6fsd_recovery();
  ext2_pid = test_recovery_failure_rollback();
  ext2_pid = test_plan_build_failure_rollback();
  ext2_pid = test_delayed_restart_after_umount();
  test_vfs_mount_getdents_and_concurrent_recovery(&ext2_pid, &blk_pid);
  verify_post_recovery_clean_state(vfsd_pid, ext2_pid, fat32_pid,
                                   consoled_pid, uart_pid, blk_pid, xv6_pid);
  printf("svcrecovertest: ALL_OK\n");
  exit(0);
}

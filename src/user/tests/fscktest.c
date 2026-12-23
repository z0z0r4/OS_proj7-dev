// SPDX-License-Identifier: BSD-2-Clause
//
// End-to-end consistency check & self-healing verification for ext2d and fat32d:
//   1. Clean volumes pass fsck with 0 repairs (including after mkdir/rmdir
//      bg_used_dirs_count updates); active mounts and mismatched partition
//      badges reject fsck.
//   2. Crashing ext2d with an open-but-unlinked multi-block file (direct +
//      indirect blocks) triggers automatic remount recovery, whose dirty-volume
//      mount-time fsck reclaims the on-disk orphan dinode and leaked bitmap
//      bits; old FD is invalidated, subdirectories and hard-linked files remain
//      intact, and a subsequent explicit fsck reports 0 repairs.
//   3. Dirty-bit automatic fsck during automatic ext2 recovery repairs crash
//      leaks without manual fsck, and a later explicit clean remount still
//      preserves data.
//   4. Crashing fat32d with an open-but-unlinked multi-cluster file triggers
//      automatic remount recovery, whose mount-time fsck reclaims leaked FAT
//      cluster chains across FAT0 and FAT1 while preserving both pre-baked and
//      newly-created multi-slot VFAT LFN entries plus zero-length files
//      (first_clus == 0); old FD is invalidated and explicit fsck reports 0.
//   5. Dirty-bit automatic fsck during automatic FAT32 recovery repairs crash
//      leaks transparently, and a later explicit clean remount preserves data.
//

#include "kernel/include/types.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "user/lib/user.h"

static void
fail(const char *msg) __attribute__((noreturn));

static void
fail(const char *msg)
{
  printf("fscktest: FAIL: %s\n", msg);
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

static void
wait_restart(const char *name, int old_pid)
{
  for(int i = 0; i < 100; i++){
    int pid = findpid(name);
    if(pid > 0 && pid != old_pid)
      return;
    pause(1);
  }
  fail("daemon did not restart");
}

static void
write_pattern(int fd, char seed, int nbytes)
{
  char buf[512];
  int off = 0;
  while(off < nbytes){
    int chunk = nbytes - off;
    if(chunk > (int)sizeof(buf))
      chunk = sizeof(buf);
    for(int i = 0; i < chunk; i++)
      buf[i] = (char)(seed + ((off + i) % 23));
    if(write(fd, buf, chunk) != chunk)
      fail("write_pattern failed");
    off += chunk;
  }
}

static void
verify_file_text(const char *path, const char *expected)
{
  char buf[128];
  memset(buf, 0, sizeof(buf));
  int fd = open(path, O_RDONLY);
  if(fd < 0)
    fail("verify_file_text open failed");
  int r = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  int elen = (int)strlen(expected);
  if(r != elen || strcmp(buf, expected) != 0)
    fail("verify_file_text content mismatch");
}

static void
create_text_file(const char *path, const char *payload)
{
  int len = (int)strlen(payload);
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("create_text_file open failed");
  if(write(fd, payload, len) != len)
    fail("create_text_file write failed");
  close(fd);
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
verify_absent(const char *path, const char *msg)
{
  int fd = open(path, O_RDONLY);
  if(fd >= 0){
    close(fd);
    fail(msg);
  }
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
    fail("closing stale orphan FD failed");
}

static void
test_clean_and_mounted_guards(void)
{
  printf("[1/5] clean fsck == 0 and active-mount guard: start\n");
  if(fsck(0, EXT2DEV) >= 0 ||
     fsck("xv6", ROOTDEV) >= 0 ||
     fsck("ext2", FAT32DEV) >= 0 ||
     fsck("fat32", EXT2DEV) >= 0)
    fail("invalid fstype/dev accepted by fsck");

  if(fsck("ext2", EXT2DEV) != 0)
    fail("clean ext2 volume reported unexpected repairs");
  if(fsck("fat32", FAT32DEV) != 0)
    fail("clean fat32 volume reported unexpected repairs");

  mkdir("/mnt");
  mkdir("/fat");
  if(mount("ext2", "/mnt", EXT2DEV) < 0 || mount("fat32", "/fat", FAT32DEV) < 0)
    fail("mount ext2/fat32 failed");
  if(fsck("ext2", EXT2DEV) >= 0 || fsck("fat32", FAT32DEV) >= 0)
    fail("fsck unexpectedly succeeded on mounted volume");

  if(mkdir("/mnt/clean_dir") < 0)
    fail("mkdir /mnt/clean_dir failed");
  if(umount("/mnt") < 0 || umount("/fat") < 0)
    fail("umount ext2/fat32 failed");

  if(fsck("ext2", EXT2DEV) != 0 || fsck("fat32", FAT32DEV) != 0)
    fail("cleanly unmounted volume after mkdir reported unexpected repairs");

  if(mount("ext2", "/mnt", EXT2DEV) < 0 ||
     unlink("/mnt/clean_dir") < 0 ||
     umount("/mnt") < 0)
    fail("cleanup /mnt/clean_dir failed");
  if(fsck("ext2", EXT2DEV) != 0)
    fail("cleanly unmounted ext2 volume after rmdir reported unexpected repairs");
  printf("[1/5] clean fsck == 0 and active-mount guard: OK\n");
}

static void
test_ext2_explicit_fsck_after_crash(void)
{
  printf("[2/5] ext2 crash auto-remount reclaims open-unlinked orphan: start\n");
  if(mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("mount ext2 failed");

  create_text_file("/mnt/survivor.txt", "EXT2_SURVIVOR_91");

  if(mkdir("/mnt/sub_dir") < 0 ||
     link("/mnt/survivor.txt", "/mnt/sub_dir/hardlink.txt") < 0)
    fail("create ext2 subdir/hardlink failed");

  // Allocate 16 KiB (12 direct + 1 indirect table + 4 indirect data = 17 blocks)
  // and unlink while open so dinode + 17 blocks remain allocated on disk.
  int orph = open("/mnt/orphan.bin", O_CREATE | O_RDWR | O_TRUNC);
  if(orph < 0)
    fail("open ext2 orphan failed");
  write_pattern(orph, 'A', 16 * 1024);
  if(unlink("/mnt/orphan.bin") < 0)
    fail("unlink ext2 orphan while open failed");

  int old_pid = must_findpid("ext2d");
  kill(old_pid);
  wait_restart("ext2d", old_pid);

  // Automatic recovery remounts the dirty volume; its mount-time fsck must
  // reclaim the orphan before the mount becomes live again.
  wait_path_ready("/mnt/survivor.txt",
                  "ext2 mount was not automatically recovered");
  verify_stale_file_fd(orph,
                       "ext2 stale orphan FD remained usable after auto-recovery");
  verify_absent("/mnt/orphan.bin",
                "ext2 orphan inode survived auto-recovery fsck");
  if(fsck("ext2", EXT2DEV) >= 0)
    fail("active auto-recovered ext2 mount accepted fsck");

  verify_file_text("/mnt/survivor.txt", "EXT2_SURVIVOR_91");
  verify_file_text("/mnt/sub_dir/hardlink.txt", "EXT2_SURVIVOR_91");
  struct stat st;
  if(stat("/mnt/survivor.txt", &st) < 0 || st.nlink != 2)
    fail("ext2 hardlink nlink != 2 after auto-recovery fsck");
  if(umount("/mnt") < 0)
    fail("umount auto-recovered ext2 mount failed");

  // Recovery's dirty-volume mount-time fsck already reclaimed the orphan and
  // leaked blocks; explicit fsck must now report a clean volume (0 repairs).
  int rep1 = fsck("ext2", EXT2DEV);
  if(rep1 != 0)
    fail("explicit ext2 fsck after auto-recovery did not report clean volume");
  int rep2 = fsck("ext2", EXT2DEV);
  if(rep2 != 0)
    fail("second ext2 fsck was not clean (0 repairs)");

  if(mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("remount ext2 after fsck failed");
  verify_file_text("/mnt/survivor.txt", "EXT2_SURVIVOR_91");
  verify_file_text("/mnt/sub_dir/hardlink.txt", "EXT2_SURVIVOR_91");
  if(stat("/mnt/survivor.txt", &st) < 0 || st.nlink != 2)
    fail("ext2 hardlink nlink != 2 after explicit remount");
  if(unlink("/mnt/sub_dir/hardlink.txt") < 0 ||
     unlink("/mnt/sub_dir") < 0 ||
     unlink("/mnt/survivor.txt") < 0 ||
     umount("/mnt") < 0)
    fail("cleanup ext2 survivor failed");
  printf("[2/5] ext2 crash auto-remount reclaims open-unlinked orphan: OK (explicit_repaired=%d)\n",
         rep1);
}

static void
test_ext2_auto_mount_fsck(void)
{
  printf("[3/5] ext2 recovery dirty-bit automatic fsck: start\n");
  if(mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("mount ext2 failed");

  create_text_file("/mnt/auto_marker.txt", "EXT2_AUTO_MARK_37");

  int orph = open("/mnt/auto_orph.bin", O_CREATE | O_RDWR | O_TRUNC);
  if(orph < 0)
    fail("open ext2 auto_orph failed");
  write_pattern(orph, 'K', 6 * 1024);
  if(unlink("/mnt/auto_orph.bin") < 0)
    fail("unlink ext2 auto_orph failed");

  int old_pid = must_findpid("ext2d");
  kill(old_pid);
  wait_restart("ext2d", old_pid);

  // Automatic recovery mounts the dirty volume directly: dirty s_state must
  // trigger mount-time auto-repair without any manual fsck.
  wait_path_ready("/mnt/auto_marker.txt",
                  "ext2 mount was not automatically recovered");
  verify_stale_file_fd(orph,
                       "ext2 stale auto-orphan FD remained usable after auto-recovery");
  verify_absent("/mnt/auto_orph.bin",
                "ext2 auto orphan survived recovery auto-fsck");
  if(umount("/mnt") < 0)
    fail("umount auto-recovered ext2 mount failed");
  if(fsck("ext2", EXT2DEV) != 0)
    fail("ext2 recovery auto-fsck on dirty mount left residual inconsistencies");

  // Explicit clean remount after recovery's auto-fsck still works.
  if(mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("explicit clean remount ext2 failed");
  verify_file_text("/mnt/auto_marker.txt", "EXT2_AUTO_MARK_37");
  create_text_file("/mnt/post_auto.txt", "EXT2_POST_AUTO_OK");
  verify_file_text("/mnt/post_auto.txt", "EXT2_POST_AUTO_OK");
  if(unlink("/mnt/post_auto.txt") < 0 ||
     unlink("/mnt/auto_marker.txt") < 0 ||
     umount("/mnt") < 0)
    fail("cleanup ext2 auto-fsck marker failed");
  printf("[3/5] ext2 recovery dirty-bit automatic fsck: OK\n");
}

static void
test_fat32_explicit_fsck_after_crash(void)
{
  printf("[4/5] fat32 crash auto-remount reclaims open-unlinked clusters: start\n");
  if(mount("fat32", "/fat", FAT32DEV) < 0)
    fail("mount fat32 failed");

  create_text_file("/fat/keep.txt", "FAT32_SURVIVOR_73");

  // Exercise newly-created multi-slot VFAT LFN directory + VFAT LFN file.
  const char *lfn_dir = "/fat/fsck_vfat_created_long_subdir";
  const char *lfn_file = "/fat/fsck_vfat_created_long_subdir/fsck_vfat_created_long_filename.txt";
  if(mkdir(lfn_dir) < 0)
    fail("mkdir fat32 VFAT LFN subdir failed");
  create_text_file(lfn_file, "VFAT_LFN_SURVIVOR_42");

  // Exercise zero-length files (both fresh 0-byte and O_TRUNC-to-zero).
  int zfd = open("/fat/zero_empty.txt", O_CREATE | O_WRONLY | O_TRUNC);
  if(zfd < 0)
    fail("create fat32 zero_empty.txt failed");
  close(zfd);
  int tfd = open("/fat/zero_trunc.txt", O_CREATE | O_WRONLY | O_TRUNC);
  if(tfd < 0)
    fail("create fat32 zero_trunc.txt failed");
  write_pattern(tfd, 'T', 1024);
  close(tfd);
  tfd = open("/fat/zero_trunc.txt", O_WRONLY | O_TRUNC);
  if(tfd < 0)
    fail("trunc fat32 zero_trunc.txt failed");
  close(tfd);

  // Allocate 8 clusters (4 KiB at 512B/cluster) and unlink while open.
  int orph = open("/fat/orphan.bin", O_CREATE | O_RDWR | O_TRUNC);
  if(orph < 0)
    fail("open fat32 orphan failed");
  write_pattern(orph, 'M', 4096);
  if(unlink("/fat/orphan.bin") < 0)
    fail("unlink fat32 orphan while open failed");

  int old_pid = must_findpid("fat32d");
  kill(old_pid);
  wait_restart("fat32d", old_pid);

  // Automatic recovery remounts the dirty volume; mount-time fsck must reclaim
  // all 8 leaked clusters before the mount becomes live.
  wait_path_ready("/fat/keep.txt",
                  "fat32 mount was not automatically recovered");
  verify_stale_file_fd(orph,
                       "fat32 stale orphan FD remained usable after auto-recovery");
  verify_absent("/fat/orphan.bin",
                "fat32 orphan inode survived auto-recovery fsck");
  if(fsck("fat32", FAT32DEV) >= 0)
    fail("active auto-recovered fat32 mount accepted fsck");

  verify_file_text("/fat/keep.txt", "FAT32_SURVIVOR_73");
  verify_file_text("/fat/longfilename.txt", "fat32-lfn-ok\n");
  verify_file_text(lfn_file, "VFAT_LFN_SURVIVOR_42");
  struct stat st;
  if(stat("/fat/zero_empty.txt", &st) < 0 || st.size != 0 ||
     stat("/fat/zero_trunc.txt", &st) < 0 || st.size != 0)
    fail("fat32 zero-length files corrupted by auto-recovery fsck");
  if(umount("/fat") < 0)
    fail("umount auto-recovered fat32 mount failed");

  // Recovery's mount-time fsck already reclaimed the 8 leaked clusters; an
  // explicit fsck must now report a clean volume (0 repairs).
  int rep1 = fsck("fat32", FAT32DEV);
  if(rep1 != 0)
    fail("explicit fat32 fsck after auto-recovery did not report clean volume");
  int rep2 = fsck("fat32", FAT32DEV);
  if(rep2 != 0)
    fail("second fat32 fsck was not clean (0 repairs)");

  if(mount("fat32", "/fat", FAT32DEV) < 0)
    fail("remount fat32 after fsck failed");
  verify_file_text("/fat/keep.txt", "FAT32_SURVIVOR_73");
  verify_file_text("/fat/longfilename.txt", "fat32-lfn-ok\n");
  verify_file_text(lfn_file, "VFAT_LFN_SURVIVOR_42");
  if(stat("/fat/zero_empty.txt", &st) < 0 || st.size != 0 ||
     stat("/fat/zero_trunc.txt", &st) < 0 || st.size != 0)
    fail("fat32 zero-length files corrupted by explicit remount");

  if(unlink(lfn_file) < 0 ||
     unlink(lfn_dir) < 0 ||
     unlink("/fat/zero_empty.txt") < 0 ||
     unlink("/fat/zero_trunc.txt") < 0 ||
     unlink("/fat/keep.txt") < 0 ||
     umount("/fat") < 0)
    fail("cleanup fat32 survivors failed");
  printf("[4/5] fat32 crash auto-remount reclaims open-unlinked clusters: OK (explicit_repaired=%d)\n",
         rep1);
}

static void
test_fat32_auto_mount_fsck(void)
{
  printf("[5/5] fat32 recovery dirty-bit automatic fsck: start\n");
  if(mount("fat32", "/fat", FAT32DEV) < 0)
    fail("mount fat32 failed");

  create_text_file("/fat/auto_marker.txt", "FAT32_AUTO_MARK_58");

  int orph = open("/fat/autoorph.bin", O_CREATE | O_RDWR | O_TRUNC);
  if(orph < 0)
    fail("open fat32 autoorph failed");
  write_pattern(orph, 'Z', 3072);
  if(unlink("/fat/autoorph.bin") < 0)
    fail("unlink fat32 autoorph failed");

  int old_pid = must_findpid("fat32d");
  kill(old_pid);
  wait_restart("fat32d", old_pid);

  // Automatic recovery mounts the dirty volume directly: dirty FAT[1] bit
  // must trigger mount-time auto-repair without any manual fsck.
  wait_path_ready("/fat/auto_marker.txt",
                  "fat32 mount was not automatically recovered");
  verify_stale_file_fd(orph,
                       "fat32 stale auto-orphan FD remained usable after auto-recovery");
  verify_absent("/fat/autoorph.bin",
                "fat32 auto orphan survived recovery auto-fsck");
  if(umount("/fat") < 0)
    fail("umount auto-recovered fat32 mount failed");
  if(fsck("fat32", FAT32DEV) != 0)
    fail("fat32 recovery auto-fsck on dirty mount left residual inconsistencies");

  // Explicit clean remount after recovery's auto-fsck still works.
  if(mount("fat32", "/fat", FAT32DEV) < 0)
    fail("explicit clean remount fat32 failed");
  verify_file_text("/fat/auto_marker.txt", "FAT32_AUTO_MARK_58");
  create_text_file("/fat/post_auto.txt", "FAT32_POST_AUTO_OK");
  verify_file_text("/fat/post_auto.txt", "FAT32_POST_AUTO_OK");
  // Verify FAT32 handles 0xE5 leading-byte filename via LFN without marking
  // the slot deleted, and multi-slot LFN allocation past deleted slots stays clean.
  const char *e5_path = "/fat/\xe5" "e5lead.txt";
  create_text_file(e5_path, "FAT32_E5_LFN_OK_91");
  verify_file_text(e5_path, "FAT32_E5_LFN_OK_91");
  if(unlink(e5_path) < 0)
    fail("unlink fat32 0xE5-leading file failed");

  if(unlink("/fat/post_auto.txt") < 0 ||
     unlink("/fat/auto_marker.txt") < 0 ||
     umount("/fat") < 0)
    fail("cleanup fat32 auto-fsck marker failed");
  if(fsck("fat32", FAT32DEV) != 0)
    fail("fat32 fsck after 0xE5 LFN roundtrip was not clean");
  printf("[5/5] fat32 recovery dirty-bit automatic fsck: OK\n");
}

int
main(void)
{
  printf("=== fscktest: start ===\n");
  test_clean_and_mounted_guards();
  test_ext2_explicit_fsck_after_crash();
  test_ext2_auto_mount_fsck();
  test_fat32_explicit_fsck_after_crash();
  test_fat32_auto_mount_fsck();
  int token = 6200 + 4;
  printf("fscktest: ALL_OK [TOKEN:FSCK_SELF_HEAL_OK_%d]\n", token);
  exit(0);
}

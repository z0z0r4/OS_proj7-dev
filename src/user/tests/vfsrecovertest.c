// SPDX-License-Identifier: BSD-2-Clause
//
// Filesystem backend VFS-client restart recovery verification (xv6fsd, ext2d,
// fat32d).
//
// A VFS instance (vfsd) receives a strictly monotonic non-zero CAP_W capability
// badge from init and holds exact-nlookup references in each mounted backend
// filesystem daemon.  If vfsd dies those references are never released via
// FS_OP_FORGET, so a replacement vfsd instance (carrying a newer badge) must be
// able to remount both the root volume and previously active ext2/FAT32 volumes
// without inheriting stale pins or leaking unlinked-while-open storage.
//
// Across four vfsd crashes, this test verifies on xv6fs, ext2, and FAT32:
//
//  [1/3] active mounts and open file pins on all three backends survive vfsd
//        restart: the replacement VFS instance auto-remounts root and cleanly
//        remounts/serves/unmounts ext2 and FAT32.
//  [2/3] repeated crash/restart cycles release pinned in-memory slots/inodes
//        and clusters across all three backends.
//  [3/3] files unlinked while still open do not reappear after vfsd crashes,
//        and their on-disk storage (xv6fs inode + block, ext2 inode + direct
//        and indirect blocks, FAT32 multi-cluster chain) is reclaimed on
//        new-session remount.
//
// The test is idempotent: it removes every file/mountpoint it creates and
// tolerates leftovers from an interrupted run at startup.
//

#include "kernel/include/types.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "include/fs.h"
#include "include/file.h"
#include "user/lib/user.h"

#define FILL_FILES         32
#define FILL_CHUNK         4096
#define EXT2_ORPHAN_CHUNKS 4

#define EXT2_MNT "/vrec_ext2"
#define FAT_MNT  "/vrec_fat"

static char fillbuf[FILL_CHUNK];
static char orphan_data[BSIZE];
static int stdio_stale;

static int restore_stdio(void);

static void
fail(const char *msg)
{
  if(stdio_stale)
    restore_stdio();
  printf("vfsrecovertest: FAIL: %s\n", msg);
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

// After vfsd dies, this process's descriptor table lives in the dead instance.
// A fresh VFS instance has no descriptors for this process, so closing 0/1/2
// is harmless and the console open below lands on fd 0; duplicate it onto the
// standard streams.
static int
restore_stdio(void)
{
  int fd;

  close(0);
  close(1);
  close(2);

  fd = open("console", O_RDWR);
  if(fd < 0){
    mknod("console", CONSOLE, 0);
    fd = open("console", O_RDWR);
  }
  if(fd < 0)
    return -1;
  if(fd != 0)
    return -1;
  if(dup(0) < 0 || dup(0) < 0)
    return -1;

  stdio_stale = 0;
  return 0;
}

// Kill the current vfsd and wait for init to run a replacement instance.
static int
crash_vfsd(const char *label)
{
  int old_pid = must_findpid("vfsd");

  stdio_stale = 1;
  if(kill(old_pid) < 0)
    fail("kill vfsd failed");
  int new_pid = wait_restart("vfsd", old_pid);
  if(restore_stdio() < 0)
    fail("restore console stdio failed");
  printf("  %s: vfsd %d -> %d\n", label, old_pid, new_pid);
  return new_pid;
}

static uint64
stat_ino(const char *path)
{
  int fd = open(path, O_RDONLY);
  if(fd < 0)
    fail("stat_ino open failed");
  struct stat st;
  if(fstat(fd, &st) < 0)
    fail("stat_ino fstat failed");
  close(fd);
  return st.ino;
}

static uint64
create_and_write(const char *path, const char *payload)
{
  int len = strlen(payload);
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("open for write failed");
  if(write(fd, payload, len) != len)
    fail("write failed");
  struct stat st;
  if(fstat(fd, &st) < 0)
    fail("fstat failed");
  close(fd);
  return st.ino;
}

static uint64
create_empty(const char *path)
{
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("create failed");
  struct stat st;
  if(fstat(fd, &st) < 0)
    fail("fstat failed");
  close(fd);
  return st.ino;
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
fill_name(int i, char *buf)
{
  const char *prefix = "/vrec_fill";
  int n = 0;

  while(prefix[n]){
    buf[n] = prefix[n];
    n++;
  }
  if(i >= 10)
    buf[n++] = '0' + i / 10;
  buf[n++] = '0' + i % 10;
  buf[n] = 0;
}

static void
cleanup_ext2_probes(void)
{
  unlink(EXT2_MNT "/vrec_pre");
  unlink(EXT2_MNT "/vrec_post");
  unlink(EXT2_MNT "/vrec_cycle");
  unlink(EXT2_MNT "/vrec_probe");
  unlink(EXT2_MNT "/vrec_scratch");
  unlink(EXT2_MNT "/vrec_orphan");
  unlink(EXT2_MNT "/vrec_after");
}

static void
cleanup_fat32_probes(void)
{
  unlink(FAT_MNT "/VPRE.TXT");
  unlink(FAT_MNT "/VPOST.TXT");
  unlink(FAT_MNT "/VCYC.TXT");
  unlink(FAT_MNT "/VPRB.TXT");
  unlink(FAT_MNT "/VCYCDIR");
  unlink(FAT_MNT "/VPRBDIR");
  unlink(FAT_MNT "/VSCR1");
  unlink(FAT_MNT "/VSCR2");
  unlink(FAT_MNT "/VORPH.BIN");
  unlink(FAT_MNT "/VCHK1");
  unlink(FAT_MNT "/VCHK2");
}

static void
cleanup_probe_files(void)
{
  char name[16];

  umount(EXT2_MNT);
  umount(FAT_MNT);
  mkdir(EXT2_MNT);
  mkdir(FAT_MNT);

  if(mount("ext2", EXT2_MNT, EXT2DEV) == 0){
    cleanup_ext2_probes();
    if(umount(EXT2_MNT) < 0)
      fail("startup umount ext2 failed");
  }
  if(mount("fat32", FAT_MNT, FAT32DEV) == 0){
    cleanup_fat32_probes();
    if(umount(FAT_MNT) < 0)
      fail("startup umount fat32 failed");
  }

  unlink("/vrec_root");
  unlink("/vrec_new");
  unlink("/vrec_cycle");
  unlink("/vrec_probe");
  unlink("/vrec_scratch");
  unlink("/vrec_orphan");
  unlink("/vrec_hold");
  unlink("/vrec_after");
  unlink("/vrec_dup");
  for(int i = 0; i < FILL_FILES; i++){
    fill_name(i, name);
    unlink(name);
  }
}

// Write until this file hits the maximum xv6fs file size (return 1) or until
// the volume runs out of space (return 0).  -1 means no inode/directory room
// even to create the file, which also means the volume is full.
static int
fill_one(const char *path)
{
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    return -1;

  int full = 0;
  for(uint off = 0; off < MAXFILE * BSIZE; off += sizeof(fillbuf)){
    int w = write(fd, fillbuf, sizeof(fillbuf));
    if(w != (int)sizeof(fillbuf)){
      full = 1;
      break;
    }
  }
  close(fd);
  return full ? 0 : 1;
}

static void
test_active_mount_recovery(void)
{
  printf("[1/3] root, ext2, and fat32 mounts survive vfsd restart\n");

  if(mount("ext2", EXT2_MNT, EXT2DEV) < 0)
    fail("initial mount ext2 failed");
  if(mount("fat32", FAT_MNT, FAT32DEV) < 0)
    fail("initial mount fat32 failed");

  // Same VFS session must still reject a duplicate mount of an active backend.
  mkdir("/vrec_dup");
  if(mount("ext2", "/vrec_dup", EXT2DEV) >= 0)
    fail("duplicate ext2 mount in same vfsd session unexpectedly succeeded");
  if(mount("fat32", "/vrec_dup", FAT32DEV) >= 0)
    fail("duplicate fat32 mount in same vfsd session unexpectedly succeeded");
  unlink("/vrec_dup");

  write_and_verify("/vrec_root", "VFS_PRE_CRASH_OK");
  write_and_verify(EXT2_MNT "/vrec_pre", "EXT2_VFS_PRE_OK");
  write_and_verify(FAT_MNT "/VPRE.TXT", "FAT32_VFS_PRE_OK");

  // Hold open descriptors on ext2 and FAT32 across the crash so both backends
  // retain non-zero vfs_refs that the dead vfsd never forgets.
  int efd = open(EXT2_MNT "/vrec_pre", O_RDONLY);
  int ffd = open(FAT_MNT "/VPRE.TXT", O_RDONLY);
  if(efd < 0 || ffd < 0)
    fail("pin open ext2/fat32 files before crash failed");

  crash_vfsd("root");

  // Pre-crash descriptors on ext2 and FAT32 must not exist in replacement vfsd.
  if(dup(efd) >= 0 || dup(ffd) >= 0)
    fail("pre-crash ext2/fat32 descriptor unexpectedly valid after vfsd restart");

  verify_read_exact("/vrec_root", "VFS_PRE_CRASH_OK");
  write_and_verify("/vrec_new", "VFS_POST_CRASH_OK");
  verify_read_exact("/vrec_new", "VFS_POST_CRASH_OK");
  if(unlink("/vrec_root") < 0 || unlink("/vrec_new") < 0)
    fail("unlink root probes failed");

  // Replacement vfsd carries a newer CAP_W badge and must remount cleanly.
  if(mount("ext2", EXT2_MNT, EXT2DEV) < 0)
    fail("remount ext2 after vfsd restart failed");
  if(mount("fat32", FAT_MNT, FAT32DEV) < 0)
    fail("remount fat32 after vfsd restart failed");

  verify_read_exact(EXT2_MNT "/vrec_pre", "EXT2_VFS_PRE_OK");
  verify_read_exact(FAT_MNT "/VPRE.TXT", "FAT32_VFS_PRE_OK");
  write_and_verify(EXT2_MNT "/vrec_post", "EXT2_VFS_POST_OK");
  write_and_verify(FAT_MNT "/VPOST.TXT", "FAT32_VFS_POST_OK");

  if(unlink(EXT2_MNT "/vrec_pre") < 0 || unlink(EXT2_MNT "/vrec_post") < 0)
    fail("unlink ext2 probes failed");
  if(unlink(FAT_MNT "/VPRE.TXT") < 0 || unlink(FAT_MNT "/VPOST.TXT") < 0)
    fail("unlink fat32 probes failed");

  // Clean umount proves zero stale vfs_refs survived from the crashed session.
  if(umount(EXT2_MNT) < 0)
    fail("umount ext2 after vfsd recovery failed");
  if(umount(FAT_MNT) < 0)
    fail("umount fat32 after vfsd recovery failed");

  printf("[1/3] OK\n");
}

static void
test_repeated_recovery(void)
{
  printf("[2/3] repeated crash/restart cycles reclaim inodes and slots\n");

  for(int i = 0; i < 2; i++){
    const char *payload = (i == 0) ? "VFS_CYCLE_0_OK" : "VFS_CYCLE_1_OK";

    if(mount("ext2", EXT2_MNT, EXT2DEV) < 0 ||
       mount("fat32", FAT_MNT, FAT32DEV) < 0)
      fail("cycle mount ext2/fat32 failed");

    uint ino_before = create_and_write("/vrec_cycle", payload);
    uint e_ino_before = create_and_write(EXT2_MNT "/vrec_cycle", payload);
    if(mkdir(FAT_MNT "/VCYCDIR") < 0)
      fail("cycle mkdir fat32 failed");
    uint f_clus_before = stat_ino(FAT_MNT "/VCYCDIR");
    uint f_ino_before = create_and_write(FAT_MNT "/VCYC.TXT", payload);

    crash_vfsd("cycle");

    if(mount("ext2", EXT2_MNT, EXT2DEV) < 0 ||
       mount("fat32", FAT_MNT, FAT32DEV) < 0)
      fail("cycle remount ext2/fat32 failed");

    verify_read_exact("/vrec_cycle", payload);
    verify_read_exact(EXT2_MNT "/vrec_cycle", payload);
    verify_read_exact(FAT_MNT "/VCYC.TXT", payload);

    // Unlinking in the new session releases the inode/slot; creating right
    // after must reuse the same identity across all three backends.
    if(unlink("/vrec_cycle") < 0)
      fail("unlink cycle root file failed");
    uint ino_after = create_empty("/vrec_probe");
    if(ino_after != ino_before)
      fail("cycle root inode was not reclaimed");
    write_and_verify("/vrec_probe", payload);
    if(unlink("/vrec_probe") < 0)
      fail("unlink root probe failed");

    if(unlink(EXT2_MNT "/vrec_cycle") < 0)
      fail("unlink cycle ext2 file failed");
    uint e_ino_after = create_empty(EXT2_MNT "/vrec_probe");
    if(e_ino_after != e_ino_before)
      fail("cycle ext2 inode was not reclaimed");
    write_and_verify(EXT2_MNT "/vrec_probe", payload);
    if(unlink(EXT2_MNT "/vrec_probe") < 0)
      fail("unlink ext2 probe failed");

    if(unlink(FAT_MNT "/VCYC.TXT") < 0)
      fail("unlink cycle fat32 file failed");
    uint f_ino_after = create_empty(FAT_MNT "/VPRB.TXT");
    if(f_ino_after != f_ino_before)
      fail("cycle fat32 node slot generation leaked");
    if(unlink(FAT_MNT "/VPRB.TXT") < 0 || unlink(FAT_MNT "/VCYCDIR") < 0)
      fail("unlink fat32 probes failed");
    if(mkdir(FAT_MNT "/VPRBDIR") < 0)
      fail("mkdir fat32 dir probe failed");
    uint f_clus_after = stat_ino(FAT_MNT "/VPRBDIR");
    if(f_clus_after != f_clus_before)
      fail("cycle fat32 cluster was not reclaimed");
    if(unlink(FAT_MNT "/VPRBDIR") < 0)
      fail("unlink fat32 dir probe failed");

    if(umount(EXT2_MNT) < 0 || umount(FAT_MNT) < 0)
      fail("cycle umount ext2/fat32 failed");
  }

  printf("[2/3] OK\n");
}

static void
test_orphan_reclaim(void)
{
  char name[16];
  int full = 0;

  printf("[3/3] unlinked-while-open storage reclaimed across restart\n");

  memset(orphan_data, 'O', sizeof(orphan_data));
  memset(fillbuf, 'F', sizeof(fillbuf));

  if(mount("ext2", EXT2_MNT, EXT2DEV) < 0 ||
     mount("fat32", FAT_MNT, FAT32DEV) < 0)
    fail("orphan mount ext2/fat32 failed");

  // 1. Prepare ext2 open-but-unlinked 16 KiB orphan (12 direct + 1 indirect +
  //    4 indirect data blocks).
  uint64 e_scratch_ino = create_empty(EXT2_MNT "/vrec_scratch");
  if(unlink(EXT2_MNT "/vrec_scratch") < 0)
    fail("unlink ext2 scratch failed");

  int e_ofd = open(EXT2_MNT "/vrec_orphan", O_CREATE | O_WRONLY | O_TRUNC);
  if(e_ofd < 0)
    fail("create ext2 orphan failed");
  for(int i = 0; i < EXT2_ORPHAN_CHUNKS; i++){
    if(write(e_ofd, fillbuf, sizeof(fillbuf)) != (int)sizeof(fillbuf))
      fail("write ext2 orphan failed");
  }
  struct stat e_ost;
  if(fstat(e_ofd, &e_ost) < 0 || e_ost.ino != e_scratch_ino)
    fail("ext2 scratch inode was not reused for orphan");
  if(unlink(EXT2_MNT "/vrec_orphan") < 0)
    fail("unlink ext2 orphan failed");

  // 2. Prepare FAT32 open-but-unlinked 2-cluster orphan file.  Directory inums
  //    in fat32d equal their allocated FAT cluster numbers, letting us bracket
  //    the two lowest free FAT clusters in O(1) without filling 64 MiB.
  if(mkdir(FAT_MNT "/VSCR1") < 0 || mkdir(FAT_MNT "/VSCR2") < 0)
    fail("mkdir fat32 scratch dirs failed");
  uint64 f_clus1 = stat_ino(FAT_MNT "/VSCR1");
  uint64 f_clus2 = stat_ino(FAT_MNT "/VSCR2");
  if(unlink(FAT_MNT "/VSCR1") < 0 || unlink(FAT_MNT "/VSCR2") < 0)
    fail("unlink fat32 scratch dirs failed");

  int f_ofd = open(FAT_MNT "/VORPH.BIN", O_CREATE | O_WRONLY | O_TRUNC);
  if(f_ofd < 0)
    fail("create fat32 orphan failed");
  if(write(f_ofd, orphan_data, sizeof(orphan_data)) != (int)sizeof(orphan_data))
    fail("write fat32 2-cluster orphan failed");
  if(unlink(FAT_MNT "/VORPH.BIN") < 0)
    fail("unlink fat32 orphan failed");

  // 3. Prepare root xv6fs open-but-unlinked orphan, then fill root volume.
  uint64 r_scratch_ino = create_empty("/vrec_scratch");
  if(unlink("/vrec_scratch") < 0)
    fail("unlink root scratch failed");

  int ofd = open("/vrec_orphan", O_CREATE | O_WRONLY | O_TRUNC);
  if(ofd < 0)
    fail("create root orphan failed");
  if(write(ofd, orphan_data, sizeof(orphan_data)) != (int)sizeof(orphan_data))
    fail("write root orphan failed");
  struct stat ost;
  if(fstat(ofd, &ost) < 0 || ost.ino != r_scratch_ino)
    fail("root scratch inode was not reused; cannot prove orphan reclaim");
  if(unlink("/vrec_orphan") < 0)
    fail("unlink root orphan failed");

  create_empty("/vrec_hold");
  int nfilled = 0;
  for(int i = 0; i < FILL_FILES && !full; i++){
    fill_name(i, name);
    int r = fill_one(name);
    if(r >= 0)
      nfilled = i + 1;
    if(r <= 0)
      full = 1;
  }
  if(!full)
    fail("could not fill root volume");

  // Keep ofd, e_ofd, and f_ofd open across the crash: the dead VFS session
  // never sends FS_OP_FORGET for any of the three orphans.
  crash_vfsd("orphan");

  // Verify root xv6fs orphan inode + data block reclaimed.
  if(open("/vrec_orphan", O_RDONLY) >= 0)
    fail("unlinked root file reappeared after vfsd restart");
  if(unlink("/vrec_hold") < 0)
    fail("unlink root hold file failed");

  int afd = open("/vrec_after", O_CREATE | O_WRONLY | O_TRUNC);
  if(afd < 0)
    fail("create root after reclaim failed");
  struct stat ast;
  if(fstat(afd, &ast) < 0 || ast.ino != ost.ino)
    fail("root orphan inode was not reclaimed");
  if(write(afd, orphan_data, sizeof(orphan_data)) != (int)sizeof(orphan_data))
    fail("root orphan data block was not reclaimed");
  close(afd);
  if(unlink("/vrec_after") < 0)
    fail("unlink root after file failed");

  for(int i = 0; i < nfilled; i++){
    fill_name(i, name);
    if(unlink(name) < 0)
      fail("unlink root fill file failed");
  }

  // Verify ext2 orphan inode + direct/indirect blocks reclaimed on remount.
  if(mount("ext2", EXT2_MNT, EXT2DEV) < 0)
    fail("remount ext2 after orphan crash failed");
  if(open(EXT2_MNT "/vrec_orphan", O_RDONLY) >= 0)
    fail("unlinked ext2 file reappeared after vfsd restart");

  int e_afd = open(EXT2_MNT "/vrec_after", O_CREATE | O_RDWR | O_TRUNC);
  if(e_afd < 0)
    fail("create ext2 after reclaim failed");
  struct stat e_ast;
  if(fstat(e_afd, &e_ast) < 0 || e_ast.ino != e_ost.ino || e_ast.size != 0)
    fail("ext2 orphan inode was not reclaimed cleanly");
  memset(fillbuf, 'A', sizeof(fillbuf));
  for(int i = 0; i < EXT2_ORPHAN_CHUNKS; i++){
    if(write(e_afd, fillbuf, sizeof(fillbuf)) != (int)sizeof(fillbuf))
      fail("ext2 post-reclaim write failed");
  }
  close(e_afd);
  e_afd = open(EXT2_MNT "/vrec_after", O_RDONLY);
  if(e_afd < 0)
    fail("reopen ext2 after file failed");
  for(int i = 0; i < EXT2_ORPHAN_CHUNKS; i++){
    memset(fillbuf, 0, sizeof(fillbuf));
    if(read(e_afd, fillbuf, sizeof(fillbuf)) != (int)sizeof(fillbuf) ||
       fillbuf[0] != 'A' || fillbuf[sizeof(fillbuf) - 1] != 'A')
      fail("ext2 post-reclaim readback mismatch");
  }
  close(e_afd);
  if(unlink(EXT2_MNT "/vrec_after") < 0 ||
     umount(EXT2_MNT) < 0)
    fail("cleanup ext2 after orphan reclaim failed");

  // Verify FAT32 orphan 2-cluster chain reclaimed on remount.
  if(mount("fat32", FAT_MNT, FAT32DEV) < 0)
    fail("remount fat32 after orphan crash failed");
  if(open(FAT_MNT "/VORPH.BIN", O_RDONLY) >= 0)
    fail("unlinked fat32 file reappeared after vfsd restart");
  if(mkdir(FAT_MNT "/VCHK1") < 0 || mkdir(FAT_MNT "/VCHK2") < 0)
    fail("mkdir fat32 post-reclaim dirs failed");
  if(stat_ino(FAT_MNT "/VCHK1") != f_clus1 ||
     stat_ino(FAT_MNT "/VCHK2") != f_clus2)
    fail("fat32 orphan cluster chain was not reclaimed");
  if(unlink(FAT_MNT "/VCHK1") < 0 ||
     unlink(FAT_MNT "/VCHK2") < 0 ||
     umount(FAT_MNT) < 0)
    fail("cleanup fat32 after orphan reclaim failed");

  if(unlink(EXT2_MNT) < 0 || unlink(FAT_MNT) < 0)
    fail("cleanup mountpoint dirs failed");

  printf("[3/3] OK\n");
}

int
main(int argc, char *argv[])
{
  printf("=== vfsrecovertest: start ===\n");
  cleanup_probe_files();
  test_active_mount_recovery();
  test_repeated_recovery();
  test_orphan_reclaim();
  printf("vfsrecovertest: ALL_OK\n");
  exit(0);
}

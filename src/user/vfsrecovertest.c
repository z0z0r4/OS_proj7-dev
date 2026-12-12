// SPDX-License-Identifier: BSD-2-Clause
//
// xv6fsd VFS-client restart recovery verification.
//
// A VFS instance (vfsd) holds exact-nlookup references in its backend
// filesystem daemon.  If vfsd dies those references are never released, so a
// replacement instance must be able to remount the root volume without
// inheriting stale pins.  This test crashes vfsd and verifies:
//
//  [1/3] root volume data survives the restart and the replacement VFS
//        instance serves new create/write/read/unlink operations.
//  [2/3] repeated crash/restart cycles reclaim the inodes used by test files:
//        a file created after a restart reuses the inode freed just before it.
//  [3/3] a file that was unlinked while still open does not reappear, and its
//        inode and data block are reclaimed across the restart.  The volume is
//        filled first, so a successful one-block write after the crash can
//        only come from the reclaimed block.
//
// The test is idempotent: it removes every file it creates and tolerates
// leftovers from an interrupted run at startup.
//

#include "kernel/types.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "include/fs.h"
#include "include/file.h"
#include "user/user.h"

#define FILL_FILES 32
#define FILL_CHUNK 4096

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

static uint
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

static uint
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
cleanup_probe_files(void)
{
  char name[16];

  unlink("/vrec_root");
  unlink("/vrec_new");
  unlink("/vrec_cycle");
  unlink("/vrec_probe");
  unlink("/vrec_scratch");
  unlink("/vrec_orphan");
  unlink("/vrec_hold");
  unlink("/vrec_after");
  for(int i = 0; i < FILL_FILES; i++){
    fill_name(i, name);
    unlink(name);
  }
}

// Write until this file hits the maximum file size (return 1) or until the
// volume runs out of space (return 0).  -1 means no inode/directory room even
// to create the file, which also means the volume is full.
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
test_root_recovery(void)
{
  printf("[1/3] root volume survives vfsd restart\n");

  write_and_verify("/vrec_root", "VFS_PRE_CRASH_OK");
  crash_vfsd("root");
  verify_read_exact("/vrec_root", "VFS_PRE_CRASH_OK");
  write_and_verify("/vrec_new", "VFS_POST_CRASH_OK");
  verify_read_exact("/vrec_new", "VFS_POST_CRASH_OK");
  if(unlink("/vrec_root") < 0 || unlink("/vrec_new") < 0)
    fail("unlink root probes failed");

  printf("[1/3] OK\n");
}

static void
test_repeated_recovery(void)
{
  printf("[2/3] repeated crash/restart cycles reclaim inodes\n");

  for(int i = 0; i < 2; i++){
    const char *payload = (i == 0) ? "VFS_CYCLE_0_OK" : "VFS_CYCLE_1_OK";
    uint ino_before = create_and_write("/vrec_cycle", payload);
    crash_vfsd("cycle");
    verify_read_exact("/vrec_cycle", payload);

    // Unlinking in the new session releases the inode; a file created right
    // after must reuse it, proving no stale reference leaked across the crash.
    if(unlink("/vrec_cycle") < 0)
      fail("unlink cycle file failed");
    uint ino_after = create_empty("/vrec_probe");
    if(ino_after != ino_before)
      fail("cycle inode was not reclaimed");
    write_and_verify("/vrec_probe", payload);
    if(unlink("/vrec_probe") < 0)
      fail("unlink probe failed");
  }

  printf("[2/3] OK\n");
}

static void
test_orphan_reclaim(void)
{
  char name[16];
  int full = 0;

  printf("[3/3] unlinked-while-open inode/data reclaimed across restart\n");

  memset(orphan_data, 'O', sizeof(orphan_data));
  memset(fillbuf, 'F', sizeof(fillbuf));

  // Free the lowest inode, then re-create the orphan there: after the crash a
  // reclaimed orphan inode is the first one the allocator will hand out.
  int sfd = open("/vrec_scratch", O_CREATE | O_WRONLY | O_TRUNC);
  if(sfd < 0)
    fail("create scratch failed");
  struct stat sst;
  if(fstat(sfd, &sst) < 0)
    fail("fstat scratch failed");
  close(sfd);
  if(unlink("/vrec_scratch") < 0)
    fail("unlink scratch failed");

  int ofd = open("/vrec_orphan", O_CREATE | O_WRONLY | O_TRUNC);
  if(ofd < 0)
    fail("create orphan failed");
  if(write(ofd, orphan_data, sizeof(orphan_data)) != (int)sizeof(orphan_data))
    fail("write orphan failed");
  struct stat ost;
  if(fstat(ofd, &ost) < 0)
    fail("fstat orphan failed");
  if(ost.ino != sst.ino)
    fail("scratch inode was not reused; cannot prove orphan reclaim");
  if(unlink("/vrec_orphan") < 0)
    fail("unlink orphan failed");
  // Keep ofd open across the crash: the old VFS instance is the only client
  // retaining the unlinked inode.

  // A closed file whose directory entry can be freed after the crash, so the
  // post-crash create needs no new directory block on a full volume.
  int hfd = open("/vrec_hold", O_CREATE | O_WRONLY | O_TRUNC);
  if(hfd < 0)
    fail("create hold failed");
  close(hfd);

  for(int i = 0; i < FILL_FILES && !full; i++){
    fill_name(i, name);
    if(fill_one(name) <= 0)
      full = 1;
  }
  if(!full)
    fail("could not fill the volume");

  crash_vfsd("orphan");

  if(open("/vrec_orphan", O_RDONLY) >= 0)
    fail("unlinked file reappeared after vfsd restart");

  if(unlink("/vrec_hold") < 0)
    fail("unlink hold file failed");

  int afd = open("/vrec_after", O_CREATE | O_WRONLY | O_TRUNC);
  if(afd < 0)
    fail("create after reclaim failed");
  struct stat ast;
  if(fstat(afd, &ast) < 0)
    fail("fstat after failed");
  if(ast.ino != ost.ino)
    fail("orphan inode was not reclaimed");
  if(write(afd, orphan_data, sizeof(orphan_data)) != (int)sizeof(orphan_data))
    fail("orphan data block was not reclaimed");
  close(afd);
  if(unlink("/vrec_after") < 0)
    fail("unlink after file failed");

  for(int i = 0; i < FILL_FILES; i++){
    fill_name(i, name);
    unlink(name);
  }

  printf("[3/3] OK\n");
}

int
main(int argc, char *argv[])
{
  printf("=== vfsrecovertest: start ===\n");
  cleanup_probe_files();
  test_root_recovery();
  test_repeated_recovery();
  test_orphan_reclaim();
  printf("vfsrecovertest: ALL_OK\n");
  exit(0);
}

// SPDX-License-Identifier: BSD-2-Clause
//
// End-to-end regression test for filesystem metadata block read error
// propagation across ext2d, fat32d, xv6fsd, and vfsd (GitHub Issue #43).
//
// Verifies that when underlying block reads fail (virtio_diskd endpoint dead
// on uncached metadata blocks), none of the filesystem daemons conflate I/O
// errors with sparse zero-filled holes, EOF (0 bytes / 0 dirents), ENOENT
// during create/lookup, or empty directories during rmdir/unlink, and that
// open(..., O_TRUNC) fails honestly without clobbering cached file state.

#include "kernel/include/types.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "user/lib/user.h"

#define EXT2_IND_ENTRIES 196
#define EXT2_BLK11_KEEP  185
#define EXT2_BLK12_PROBE 193

#define FAT_DIR_ENTRIES  20
#define FAT_CLUS0_KEEP   13
#define FAT_CLUS1_PROBE  15

static uchar io_buf[4096];
static uchar dent_buf[512];

static void
fail(const char *msg) __attribute__((noreturn));

static void
fail(const char *msg)
{
  printf("fsioerrtest: FAIL: %s\n", msg);
  exit(1);
}

static void
put_dec3(char *p, int v)
{
  p[0] = (char)('0' + ((v / 100) % 10));
  p[1] = (char)('0' + ((v / 10) % 10));
  p[2] = (char)('0' + (v % 10));
}

// Build "/mnt/bigdir/ext2_long_entry_NNN_0123456789abcdef0123456789abcdef0123"
// (56-byte basename -> 64-byte ext2_dirent rec_len -> 16 entries per 1 KiB block).
static void
fmt_ext2_bigdir_entry(char *out, int idx)
{
  const char *prefix = "/mnt/bigdir/ext2_long_entry_";
  const char *suffix = "_0123456789abcdef0123456789abcdef0123";
  uint plen = strlen(prefix);
  memmove(out, prefix, plen);
  put_dec3(out + plen, idx);
  strcpy(out + plen + 3, suffix);
}

// Build "/fat/mdir/fNN.txt" (plain lowercase 8.3 -> 1 32-byte slot per entry,
// 16 slots per 512-byte FAT32 cluster).
static void
fmt_fat_mdir_entry(char *out, int idx)
{
  const char *prefix = "/fat/mdir/f";
  uint plen = strlen(prefix);
  memmove(out, prefix, plen);
  out[plen + 0] = (char)('0' + ((idx / 10) % 10));
  out[plen + 1] = (char)('0' + (idx % 10));
  strcpy(out + plen + 2, ".txt");
}

static void
create_empty_file(const char *path)
{
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("create_empty_file open failed");
  close(fd);
}

static void
write_filled_file(const char *path, uchar fill, int nblocks_1k)
{
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("write_filled_file open failed");
  memset(io_buf, fill, sizeof(io_buf));
  int rem = nblocks_1k * 1024;
  while(rem > 0){
    int chunk = (rem > (int)sizeof(io_buf)) ? (int)sizeof(io_buf) : rem;
    if(write(fd, io_buf, chunk) != chunk)
      fail("write_filled_file write failed");
    rem -= chunk;
  }
  close(fd);
}

static void
write_exact_str(const char *path, const char *s)
{
  int len = (int)strlen(s);
  int fd = open(path, O_CREATE | O_WRONLY | O_TRUNC);
  if(fd < 0)
    fail("write_exact_str open failed");
  if(write(fd, s, len) != len)
    fail("write_exact_str write failed");
  close(fd);
}

static void
advance_fd_verified(int fd, int nbytes, uchar expected)
{
  int rem = nbytes;
  while(rem > 0){
    int chunk = (rem > (int)sizeof(io_buf)) ? (int)sizeof(io_buf) : rem;
    int r = read(fd, io_buf, chunk);
    if(r != chunk)
      fail("advance_fd_verified short read");
    for(int i = 0; i < r; i++){
      if(io_buf[i] != expected)
        fail("advance_fd_verified byte mismatch");
    }
    rem -= r;
  }
}

static int
open_warm_keep_fd(const char *path, const char *expected)
{
  int len = (int)strlen(expected);
  int tfd = open(path, O_RDONLY);
  if(tfd < 0)
    fail("open_warm_keep_fd warmup open failed");
  memset(io_buf, 0, 64);
  if(read(tfd, io_buf, len) != len || memcmp(io_buf, expected, (uint)len) != 0)
    fail("open_warm_keep_fd warmup read mismatch");
  close(tfd);

  int kfd = open(path, O_RDONLY);
  if(kfd < 0)
    fail("open_warm_keep_fd keep open failed");
  return kfd;
}

static void
crash_loop_virtio_diskd(void)
{
  int kills = 0;
  int last_pid = -1;
  for(int t = 0; t < 120 && kills < 7; t++){
    int p = findpid("virtio_diskd");
    if(p > 0 && p != last_pid){
      if(kill(p) == 0){
        last_pid = p;
        kills++;
      }
    }
    pause(1);
  }

  int absent = 0;
  for(int t = 0; t < 90 && absent < 15; t++){
    if(findpid("virtio_diskd") <= 0)
      absent++;
    else
      absent = 0;
    pause(1);
  }
  if(absent < 15)
    fail("virtio_diskd did not stay down after crash loop");
}

int
main(void)
{
  char path_buf[128];
  struct stat st;

  printf("=== fsioerrtest: preparing ext2, fat32, and xv6fs fixtures ===\n");

  if(mkdir("/mnt") < 0 || mkdir("/fat") < 0)
    fail("mkdir /mnt or /fat failed");
  if(mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("initial mount ext2 failed");
  if(mount("fat32", "/fat", FAT32DEV) < 0)
    fail("initial mount fat32 failed");

  // 1. ext2 fixtures: 16 KiB indirect-block file, O_TRUNC sentinel, and a
  //    13-block directory whose direct blocks 0..11 hold only deleted slots
  //    (plus one sentinel entry in block 11 deleted after remount) while
  //    indirect block 12 holds live entries.
  write_filled_file("/mnt/indfile", 'Z', 16);
  write_exact_str("/mnt/truncme", "KEEP_ME_DATA");
  if(mkdir("/mnt/bigdir") < 0)
    fail("mkdir /mnt/bigdir failed");
  for(int i = 0; i < EXT2_IND_ENTRIES; i++){
    fmt_ext2_bigdir_entry(path_buf, i);
    create_empty_file(path_buf);
  }
  if(stat("/mnt/bigdir", &st) < 0 || st.size < 13 * 1024)
    fail("ext2 /mnt/bigdir did not spill into indirect block 12");
  for(int i = 0; i <= 190; i++){
    if(i == EXT2_BLK11_KEEP)
      continue;
    fmt_ext2_bigdir_entry(path_buf, i);
    if(unlink(path_buf) < 0)
      fail("unlink ext2 direct-block entry failed");
  }

  // 2. fat32 fixtures: 2 KiB (4-cluster) file, O_TRUNC sentinel, and a
  //    2-cluster directory whose cluster 0 holds one temporary 0-byte sentinel
  //    while cluster 1 holds live files.
  write_filled_file("/fat/chain.bin", 'F', 2);
  write_exact_str("/fat/trunc.bin", "FAT_KEEP_DATA");
  if(mkdir("/fat/mdir") < 0)
    fail("mkdir /fat/mdir failed");
  for(int i = 0; i < FAT_DIR_ENTRIES; i++){
    fmt_fat_mdir_entry(path_buf, i);
    create_empty_file(path_buf);
  }
  for(int i = 0; i < FAT_CLUS0_KEEP; i++){
    fmt_fat_mdir_entry(path_buf, i);
    if(unlink(path_buf) < 0)
      fail("unlink fat32 cluster-0 entry failed");
  }

  // Remount ext2 and fat32 so both vfsd's dcache and the daemons' 128-block
  // bcaches start completely cold.
  if(umount("/mnt") < 0 || mount("ext2", "/mnt", EXT2DEV) < 0)
    fail("remount ext2 failed");
  if(umount("/fat") < 0 || mount("fat32", "/fat", FAT32DEV) < 0)
    fail("remount fat32 failed");

  // Position ext2 file descriptors right at indirect block 12 (offset 12288)
  // without loading ei->addrs[12] or bg_block_bitmap into ext2d's bcache.
  int ext2_rfd = open("/mnt/indfile", O_RDONLY);
  int ext2_wfd = open("/mnt/indfile", O_RDWR);
  if(ext2_rfd < 0 || ext2_wfd < 0)
    fail("open /mnt/indfile failed");
  advance_fd_verified(ext2_rfd, 12 * 1024, 'Z');
  advance_fd_verified(ext2_wfd, 12 * 1024, 'Z');
  int ext2_keep_fd = open_warm_keep_fd("/mnt/truncme", "KEEP_ME_DATA");

  // Delete the block-11 sentinel: warms /mnt root dir + /mnt/bigdir direct
  // blocks 0..11 while leaving /mnt/bigdir's indirect block addrs[12] uncached.
  fmt_ext2_bigdir_entry(path_buf, EXT2_BLK11_KEEP);
  if(unlink(path_buf) < 0)
    fail("unlink ext2 block-11 sentinel failed");
  int ext2_dir_fd = open("/mnt/bigdir", O_RDONLY);
  if(ext2_dir_fd < 0)
    fail("open /mnt/bigdir failed");

  // Position fat32 file descriptors right at cluster 1 (offset 512) without
  // touching FAT0 block 0 (cluster 0 uses fn->first_clus directly).
  int fat_rfd = open("/fat/chain.bin", O_RDONLY);
  int fat_wfd = open("/fat/chain.bin", O_RDWR);
  if(fat_rfd < 0 || fat_wfd < 0)
    fail("open /fat/chain.bin failed");
  advance_fd_verified(fat_rfd, 512, 'F');
  advance_fd_verified(fat_wfd, 512, 'F');
  int fat_keep_fd = open_warm_keep_fd("/fat/trunc.bin", "FAT_KEEP_DATA");

  // Delete the 0-byte cluster-0 sentinel in /fat/mdir: warms /fat root +
  // /fat/mdir cluster 0 without reading FAT0 block 0.
  fmt_fat_mdir_entry(path_buf, FAT_CLUS0_KEEP);
  if(unlink(path_buf) < 0)
    fail("unlink fat32 cluster-0 sentinel failed");
  int fat_dir_fd = open("/fat/mdir", O_RDONLY);
  if(fat_dir_fd < 0)
    fail("open /fat/mdir failed");

  // 3. xv6fs fixtures on "/": 16 KiB indirect-block file, O_TRUNC sentinel,
  //    and non-empty directory /xv6_nedir. Evict xv6fsd's NBUF-block bcache
  //    and vfsd's per-mount leaf dentry LRU before opening test handles.
  write_filled_file("/xv6_ind", 'V', 16);
  write_exact_str("/xv6_trunc", "XV6_KEEP_DATA");
  if(mkdir("/xv6_nedir") < 0)
    fail("mkdir /xv6_nedir failed");
  create_empty_file("/xv6_nedir/child");

  write_filled_file("/xv6_evict", 'E', NBUF + 16);
  if(mkdir("/xv6_evd") < 0)
    fail("mkdir /xv6_evd failed");
  for(int i = 0; i < DENTRY_CACHE_PER_MNT + 4; i++){
    char ep[32];
    ep[0] = '/'; ep[1] = 'x'; ep[2] = 'v'; ep[3] = '6'; ep[4] = '_';
    ep[5] = 'e'; ep[6] = 'v'; ep[7] = 'd'; ep[8] = '/'; ep[9] = 'e';
    ep[10] = (char)('0' + ((i / 100) % 10));
    ep[11] = (char)('0' + ((i / 10) % 10));
    ep[12] = (char)('0' + (i % 10));
    ep[13] = '\0';
    create_empty_file(ep);
    (void)stat(ep, &st);
  }

  int evfd = open("/xv6_evict", O_RDONLY);
  if(evfd < 0)
    fail("open /xv6_evict failed");
  advance_fd_verified(evfd, (NBUF + 16) * 1024, 'E');
  close(evfd);

  int xv6_rfd = open("/xv6_ind", O_RDONLY);
  int xv6_wfd = open("/xv6_ind", O_RDWR);
  if(xv6_rfd < 0 || xv6_wfd < 0)
    fail("open /xv6_ind failed");
  advance_fd_verified(xv6_rfd, 12 * 1024, 'V');
  advance_fd_verified(xv6_wfd, 12 * 1024, 'V');
  int xv6_keep_fd = open_warm_keep_fd("/xv6_trunc", "XV6_KEEP_DATA");
  int xv6_dir_fd = open("/xv6_nedir", O_RDONLY);
  if(xv6_dir_fd < 0)
    fail("open /xv6_nedir failed");

  printf("=== fsioerrtest: crash-looping virtio_diskd to force EIPC_DEAD ===\n");
  crash_loop_virtio_diskd();

  // ---- Verify ext2d honest error propagation ----
  memset(io_buf, 0xAA, 512);
  if(read(ext2_rfd, io_buf, 512) >= 0)
    fail("ext2 read on unreadable indirect block did not return -1");
  if(write(ext2_wfd, "X", 1) >= 0)
    fail("ext2 write on unreadable indirect block did not return -1");
  close(ext2_rfd);
  close(ext2_wfd);

  int dr = 0;
  while((dr = getdents(ext2_dir_fd, dent_buf, sizeof(dent_buf))) > 0)
    ;
  if(dr >= 0)
    fail("ext2 getdents treated indirect block I/O error as EOF");
  close(ext2_dir_fd);

  fmt_ext2_bigdir_entry(path_buf, EXT2_BLK12_PROBE);
  if(open(path_buf, O_RDONLY) >= 0)
    fail("ext2 lookup across unreadable indirect block succeeded");
  if(open("/mnt/bigdir/dup_probe", O_CREATE | O_RDWR) >= 0)
    fail("ext2 create succeeded despite unreadable indirect dir block");
  if(unlink("/mnt/bigdir") >= 0)
    fail("ext2 unlinked non-empty directory on indirect block I/O error");
  if(open("/mnt/truncme", O_WRONLY | O_TRUNC) >= 0)
    fail("ext2 open(O_TRUNC) succeeded while virtio_diskd dead");
  if(fstat(ext2_keep_fd, &st) < 0 || st.size != 12)
    fail("ext2 failed O_TRUNC clobbered cached inode size");
  memset(io_buf, 0, 32);
  if(read(ext2_keep_fd, io_buf, 12) != 12 ||
     memcmp(io_buf, "KEEP_ME_DATA", 12) != 0)
    fail("ext2 failed O_TRUNC clobbered cached file data");
  close(ext2_keep_fd);

  // ---- Verify fat32d honest error propagation ----
  memset(io_buf, 0xAA, 512);
  if(read(fat_rfd, io_buf, 512) >= 0)
    fail("fat32 read across unreadable FAT sector did not return -1");
  if(write(fat_wfd, "X", 1) >= 0)
    fail("fat32 write across unreadable FAT sector did not return -1");
  close(fat_rfd);
  close(fat_wfd);

  while((dr = getdents(fat_dir_fd, dent_buf, sizeof(dent_buf))) > 0)
    ;
  if(dr >= 0)
    fail("fat32 getdents treated FAT read error as EOF");
  close(fat_dir_fd);

  fmt_fat_mdir_entry(path_buf, FAT_CLUS1_PROBE);
  if(open(path_buf, O_RDONLY) >= 0)
    fail("fat32 lookup across unreadable FAT sector succeeded");
  if(open("/fat/mdir/dup.txt", O_CREATE | O_RDWR) >= 0)
    fail("fat32 create succeeded despite unreadable FAT sector");
  if(unlink("/fat/mdir") >= 0)
    fail("fat32 unlinked non-empty directory on FAT read error");
  if(open("/fat/trunc.bin", O_WRONLY | O_TRUNC) >= 0)
    fail("fat32 open(O_TRUNC) succeeded while virtio_diskd dead");
  if(fstat(fat_keep_fd, &st) < 0 || st.size != 13)
    fail("fat32 failed O_TRUNC clobbered cached node size");
  memset(io_buf, 0, 32);
  if(read(fat_keep_fd, io_buf, 13) != 13 ||
     memcmp(io_buf, "FAT_KEEP_DATA", 13) != 0)
    fail("fat32 failed O_TRUNC clobbered cached file data");
  close(fat_keep_fd);

  // ---- Verify xv6fsd honest error propagation ----
  memset(io_buf, 0xAA, 512);
  if(read(xv6_rfd, io_buf, 512) >= 0)
    fail("xv6fs read on unreadable indirect block did not return -1");
  if(write(xv6_wfd, "X", 1) >= 0)
    fail("xv6fs write on unreadable indirect block did not return -1");
  close(xv6_rfd);
  close(xv6_wfd);

  while((dr = getdents(xv6_dir_fd, dent_buf, sizeof(dent_buf))) > 0)
    ;
  if(dr >= 0)
    fail("xv6fs getdents treated directory block I/O error as EOF");
  close(xv6_dir_fd);

  if(open("/xv6_nedir/child", O_RDONLY) >= 0)
    fail("xv6fs lookup on unreadable directory block succeeded");
  if(open("/xv6_nedir/dup", O_CREATE | O_RDWR) >= 0)
    fail("xv6fs create succeeded despite unreadable directory block");
  if(unlink("/xv6_nedir") >= 0)
    fail("xv6fs unlinked non-empty directory on directory block I/O error");
  if(open("/xv6_trunc", O_WRONLY | O_TRUNC) >= 0)
    fail("xv6fs open(O_TRUNC) succeeded while virtio_diskd dead");
  if(fstat(xv6_keep_fd, &st) < 0 || st.size != 13)
    fail("xv6fs failed O_TRUNC clobbered cached inode size");
  memset(io_buf, 0, 32);
  if(read(xv6_keep_fd, io_buf, 13) != 13 ||
     memcmp(io_buf, "XV6_KEEP_DATA", 13) != 0)
    fail("xv6fs failed O_TRUNC clobbered cached file data");
  close(xv6_keep_fd);

  int token = 4300 + 14;
  printf("fsioerrtest: ALL_OK [TOKEN:FS_IO_ERR_%d]\n", token);
  exit(0);
}

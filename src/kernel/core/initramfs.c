// SPDX-License-Identifier: BSD-2-Clause
//
// Minimal read-only in-memory initramfs backed by an SVR4 'newc' (070701)
// cpio archive embedded in kernel .rodata.
//
// Used only to bootstrap early user programs (e.g. "/boot/init") directly
// from memory without depending on a filesystem driver.

#include "types.h"
#include "param.h"
#include "riscv.h"
#include "defs.h"
#include "initramfs.h"

#define CPIO_HDR_LEN    110U
#define CPIO_S_IFMT     0170000U
#define CPIO_S_IFREG    0100000U

#define CPIO_MAGIC_NEWC  "070701"
#define CPIO_MAGIC_CRC   "070702"
#define CPIO_MAGIC_LEN   6U

#define CPIO_MODE_OFFSET  14U
#define CPIO_FILESIZE_OFFSET  54U
#define CPIO_NAMESIZE_OFFSET  94U

extern const uchar _initramfs_start[];
extern const uchar _initramfs_end[];

static struct initramfs_entry boot_entries[NINITRAMFS_MAX];
static int boot_nentries = 0;

static uint64
align4_u64(uint64 x)
{
  return (x + 3ULL) & ~3ULL;
}

static int
parse_hex8(const uchar *p, uint32 *out)
{
  uint32 v = 0;

  for(int i = 0; i < 8; i++){
    uchar c = p[i];
    uint32 d;
    if(c >= '0' && c <= '9')
      d = (uint32)(c - '0');
    else if(c >= 'a' && c <= 'f')
      d = (uint32)(c - 'a' + 10);
    else if(c >= 'A' && c <= 'F')
      d = (uint32)(c - 'A' + 10);
    else
      return -1;
    v = (v << 4) | d;
  }
  *out = v;
  return 0;
}

static const char *
strip_prefix(const char *name)
{
  while(*name == '/')
    name++;
  while(name[0] == '.' && name[1] == '/'){
    name += 2;
    while(*name == '/')
      name++;
  }
  return name;
}

void
initramfsinit(void)
{
  uint64 total = (uint64)(_initramfs_end - _initramfs_start);
  uint64 pos = 0;
  uint64 payload_bytes = 0;
  int saw_trailer = 0;

  boot_nentries = 0;
  if(total == 0)
    panic("initramfs: empty archive");

  while(pos < total){
    if(total - pos < CPIO_HDR_LEN)
      panic("initramfs: truncated header");

    const uchar *hdr = _initramfs_start + pos;

    // 070701 newc and 070702 crc cpio formats are OK
    if(memcmp(hdr, CPIO_MAGIC_NEWC, CPIO_MAGIC_LEN) != 0 && memcmp(hdr, CPIO_MAGIC_CRC, CPIO_MAGIC_LEN) != 0)
      panic("initramfs: bad cpio magic");

    uint32 mode, filesize, namesize;
    if(parse_hex8(hdr + CPIO_MODE_OFFSET, &mode) < 0 ||
       parse_hex8(hdr + CPIO_FILESIZE_OFFSET, &filesize) < 0 ||
       parse_hex8(hdr + CPIO_NAMESIZE_OFFSET, &namesize) < 0)
      panic("initramfs: malformed hex field");

    if(namesize < 1 || namesize > MAXPATH)
      panic("initramfs: invalid namesize");

    uint64 data_off = align4_u64((uint64)CPIO_HDR_LEN + (uint64)namesize);
    if(data_off > total - pos)
      panic("initramfs: name overruns archive");

    const char *raw_name = (const char *)(hdr + CPIO_HDR_LEN);
    if(raw_name[namesize - 1] != '\0')
      panic("initramfs: unterminated name");

    uint64 data_aligned = align4_u64((uint64)filesize);
    if(data_aligned > total - pos - data_off)
      panic("initramfs: data overruns archive");

    if(strncmp(raw_name, "TRAILER!!!", sizeof("TRAILER!!!")) == 0){
      saw_trailer = 1;
      break;
    }

    const char *norm = strip_prefix(raw_name);
    if(*norm != '\0' && (mode & CPIO_S_IFMT) == CPIO_S_IFREG){
      if(boot_nentries >= NINITRAMFS_MAX)
        panic("initramfs: too many entries");
      boot_entries[boot_nentries].name = norm;
      boot_entries[boot_nentries].data = hdr + data_off;
      boot_entries[boot_nentries].size = (uint64)filesize;
      boot_entries[boot_nentries].mode = mode;
      boot_entries[boot_nentries].ino = (uint32)(boot_nentries + 2);
      boot_nentries++;
      payload_bytes += (uint64)filesize;
    }

    pos += data_off + data_aligned;
  }

  if(!saw_trailer)
    panic("initramfs: missing TRAILER!!!");

  printf("initramfs: %d files (%lu bytes)\n", boot_nentries, payload_bytes);
}

int
initramfs_lookup(const char *name, struct initramfs_entry *out)
{
  if(name == 0)
    return -1;
  name = strip_prefix(name);
  if(*name == '\0')
    return -1;

  for(int i = 0; i < boot_nentries; i++){
    if(strncmp(boot_entries[i].name, name, MAXPATH) == 0){
      if(out)
        *out = boot_entries[i];
      return 0;
    }
  }
  return -1;
}

// SPDX-License-Identifier: BSD-2-Clause
//
// User-space SVR4 `newc` CPIO archive parser and cold ELF64 task loader.
// Populates `CREATED` tasks directly from `init`'s embedded `.rodata` service
// archive via `proc_vm_alloc` / `proc_vm_write`, free of supervision policy.
//

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/param.h"
#include "kernel/include/riscv.h"
#include "kernel/include/memlayout.h"
#include "kernel/include/elf.h"
#include "abi/pm_abi.h"
#include "user/lib/user.h"
#include "user/srv/init_loader.h"

#define SVC_MAX_ARCHIVE      16
#define SVC_MAX_PHDR         32

#define CPIO_HDR_LEN         110U
#define CPIO_S_IFMT          0170000U
#define CPIO_S_IFREG         0100000U
#define CPIO_MAGIC_NEWC      "070701"
#define CPIO_MAGIC_CRC       "070702"
#define CPIO_MAGIC_LEN       6U
#define CPIO_MODE_OFFSET     14U
#define CPIO_FILESIZE_OFFSET 54U
#define CPIO_NAMESIZE_OFFSET 94U

extern const uchar _svc_cpio_start[];
extern const uchar _svc_cpio_end[];

struct svc_archive_entry {
  const char  *name;
  const uchar *data;
  uint64       size;
};

static struct svc_archive_entry svc_archive[SVC_MAX_ARCHIVE];
static int svc_archive_cnt;
static uchar svc_stack_scratch[USERSTACK * PGSIZE];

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
strip_cpio_prefix(const char *name)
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

static void
loader_strcopy(char *dst, const char *src, uint max)
{
  if(max == 0)
    return;
  uint i = 0;
  while(i + 1 < max && src[i] != '\0'){
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static int
svc_archive_lookup(const char *name, const uchar **data_out, uint64 *sz_out)
{
  if(name == 0)
    return -1;
  name = strip_cpio_prefix(name);
  for(int i = 0; i < svc_archive_cnt; i++){
    if(strcmp(svc_archive[i].name, name) == 0){
      if(data_out)
        *data_out = svc_archive[i].data;
      if(sz_out)
        *sz_out = svc_archive[i].size;
      return 0;
    }
  }
  return -1;
}

int
init_archive_init(void)
{
  uint64 total = (uint64)(_svc_cpio_end - _svc_cpio_start);
  uint64 pos = 0;
  int saw_trailer = 0;

  svc_archive_cnt = 0;
  if(total == 0)
    return -1;

  while(pos < total){
    if(total - pos < CPIO_HDR_LEN)
      return -1;
    const uchar *hdr = _svc_cpio_start + pos;
    if(memcmp(hdr, CPIO_MAGIC_NEWC, CPIO_MAGIC_LEN) != 0 &&
       memcmp(hdr, CPIO_MAGIC_CRC, CPIO_MAGIC_LEN) != 0)
      return -1;

    uint32 mode, filesize, namesize;
    if(parse_hex8(hdr + CPIO_MODE_OFFSET, &mode) < 0 ||
       parse_hex8(hdr + CPIO_FILESIZE_OFFSET, &filesize) < 0 ||
       parse_hex8(hdr + CPIO_NAMESIZE_OFFSET, &namesize) < 0)
      return -1;
    if(namesize < 1 || namesize > MAXPATH)
      return -1;

    uint64 data_off = align4_u64((uint64)CPIO_HDR_LEN + (uint64)namesize);
    if(data_off > total - pos)
      return -1;
    const char *raw_name = (const char *)(hdr + CPIO_HDR_LEN);
    if(raw_name[namesize - 1] != '\0')
      return -1;

    uint64 data_aligned = align4_u64((uint64)filesize);
    if(data_aligned > total - pos - data_off)
      return -1;

    if(strcmp(raw_name, "TRAILER!!!") == 0){
      saw_trailer = 1;
      break;
    }

    const char *norm = strip_cpio_prefix(raw_name);
    if(*norm != '\0' && (mode & CPIO_S_IFMT) == CPIO_S_IFREG){
      if(svc_archive_cnt >= SVC_MAX_ARCHIVE)
        return -1;
      svc_archive[svc_archive_cnt].name = norm;
      svc_archive[svc_archive_cnt].data = hdr + data_off;
      svc_archive[svc_archive_cnt].size = (uint64)filesize;
      svc_archive_cnt++;
    }
    pos += data_off + data_aligned;
  }

  return saw_trailer ? 0 : -1;
}

int
init_archive_has(const char *name)
{
  return svc_archive_lookup(name, 0, 0) == 0;
}

int
init_load_service(int pid, const char *name, char **sargv,
                  struct proc_exec_commit *cm_out)
{
  const uchar *img = 0;
  uint64 img_sz = 0;
  if(cm_out == 0 || sargv == 0 || svc_archive_lookup(name, &img, &img_sz) < 0)
    return -1;

  struct elfhdr elf;
  struct proghdr phs[SVC_MAX_PHDR];

  if(img_sz < sizeof(elf))
    return -1;
  memmove(&elf, img, sizeof(elf));
  if(elf.magic != ELF_MAGIC || elf.phentsize != sizeof(struct proghdr) ||
     elf.phnum == 0 || elf.phnum > SVC_MAX_PHDR)
    return -1;

  uint64 ph_bytes = (uint64)elf.phnum * sizeof(struct proghdr);
  if(elf.phoff > img_sz || ph_bytes > img_sz - elf.phoff)
    return -1;
  memmove(phs, img + elf.phoff, (int)ph_bytes);

  int has_load = 0, entry_ok = 0;
  uint64 sz = 0;
  for(int i = 0; i < elf.phnum; i++){
    struct proghdr *ph = &phs[i];
    if(ph->type != ELF_PROG_LOAD)
      continue;
    if(ph->memsz < ph->filesz || (ph->vaddr % PGSIZE) != 0 ||
       ph->vaddr < PGROUNDUP(sz))
      return -1;
    if(ph->vaddr + ph->memsz < ph->vaddr || ph->vaddr + ph->memsz > DEV_DMA_BASE)
      return -1;
    if(ph->off > img_sz || ph->filesz > img_sz - ph->off)
      return -1;
    if(ph->memsz > 0)
      sz = ph->vaddr + ph->memsz;
    has_load = 1;
    if((ph->flags & ELF_PROG_FLAG_EXEC) &&
       elf.entry >= ph->vaddr && elf.entry < ph->vaddr + ph->memsz)
      entry_ok = 1;
  }
  if(!has_load || !entry_ok)
    return -1;

  uint64 stack_guard_va = PGROUNDUP(sz);
  uint64 stack_bytes = (uint64)(USERSTACK + 1) * PGSIZE;
  if(stack_guard_va < sz ||
     stack_guard_va + stack_bytes < stack_guard_va ||
     stack_guard_va + stack_bytes > DEV_DMA_BASE)
    return -1;

  for(int i = 0; i < elf.phnum; i++){
    struct proghdr *ph = &phs[i];
    if(ph->type != ELF_PROG_LOAD || ph->memsz == 0)
      continue;
    uint32 vmf = PROC_VM_PROT_READ;
    if(ph->flags & ELF_PROG_FLAG_WRITE)
      vmf |= PROC_VM_PROT_WRITE;
    if(ph->flags & ELF_PROG_FLAG_EXEC)
      vmf |= PROC_VM_PROT_EXEC;
    if(proc_vm_alloc(pid, ph->vaddr, ph->memsz, vmf) < 0)
      return -1;
    if(ph->filesz > 0 &&
       proc_vm_write(pid, ph->vaddr, img + ph->off, ph->filesz) < 0)
      return -1;
  }

  if(proc_vm_alloc(pid, stack_guard_va, stack_bytes,
                   PROC_VM_PROT_READ | PROC_VM_PROT_WRITE | PROC_VM_MAP_GUARD) < 0)
    return -1;

  uint64 stack_top = stack_guard_va + stack_bytes;
  uint64 stack_base = stack_top - (uint64)USERSTACK * PGSIZE;
  uint64 sp = stack_top;
  uint64 uenv[1] = { 0 };
  uint64 ustack[MAXARG + 1];
  uint64 argc = 0;

  memset(svc_stack_scratch, 0, sizeof(svc_stack_scratch));
  for(; sargv[argc] != 0; argc++){
    if(argc >= MAXARG)
      return -1;
    uint64 len = (uint64)strlen(sargv[argc]) + 1;
    if(sp - stack_base < len)
      return -1;
    sp -= len;
    memmove(svc_stack_scratch + (sp - stack_base), sargv[argc], (int)len);
    ustack[argc] = sp;
  }
  ustack[argc] = 0;

  if(sp - stack_base < sizeof(uenv))
    return -1;
  sp -= sizeof(uenv);
  sp &= ~15ULL;
  if(sp < stack_base)
    return -1;
  memmove(svc_stack_scratch + (sp - stack_base), uenv, sizeof(uenv));
  uint64 envp_sp = sp;

  uint64 arg_bytes = (argc + 1) * sizeof(uint64);
  if(sp - stack_base < arg_bytes)
    return -1;
  sp -= arg_bytes;
  sp &= ~15ULL;
  if(sp < stack_base)
    return -1;
  memmove(svc_stack_scratch + (sp - stack_base), ustack, (int)arg_bytes);
  uint64 argv_sp = sp;

  if(proc_vm_write(pid, sp, svc_stack_scratch + (sp - stack_base),
                   stack_top - sp) < 0)
    return -1;

  memset(cm_out, 0, sizeof(*cm_out));
  cm_out->entry = elf.entry;
  cm_out->sp = sp;
  cm_out->argc = argc;
  cm_out->argv_sp = argv_sp;
  cm_out->envp_sp = envp_sp;
  loader_strcopy(cm_out->name, name, PM_PROC_NAME_MAX);
  return 0;
}

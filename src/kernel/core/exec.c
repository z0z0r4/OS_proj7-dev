#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "elf.h"
#include "initramfs.h"

extern struct proc *initproc;

static int loadseg_mem(pagetable_t, uint64, const struct initramfs_entry *, uint64, uint64);

// Map ELF permissions to PTE permission bits.
static uint64
flags2perm(int flags)
{
  uint64 perm = 0;
  if(flags & 0x1)
    perm |= PTE_X;
  else
    perm |= PTE_NX;
  if(flags & 0x2)
    perm |= PTE_W;
  return perm;
}

static int
mem_elf_read(const struct initramfs_entry *ent, uchar *dst, uint64 off, uint64 n)
{
  if(off > ent->size || n > ent->size - off)
    return -1;
  if(n > 0)
    memmove(dst, ent->data + off, (uint)n);
  return 0;
}

// Parse an ELF binary from the embedded read-only initramfs archive and load
// its segments into a freshly allocated user page table.
static int
load_boot_elf_image(struct proc *p, const struct initramfs_entry *ent,
                    pagetable_t *pt_out, uint64 *sz_out, uint64 *entry_out)
{
  int i, has_load = 0, entry_ok = 0;
  uint64 off, sz = 0;
  struct elfhdr elf;
  struct proghdr ph;
  pagetable_t pagetable = 0;

  if(mem_elf_read(ent, (uchar *)&elf, 0, sizeof(elf)) < 0)
    goto bad;

  if(elf.magic != ELF_MAGIC || elf.phentsize != sizeof(ph) || elf.phnum == 0)
    goto bad;

  if((pagetable = proc_pagetable(p)) == 0)
    goto bad;

  for(i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)){
    if(off > ent->size || sizeof(ph) > ent->size - off)
      goto bad;
    if(mem_elf_read(ent, (uchar *)&ph, off, sizeof(ph)) < 0)
      goto bad;
    if(ph.type != ELF_PROG_LOAD)
      continue;
    if(ph.memsz < ph.filesz)
      goto bad;
    if(ph.vaddr + ph.memsz < ph.vaddr || ph.vaddr + ph.memsz > DEV_DMA_BASE)
      goto bad;
    if(ph.off > ent->size || ph.filesz > ent->size - ph.off)
      goto bad;
    if(ph.vaddr % PGSIZE != 0 || ph.vaddr < sz)
      goto bad;
    uint64 sz1;
    if((sz1 = uvmalloc(pagetable, sz, ph.vaddr + ph.memsz, flags2perm(ph.flags))) == 0)
      goto bad;
    sz = sz1;
    if(loadseg_mem(pagetable, ph.vaddr, ent, ph.off, ph.filesz) < 0)
      goto bad;
    has_load = 1;
    if((ph.flags & 0x1) && elf.entry >= ph.vaddr &&
       elf.entry < ph.vaddr + ph.memsz)
      entry_ok = 1;
  }
  if(!has_load || !entry_ok)
    goto bad;

  *pt_out = pagetable;
  *sz_out = sz;
  *entry_out = elf.entry;
  return 0;

 bad:
  if(pagetable)
    proc_freepagetable(pagetable, sz);
  return -1;
}

// Bootstrap /boot/* binaries from the embedded initramfs archive exclusively
// for PID 1 (init) and PFLAG_SERVICE core daemons. All ordinary user exec/execve
// loading is handled entirely in user space by procd -> vfsd.
int
kexec_boot(char *path, char **argv)
{
  char *s, *last;
  uint64 argc, sz = 0, sp, ustack[MAXARG + 1], uenv[1], stackbase, entry = 0;
  pagetable_t pagetable = 0, oldpagetable;
  struct proc *p = myproc();

  if(p != initproc && (p->flags & PFLAG_SERVICE) == 0)
    return -1;
  if(strncmp(path, "/boot/", 6) != 0)
    return -1;

  struct initramfs_entry ent;
  if(initramfs_lookup(path + 6, &ent) < 0)
    return -1;
  if(load_boot_elf_image(p, &ent, &pagetable, &sz, &entry) < 0)
    return -1;

  uint64 oldsz = p->sz;
  uint64 stack_bytes = (uint64)(USERSTACK + 1) * PGSIZE;
  uint64 newsz = PGROUNDUP(sz);
  if(newsz < sz || newsz + stack_bytes < newsz || newsz + stack_bytes > DEV_DMA_BASE)
    goto bad;
  sz = newsz;
  uint64 sz1;
  if((sz1 = uvmalloc(pagetable, sz, sz + stack_bytes, PTE_W | PTE_NX)) == 0)
    goto bad;
  sz = sz1;
  uvmclear(pagetable, sz - (USERSTACK + 1) * PGSIZE);
  sp = sz;
  stackbase = sp - USERSTACK * PGSIZE;

  uenv[0] = 0;

  for(argc = 0; argv[argc]; argc++){
    if(argc >= MAXARG)
      goto bad;
    uint64 len = strlen(argv[argc]) + 1;
    if(sp - stackbase < len)
      goto bad;
    sp -= len;
    if(copyout(pagetable, sp, argv[argc], len) < 0)
      goto bad;
    ustack[argc] = sp;
  }
  ustack[argc] = 0;

  if(sp - stackbase < sizeof(uint64))
    goto bad;
  sp -= sizeof(uint64);
  sp -= sp % 16;
  if(sp < stackbase)
    goto bad;
  if(copyout(pagetable, sp, (char *)uenv, sizeof(uint64)) < 0)
    goto bad;
  uint64 envp_sp = sp;

  uint64 arg_bytes = (argc + 1) * sizeof(uint64);
  if(sp - stackbase < arg_bytes)
    goto bad;
  sp -= arg_bytes;
  sp -= sp % 16;
  if(sp < stackbase)
    goto bad;
  if(copyout(pagetable, sp, (char *)ustack, arg_bytes) < 0)
    goto bad;
  uint64 argv_sp = sp;

  p->trapframe->a1 = argv_sp;
  p->trapframe->a2 = envp_sp;

  for(last = s = path; *s; s++)
    if(*s == '/')
      last = s + 1;
  acquire(&p->lock);
  safestrcpy(p->name, last, sizeof(p->name));
  release(&p->lock);

  ipc_proc_clear_image(p);

  acquire(&p->mm_lock);
  oldpagetable = p->pagetable;
  p->pagetable = pagetable;
  p->sz = sz;
  p->mm_gen = uvm_alloc_mm_gen();
  uvm_invalidate_proc_slot(p);
  release(&p->mm_lock);
#ifdef ARCH_LOONGARCH
  p->trapframe->era = entry;
#else
  p->trapframe->epc = entry;
#endif
  p->trapframe->sp = sp;
  pmem_cleanup(p, oldpagetable);
  devmap_cleanup(p, oldpagetable);
  proc_freepagetable(oldpagetable, oldsz);

  return argc;

 bad:
  if(pagetable)
    proc_freepagetable(pagetable, sz);
  return -1;
}

static int
loadseg_mem(pagetable_t pagetable, uint64 va,
            const struct initramfs_entry *ent, uint64 offset, uint64 sz)
{
  uint64 i, n, pa;

  for(i = 0; i < sz; i += PGSIZE){
    pa = walkaddr(pagetable, va + i);
    if(pa == 0)
      panic("loadseg_mem: address should exist");
    n = (sz - i < PGSIZE) ? (sz - i) : PGSIZE;
#ifdef ARCH_LOONGARCH
    pa |= DMWIN_MASK;
#endif
    if(mem_elf_read(ent, (uchar *)pa, offset + i, n) < 0)
      return -1;
  }
  return 0;
}

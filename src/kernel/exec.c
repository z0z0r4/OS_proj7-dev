#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "elf.h"
#include "initramfs.h"
#include "abi/exec_abi.h"

extern struct proc *initproc;

static struct {
  struct spinlock lock;
  struct ipc_endpoint *ep;
  uint64 ep_gen;
  uint64 badge;
  int owner_pid;
} exec_loader;

void
execinit(void)
{
  initlock(&exec_loader.lock, "exec_loader");
  exec_loader.ep = 0;
  exec_loader.ep_gen = 0;
  exec_loader.badge = 0;
  exec_loader.owner_pid = 0;
}

int
exec_bind(int cap)
{
  struct proc *p = myproc();
  if(cap < 0)
    return -1;
  if(!(p->flags & PFLAG_SERVICE) && p != initproc)
    return -1;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 badge = 0;
  if(ipc_cap_resolve(p, cap, CAP_W, &ep, &ep_gen, &badge) != EIPC_OK)
    return -1;
  if(ipc_ep_retain_send(ep, ep_gen) != EIPC_OK)
    return -1;

  struct ipc_endpoint *old_ep = 0;
  acquire(&exec_loader.lock);
  old_ep = exec_loader.ep;
  exec_loader.ep = ep;
  exec_loader.ep_gen = ep_gen;
  exec_loader.badge = badge;
  exec_loader.owner_pid = p->pid;
  release(&exec_loader.lock);

  if(old_ep != 0)
    ipc_ep_release_send(old_ep);
  return 0;
}

void
exec_unbind_pid(int pid)
{
  struct ipc_endpoint *old_ep = 0;
  acquire(&exec_loader.lock);
  if(exec_loader.ep != 0 && exec_loader.owner_pid == pid){
    old_ep = exec_loader.ep;
    exec_loader.ep = 0;
    exec_loader.ep_gen = 0;
    exec_loader.badge = 0;
    exec_loader.owner_pid = 0;
  }
  release(&exec_loader.lock);

  if(old_ep != 0)
    ipc_ep_release_send(old_ep);
}

struct elf_source {
  int (*read_at)(void *ctx, uchar *dst, uint64 off, uint64 n);
  void *ctx;
};

static int loadseg(pagetable_t, uint64, struct elf_source *, uint64, uint64);

// map ELF permissions to PTE permission bits.
uint64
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
mem_elf_read(void *ctx, uchar *dst, uint64 off, uint64 n)
{
  const struct initramfs_entry *ent = (const struct initramfs_entry *)ctx;
  if(off > ent->size || n > ent->size - off)
    return -1;
  if(n > 0)
    memmove(dst, ent->data + off, (uint)n);
  return 0;
}

static int
vfs_elf_read(void *ctx, uchar *dst, uint64 off, uint64 n)
{
  struct vnode *vp = (struct vnode *)ctx;
  if(off > 0xffffffffULL || n > 0xffffffffULL || off + n < off)
    return -1;
  if(vfs_read(vp, 0, (uint64)dst, (uint)off, (uint)n) != (int)n)
    return -1;
  return 0;
}

// Parse an ELF binary from an abstract byte source and load its segments
// into a freshly allocated user page table.
static int
load_elf_image(struct proc *p, struct elf_source *src,
               pagetable_t *pt_out, uint64 *sz_out, uint64 *entry_out)
{
  int i, has_load = 0, entry_ok = 0;
  uint64 off, sz = 0;
  struct elfhdr elf;
  struct proghdr ph;
  pagetable_t pagetable = 0;

  if(src->read_at(src->ctx, (uchar *)&elf, 0, sizeof(elf)) < 0)
    goto bad;

  if(elf.magic != ELF_MAGIC || elf.phentsize != sizeof(ph) || elf.phnum == 0)
    goto bad;

  if((pagetable = proc_pagetable(p)) == 0)
    goto bad;

  for(i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)){
    if(off > 0xffffffffULL || off + sizeof(ph) < off)
      goto bad;
    if(src->read_at(src->ctx, (uchar *)&ph, off, sizeof(ph)) < 0)
      goto bad;
    if(ph.type != ELF_PROG_LOAD)
      continue;
    if(ph.memsz < ph.filesz)
      goto bad;
    if(ph.vaddr + ph.memsz < ph.vaddr || ph.vaddr + ph.memsz >= TRAPFRAME)
      goto bad;
    if(ph.off > 0xffffffffULL || ph.off + ph.filesz < ph.off ||
       ph.off + ph.filesz > 0xffffffffULL)
      goto bad;
    if(ph.vaddr % PGSIZE != 0 || ph.vaddr < sz)
      goto bad;
    uint64 sz1;
    if((sz1 = uvmalloc(pagetable, sz, ph.vaddr + ph.memsz, flags2perm(ph.flags))) == 0)
      goto bad;
    sz = sz1;
    if(loadseg(pagetable, ph.vaddr, src, ph.off, ph.filesz) < 0)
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

static int
exec_load_from_vfs(struct proc *p, char *path,
                   pagetable_t *pt_out, uint64 *sz_out, uint64 *entry_out)
{
  struct vnode *vp;
  struct elf_source src;
  int rc;

  vp = vfs_namei(path);
  if(vp == 0 && path[0] != '/'){
    // Bare command names (no '/') fall back to the root directory,
    // so programs installed in "/" work from any working directory.
    int i, slash = 0;
    char rootpath[MAXPATH];

    for(i = 0; path[i]; i++)
      if(path[i] == '/')
        slash = 1;
    if(!slash && strlen(path) + 2 <= sizeof(rootpath)){
      rootpath[0] = '/';
      safestrcpy(rootpath + 1, path, sizeof(rootpath) - 1);
      vp = vfs_namei(rootpath);
    }
  }
  if(vp == 0)
    return -1;

  src.read_at = vfs_elf_read;
  src.ctx = vp;
  rc = load_elf_image(p, &src, pt_out, sz_out, entry_out);
  vput(vp);
  return rc;
}

static int
exec_load_from_initramfs(struct proc *p, char *path,
                         pagetable_t *pt_out, uint64 *sz_out, uint64 *entry_out)
{
  struct initramfs_entry ent;
  struct elf_source src;

  if(initramfs_lookup(path, &ent) < 0)
    return -1;
  src.read_at = mem_elf_read;
  src.ctx = &ent;
  return load_elf_image(p, &src, pt_out, sz_out, entry_out);
}

//
// the implementation of the exec() system call
//
int
kexec(char *path, char **argv)
{
  char *s, *last;
  uint64 argc, sz = 0, sp, ustack[MAXARG], stackbase, entry = 0;
  pagetable_t pagetable = 0, oldpagetable;
  struct proc *p = myproc();

  if(strncmp(path, "/boot/", 6) == 0){
    char *initramfs_path = path + 6;
    if (exec_load_from_initramfs(p, initramfs_path, &pagetable, &sz, &entry) < 0)
      return -1;
  } else {
    if(exec_load_from_vfs(p, path, &pagetable, &sz, &entry) < 0)
      return -1;
  }

  p = myproc();
  uint64 oldsz = p->sz;

  // Allocate some pages at the next page boundary.
  // Make the first inaccessible as a stack guard.
  // Use the rest as the user stack.
  uint64 stack_bytes = (uint64)(USERSTACK + 1) * PGSIZE;
  uint64 newsz = PGROUNDUP(sz);
  if(newsz < sz || newsz + stack_bytes < newsz || newsz + stack_bytes >= DEV_DMA_BASE)
    goto bad;
  sz = newsz;
  uint64 sz1;
  if((sz1 = uvmalloc(pagetable, sz, sz + stack_bytes, PTE_W | PTE_NX)) == 0)
    goto bad;
  sz = sz1;
  uvmclear(pagetable, sz-(USERSTACK+1)*PGSIZE);
  sp = sz;
  stackbase = sp - USERSTACK*PGSIZE;

  // Copy argument strings into new stack, remember their
  // addresses in ustack[].
  for(argc = 0; argv[argc]; argc++) {
    if(argc >= MAXARG)
      goto bad;
    sp -= strlen(argv[argc]) + 1;
    sp -= sp % 16; // riscv sp must be 16-byte aligned
    if(sp < stackbase)
      goto bad;
    if(copyout(pagetable, sp, argv[argc], strlen(argv[argc]) + 1) < 0)
      goto bad;
    ustack[argc] = sp;
  }
  ustack[argc] = 0;

  // push a copy of ustack[], the array of argv[] pointers.
  sp -= (argc+1) * sizeof(uint64);
  sp -= sp % 16;
  if(sp < stackbase)
    goto bad;
  if(copyout(pagetable, sp, (char *)ustack, (argc+1)*sizeof(uint64)) < 0)
    goto bad;

  // a0 and a1 contain arguments to user main(argc, argv)
  // argc is returned via the system call return
  // value, which goes in a0.
  p->trapframe->a1 = sp;

  // Save program name for debugging.
  for(last=s=path; *s; s++)
    if(*s == '/')
      last = s+1;
  safestrcpy(p->name, last, sizeof(p->name));

  // Commit to the user image.
  oldpagetable = p->pagetable;
  p->pagetable = pagetable;
  p->sz = sz;
#ifdef ARCH_LOONGARCH
  p->trapframe->era = entry;  // initial program counter = main
#else
  p->trapframe->epc = entry;  // initial program counter = main
#endif
  p->trapframe->sp = sp; // initial stack pointer
  pmem_cleanup(p, oldpagetable);
  devmap_cleanup(p, oldpagetable);
  proc_freepagetable(oldpagetable, oldsz);

  return argc; // this ends up in a0, the first argument to main(argc, argv)

 bad:
  if(pagetable)
    proc_freepagetable(pagetable, sz);
  return -1;
}

// Load an ELF program segment into pagetable at virtual address va.
// va must be page-aligned
// and the pages from va to va+sz must already be mapped.
// Returns 0 on success, -1 on failure.
static int
loadseg(pagetable_t pagetable, uint64 va, struct elf_source *src, uint64 offset, uint64 sz)
{
  uint64 i, n;
  uint64 pa;

  for(i = 0; i < sz; i += PGSIZE){
    pa = walkaddr(pagetable, va + i);
    if(pa == 0)
      panic("loadseg: address should exist");
    if(sz - i < PGSIZE)
      n = sz - i;
    else
      n = PGSIZE;
#ifdef ARCH_LOONGARCH
    pa |= DMWIN_MASK;
#endif
    if(src->read_at(src->ctx, (uchar *)pa, offset + i, n) < 0)
      return -1;
  }

  return 0;
}

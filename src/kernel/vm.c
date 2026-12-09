#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers (also required by early_uart after kvminithart)
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio registers (used for deterministic DMA quiesce on pmem teardown)
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // CLINT for inter-hart IPI delivery
  kvmmap(kpgtbl, CLINT, CLINT, 0x10000, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, uint64 perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if(va >= DEV_MMIO_BASE)
    return 0;

  pte = walk(pagetable, va, 0);
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  if((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, uint64 perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for(a = va; a < va + npages*PGSIZE; a += PGSIZE){
    if((pte = walk(pagetable, a, 0)) == 0) // leaf page table entry allocated?
      continue;   
    if((*pte & PTE_V) == 0)  // has physical page been allocated?
      continue;
    uint64 pa = PTE2PA(*pte);
    *pte = 0;
    sfence_vma_va(a);
    if(do_free)
      kfree((void*)pa);
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, uint64 xperm)
{
  char *mem;
  uint64 a;

  if(newsz >= DEV_DMA_BASE)
    return 0;
  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for(a = oldsz; a < newsz; a += PGSIZE){
    mem = kalloc();
    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if(mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    uint64 npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint64 flags;
  int flushed = 0;

  for(i = 0; i < sz; i += PGSIZE){
    if((pte = walk(old, i, 0)) == 0)
      continue;   // page table entry hasn't been allocated
    if((*pte & PTE_V) == 0)
      continue;   // physical page hasn't been allocated
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if(flags & PTE_W){
      flags = (flags & ~PTE_W) | PTE_COW;
      *pte = PA2PTE(pa) | flags;
      flushed = 1;
    }
    if(mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;
    kref_inc((void*)pa);
  }
  if(flushed)
    sfence_vma();
  return 0;

 err:
  if(flushed)
    sfence_vma();
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

uint64
cow_alloc(pagetable_t pagetable, uint64 va)
{
  if(va >= DEV_MMIO_BASE)
    return 0;
  va = PGROUNDDOWN(va);

  pte_t *pte = walk(pagetable, va, 0);
  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 || (*pte & PTE_COW) == 0)
    return 0;

  uint64 pa = PTE2PA(*pte);
  if(kref_get((void*)pa) == 1){
    *pte = (*pte | PTE_W) & ~PTE_COW;
    sfence_vma_va(va);
    return pa;
  }

  char *mem = kalloc();
  if(mem == 0)
    return 0;
  memmove(mem, (char*)pa, PGSIZE);

  uint64 flags = (PTE_FLAGS(*pte) | PTE_W) & ~PTE_COW;
  *pte = PA2PTE(mem) | flags;
  sfence_vma_va(va);
  kfree((void*)pa);
  return (uint64)mem;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;

    pte = walk(pagetable, va0, 0);
    if(pte == 0 || (*pte & PTE_V) == 0){
      if(vmfault(pagetable, va0, 0) == 0)
        return -1;
      pte = walk(pagetable, va0, 0);
    } else if((*pte & PTE_COW) && (*pte & PTE_W) == 0){
      if(cow_alloc(pagetable, va0) == 0)
        return -1;
      pte = walk(pagetable, va0, 0);
    }

    // forbid copyout over read-only user text pages.
    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 || (*pte & PTE_W) == 0)
      return -1;

    pa0 = PTE2PA(*pte);
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 1)) == 0)
        return -1;
    }
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *) (pa0 + (srcva - va0));
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}

// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
uint64
vmfault_proc(struct proc *p, uint64 va, int read)
{
  uint64 mem;

  (void)read;
  if(p == 0 || va >= MAXVA || va >= p->sz)
    return 0;
  va = PGROUNDDOWN(va);
  if(ismapped(p->pagetable, va))
    return 0;
  mem = (uint64)kalloc();
  if(mem == 0)
    return 0;
  memset((void *)mem, 0, PGSIZE);
  if(mappages(p->pagetable, va, PGSIZE, mem, PTE_W|PTE_U|PTE_R) != 0){
    kfree((void *)mem);
    return 0;
  }
  return mem;
}

uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  struct proc *p = myproc();
  if(p == 0 || p->pagetable != pagetable)
    return 0;
  return vmfault_proc(p, va, read);
}

static char *
uvm_resolve_kva(struct proc *p, uint64 va, int write)
{
  uint64 va0 = PGROUNDDOWN(va);
  if(p == 0 || va0 >= DEV_MMIO_BASE)
    return 0;

  pte_t *pte = walk(p->pagetable, va0, 0);
  if(pte == 0 || (*pte & PTE_V) == 0){
    if(vmfault_proc(p, va0, !write) == 0)
      return 0;
    pte = walk(p->pagetable, va0, 0);
  } else if(write && (*pte & PTE_COW) && (*pte & PTE_W) == 0){
    if(cow_alloc(p->pagetable, va0) == 0)
      return 0;
    pte = walk(p->pagetable, va0, 0);
  }

  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
    return 0;
  if(write){
    if((*pte & PTE_W) == 0)
      return 0;
  } else {
    if((*pte & PTE_R) == 0)
      return 0;
  }

  return (char *)(PTE2PA(*pte) + (va - va0));
}

int
uvm_copy_between(struct proc *dst_p, uint64 dst_va,
                 struct proc *src_p, uint64 src_va, uint64 len)
{
  if(len == 0)
    return 0;
  if(dst_p == 0 || src_p == 0)
    return -1;
  if(dst_va >= MAXVA || len > MAXVA - dst_va)
    return -1;
  if(src_va >= MAXVA || len > MAXVA - src_va)
    return -1;

  struct proc *self = myproc();
  struct proc *peer = (dst_p == self) ? src_p : dst_p;

  while(len > 0){
    if(peer != self && killed(peer))
      return -2;

    char *dst_kva = uvm_resolve_kva(dst_p, dst_va, 1);
    if(dst_kva == 0)
      return -1;
    char *src_kva = uvm_resolve_kva(src_p, src_va, 0);
    if(src_kva == 0)
      return -1;

    uint64 dst_rem = PGSIZE - (dst_va & (PGSIZE - 1));
    uint64 src_rem = PGSIZE - (src_va & (PGSIZE - 1));
    uint64 n = len;
    if(n > dst_rem)
      n = dst_rem;
    if(n > src_rem)
      n = src_rem;

    memmove(dst_kva, src_kva, n);
    len -= n;
    dst_va += n;
    src_va += n;
  }
  return 0;
}

int
uvm_copy_kbuf(struct proc *p, uint64 uva, char *kbuf, uint64 len, int to_user)
{
  if(len == 0)
    return 0;
  if(p == 0 || kbuf == 0)
    return -1;
  if(uva >= MAXVA || len > MAXVA - uva)
    return -1;

  while(len > 0){
    char *u_kva = uvm_resolve_kva(p, uva, to_user);
    if(u_kva == 0)
      return -1;

    uint64 rem = PGSIZE - (uva & (PGSIZE - 1));
    uint64 n = (len < rem) ? len : rem;

    if(to_user)
      memmove(u_kva, kbuf, n);
    else
      memmove(kbuf, u_kva, n);

    len -= n;
    uva += n;
    kbuf += n;
  }
  return 0;
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V){
    return 1;
  }
  return 0;
}

int
uvmmap_dev(pagetable_t pagetable, uint64 va, uint64 pa, uint64 size)
{
  if((va % PGSIZE) != 0 || (pa % PGSIZE) != 0 || (size % PGSIZE) != 0 || size == 0)
    return -1;
  if(va < DEV_MMIO_BASE || va + size < va || va + size > DEV_MMIO_TOP)
    return -1;

  for(uint64 off = 0; off < size; off += PGSIZE){
    if(mappages(pagetable, va + off, PGSIZE, pa + off, PTE_R | PTE_W | PTE_U) != 0){
      if(off > 0)
        uvmunmap(pagetable, va, off / PGSIZE, 0);
      return -1;
    }
    sfence_vma_va(va + off);
  }
  return 0;
}

// Map one pinned physical RAM page for user-space DMA in [DEV_DMA_BASE, DEV_DMA_TOP).
// Coherent normal memory, user R/W, non-executable, non-COW.
int
uvmmap_dma_page(pagetable_t pagetable, uint64 va, uint64 pa)
{
  if((va % PGSIZE) != 0 || (pa % PGSIZE) != 0)
    return -1;
  if(va < DEV_DMA_BASE || va + PGSIZE < va || va + PGSIZE > DEV_DMA_TOP)
    return -1;

  if(mappages(pagetable, va, PGSIZE, pa, PTE_R | PTE_W | PTE_U) != 0)
    return -1;
  sfence_vma_va(va);
  return 0;
}

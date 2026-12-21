// SPDX-License-Identifier: BSD-2-Clause
//
// Architecture-independent user virtual memory, COW, and user/kernel copy
// routines shared by RISC-V Sv39 and LoongArch64 4-level page tables.
//

#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

// Look up a user virtual address below DEV_MMIO_BASE and return its physical
// address, or 0 if not mapped or not user-accessible.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  if(va >= DEV_MMIO_BASE)
    return 0;

  pte = walk(pagetable, va, 0);
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  if((*pte & PTE_U) == 0)
    return 0;
  return PTE2PA(*pte);
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  if(va >= MAXVA)
    return 0;
  pte_t *pte = walk(pagetable, va, 0);
  return pte != 0 && (*pte & PTE_V) != 0;
}

// Create an empty user page table; returns 0 if out of memory.
pagetable_t
uvmcreate(void)
{
  pagetable_t pagetable = (pagetable_t)kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Advance past the largest unallocated page-table subtree containing va.
static uint64
uvm_skip_unmapped(pagetable_t pagetable, uint64 va)
{
  for(int level = VM_PT_TOP_LEVEL; level > 0; level--){
    pte_t pte = pagetable[PX(level, va)];
    if((pte & PTE_V) == 0){
      uint64 span = 1ULL << PXSHIFT(level);
      return (va & ~(span - 1)) + span;
    }
    pagetable = (pagetable_t)VM_PA2KVA(PTE2PA(pte));
  }
  return va + PGSIZE;
}

// Remove npages of mappings starting from page-aligned va.
// Optionally free the underlying physical RAM pages.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a, end;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  end = va + npages * PGSIZE;
  for(a = va; a < end; ){
    if((pte = walk(pagetable, a, 0)) == 0){
      a = uvm_skip_unmapped(pagetable, a);
      continue;
    }
    if((*pte & PTE_V) != 0){
      uint64 pa = PTE2PA(*pte);
      *pte = 0;
      hal_tlb_flush_va(a);
      if(do_free)
        kfree((void *)VM_PA2KVA(pa));
    }
    a += PGSIZE;
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to newsz.
// Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, uint64 xperm)
{
  char *mem;
  uint64 a;

  if(newsz > DEV_DMA_BASE)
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
    if(mappages(pagetable, a, PGSIZE, (uint64)mem, VM_USER_PERM(xperm)) != 0){
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring process size from oldsz down to newsz.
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

// Free user memory pages, then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

// Share a parent's user mappings into a child page table using COW.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i, flags;
  int flushed = 0;

  for(i = 0; i < sz; ){
    if((pte = walk(old, i, 0)) == 0){
      i = uvm_skip_unmapped(old, i);
      continue;
    }
    if((*pte & PTE_V) == 0){
      i += PGSIZE;
      continue;
    }
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if(flags & PTE_W){
      flags = (flags & ~VM_PTE_WRITE_BITS) | PTE_COW;
      *pte = PA2PTE(pa) | flags;
      flushed = 1;
    }
    if(mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;
    kref_inc((void *)VM_PA2KVA(pa));
    i += PGSIZE;
  }
  if(flushed)
    hal_tlb_flush_all();
  return 0;

 err:
  if(flushed)
    hal_tlb_flush_all();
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
  void *kva = (void *)VM_PA2KVA(pa);
  if(kref_get(kva) == 1){
    *pte = (*pte | VM_PTE_WRITE_BITS) & ~PTE_COW;
    hal_tlb_flush_va(va);
    return (uint64)kva;
  }

  char *mem = kalloc();
  if(mem == 0)
    return 0;
  memmove(mem, kva, PGSIZE);

  uint64 flags = (PTE_FLAGS(*pte) | VM_PTE_WRITE_BITS) & ~PTE_COW;
  *pte = PA2PTE(mem) | flags;
  hal_tlb_flush_va(va);
  kfree(kva);
  return (uint64)mem;
}

// Mark a PTE invalid for user access (used by exec for the stack guard page).
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Allocate and map a zeroed page for a lazy sbrk() address.
// Returns the physical address on success, or 0 on error.
uint64
vmfault_proc(struct proc *p, uint64 va, int read)
{
  char *mem;

  (void)read;
  if(p == 0 || va >= DEV_MMIO_BASE || va >= p->sz)
    return 0;
  va = PGROUNDDOWN(va);
  if(ismapped(p->pagetable, va))
    return 0;
  mem = kalloc();
  if(mem == 0)
    return 0;
  memset(mem, 0, PGSIZE);
  if(mappages(p->pagetable, va, PGSIZE, (uint64)mem, VM_LAZY_PERM) != 0){
    kfree(mem);
    return 0;
  }
  if(p == myproc())
    hal_tlb_flush_va(va);
  return VM_KVA2PA(mem);
}

uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  struct proc *p = myproc();
  if(p == 0 || p->pagetable != pagetable)
    return 0;
  return vmfault_proc(p, va, read);
}

// Copy from kernel to user. Returns 0 on success, -1 on error.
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

    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 || !VM_PTE_IS_WRITABLE(*pte))
      return -1;

    pa0 = PTE2PA(*pte);
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)VM_PA2KVA(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel. Returns 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0){
      if((pa0 = vmfault(pagetable, va0, 1)) == 0)
        return -1;
    }
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)VM_PA2KVA(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Returns 0 on success, -1 on error.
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
    if(pa0 == 0){
      if((pa0 = vmfault(pagetable, va0, 1)) == 0)
        return -1;
    }
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *)VM_PA2KVA(pa0 + (srcva - va0));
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
  return got_null ? 0 : -1;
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
    if(!VM_PTE_IS_WRITABLE(*pte))
      return 0;
  } else {
    if(!VM_PTE_IS_READABLE(*pte))
      return 0;
  }

  return (char *)VM_PA2KVA(PTE2PA(*pte) + (va - va0));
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
uvmmap_dev(pagetable_t pagetable, uint64 va, uint64 pa, uint64 size)
{
  if((va % PGSIZE) != 0 || (pa % PGSIZE) != 0 || (size % PGSIZE) != 0 || size == 0)
    return -1;
  if(va < DEV_MMIO_BASE || va + size < va || va + size > DEV_MMIO_TOP)
    return -1;

  for(uint64 off = 0; off < size; off += PGSIZE){
    if(mappages(pagetable, va + off, PGSIZE, pa + off, VM_DEV_PERM) != 0){
      if(off > 0)
        uvmunmap(pagetable, va, off / PGSIZE, 0);
      return -1;
    }
    hal_tlb_flush_va(va + off);
  }
  return 0;
}

// Map one pinned physical RAM page for user-space DMA in [DEV_DMA_BASE, DEV_DMA_TOP).
// Coherent cached normal memory, user R/W, non-executable, non-COW.
int
uvmmap_dma_page(pagetable_t pagetable, uint64 va, uint64 pa)
{
  if((va % PGSIZE) != 0 || (pa % PGSIZE) != 0)
    return -1;
  if(!VM_DMA_PA_VALID(pa))
    return -1;
  if(va < DEV_DMA_BASE || va + PGSIZE < va || va + PGSIZE > DEV_DMA_TOP)
    return -1;

  if(mappages(pagetable, va, PGSIZE, pa, VM_DMA_PERM) != 0)
    return -1;
  hal_tlb_flush_va(va);
  return 0;
}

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

#define TLB_ALL_CPUS ((NCPU >= 32) ? 0xffffffffU : ((1U << NCPU) - 1U))

// Per-slot ASID TLB lazy synchronization state (slot s -> ASID s + 1).
// Keyed by monotonic 64-bit proc::mm_gen so LIFO kalloc() root-page reuse can
// never suffer ABA collisions and teardown invalidates slots in O(1).
static uint64 next_mm_gen;
static uint64 tlb_slot_gen[NPROC];
static uint32 tlb_stale_cpus[NPROC];
static uint32 icache_synced_cpus[NPROC];

uint64
uvm_alloc_mm_gen(void)
{
  uint64 g = __atomic_add_fetch(&next_mm_gen, 1ULL, __ATOMIC_RELAXED);
  if(g == 0)
    g = __atomic_add_fetch(&next_mm_gen, 1ULL, __ATOMIC_RELAXED);
  return g;
}

void
uvm_invalidate_proc_slot(struct proc *p)
{
  if(p == 0)
    return;
  int slot = p->slot;
  if(slot < 0 || slot >= NPROC)
    return;
  __atomic_store_n(&tlb_slot_gen[slot], 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&tlb_stale_cpus[slot], TLB_ALL_CPUS, __ATOMIC_RELEASE);
  __atomic_store_n(&icache_synced_cpus[slot], 0U, __ATOMIC_RELEASE);
}

void
uvm_notify_exec_map(pagetable_t pagetable)
{
  push_off();
  struct proc *cur = cpus[cpuid()].proc;
  if(cur != 0 && cur->pagetable == pagetable){
    int slot = (int)(cur - proc);
    if(slot >= 0 && slot < NPROC)
      __atomic_store_n(&icache_synced_cpus[slot], 0U, __ATOMIC_RELEASE);
  }
  pop_off();
}

uint32
uvm_prepare_user_asid(struct proc *p)
{
  if(p == 0 || p->pagetable == 0 || p->mm_gen == 0)
    return 0;
  int slot = p->slot;
  if(slot < 0 || slot >= NPROC)
    return 0;

  uint32 bit = 1U << cpuid();
  uint32 asid = (uint32)(slot + 1);
  uint64 gen = p->mm_gen;

  if(__atomic_load_n(&tlb_slot_gen[slot], __ATOMIC_ACQUIRE) != gen){
    __atomic_store_n(&tlb_slot_gen[slot], gen, __ATOMIC_RELEASE);
    __atomic_store_n(&tlb_stale_cpus[slot], TLB_ALL_CPUS & ~bit, __ATOMIC_RELEASE);
    __atomic_store_n(&icache_synced_cpus[slot], bit, __ATOMIC_RELEASE);
    icache_fence();
    if(hal_asid_enabled()){
      hal_tlb_flush_asid(asid);
      return asid;
    }
    return 0;
  }

  if((__atomic_load_n(&icache_synced_cpus[slot], __ATOMIC_ACQUIRE) & bit) == 0){
    __atomic_fetch_or(&icache_synced_cpus[slot], bit, __ATOMIC_ACQ_REL);
    icache_fence();
  }

  if(!hal_asid_enabled())
    return 0;

  if(__atomic_load_n(&tlb_stale_cpus[slot], __ATOMIC_ACQUIRE) & bit){
    __atomic_fetch_and(&tlb_stale_cpus[slot], ~bit, __ATOMIC_ACQ_REL);
    hal_tlb_flush_asid(asid);
  }
  return asid;
}

void
uvm_tlb_flush_local_proc(struct proc *p, uint64 va)
{
  if(p == 0)
    return;
  push_off();
  struct proc *cur = cpus[cpuid()].proc;
  if(cur == p){
    if(hal_asid_enabled())
      hal_tlb_flush_va_asid(va, (uint32)(p->slot + 1));
    else
      hal_tlb_flush_va(va);
  }
  pop_off();
}

void
uvm_tlb_flush_local_all_proc(struct proc *p)
{
  if(p == 0)
    return;
  push_off();
  struct proc *cur = cpus[cpuid()].proc;
  if(cur == p){
    if(hal_asid_enabled())
      hal_tlb_flush_asid((uint32)(p->slot + 1));
    else
      hal_tlb_flush_all();
  }
  pop_off();
}

static void
uvm_tlb_invalidate_page_proc(struct proc *p, uint64 va)
{
  if(p == 0)
    return;
  if(!hal_asid_enabled()){
    uvm_tlb_flush_local_proc(p, va);
    return;
  }
  int slot = p->slot;
  if(slot < 0 || slot >= NPROC)
    return;

  push_off();
  int cpu = cpuid();
  struct proc *cur = cpus[cpu].proc;
  if(cur == p){
    if(__atomic_load_n(&tlb_slot_gen[slot], __ATOMIC_ACQUIRE) == p->mm_gen){
      hal_tlb_flush_va_asid(va, (uint32)(slot + 1));
      __atomic_fetch_or(&tlb_stale_cpus[slot], TLB_ALL_CPUS & ~(1U << cpu), __ATOMIC_ACQ_REL);
    }
    pop_off();
    return;
  }
  pop_off();
  __atomic_store_n(&tlb_stale_cpus[slot], TLB_ALL_CPUS, __ATOMIC_RELEASE);
}

static void
uvm_tlb_invalidate_all_proc(struct proc *p)
{
  if(p == 0)
    return;
  if(!hal_asid_enabled()){
    push_off();
    if(cpus[cpuid()].proc == p)
      hal_tlb_flush_all();
    pop_off();
    return;
  }
  int slot = p->slot;
  if(slot < 0 || slot >= NPROC)
    return;
  __atomic_store_n(&tlb_stale_cpus[slot], TLB_ALL_CPUS, __ATOMIC_RELEASE);
}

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

// Return pointer to the 512-entry L0 leaf page table covering va,
// allocating intermediate directories when alloc != 0.
static pte_t *
uvm_walk_l0(pagetable_t pagetable, uint64 va, int alloc)
{
  if(va >= MAXVA)
    panic("uvm_walk_l0");

  for(int level = VM_PT_TOP_LEVEL; level > 0; level--){
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V){
      pagetable = (pagetable_t)VM_PA2KVA(PTE2PA(*pte));
    } else {
      if(!alloc || (pagetable = (pagetable_t)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      __atomic_store_n(pte, PA2PTE(pagetable) | PTE_V, __ATOMIC_RELEASE);
    }
  }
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

// Remove npages of mappings starting from page-aligned va (L0 leaf-batched).
// Optionally free the underlying physical RAM pages.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  uint64 end = va + npages * PGSIZE;
  uint64 unmapped = 0, last_va = 0;

  for(uint64 a = va; a < end; ){
    pte_t *l0 = uvm_walk_l0(pagetable, a, 0);
    if(l0 == 0){
      a = uvm_skip_unmapped(pagetable, a);
      continue;
    }
    for(uint idx = PX(0, a); idx < 512 && a < end; idx++, a += PGSIZE){
      pte_t pte = l0[idx];
      if((pte & PTE_V) != 0){
        uint64 pa = PTE2PA(pte);
        l0[idx] = 0;
        last_va = a;
        unmapped++;
        if(do_free)
          kfree((void *)VM_PA2KVA(pa));
      }
    }
  }

  if(unmapped > 0){
    push_off();
    struct proc *cur = cpus[cpuid()].proc;
    int is_cur = (cur != 0 && cur->pagetable == pagetable);
    pop_off();
    if(is_cur){
      if(unmapped == 1)
        uvm_tlb_invalidate_page_proc(cur, last_va);
      else
        uvm_tlb_invalidate_all_proc(cur);
    }
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to newsz
// using L0 512-entry leaf batching. Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, uint64 xperm)
{
  if(newsz > DEV_DMA_BASE)
    return 0;
  if(newsz < oldsz)
    return oldsz;

  uint64 start_a = PGROUNDUP(oldsz);
  uint64 perm = VM_USER_PERM(xperm);

  for(uint64 a = start_a; a < newsz; ){
    pte_t *l0 = uvm_walk_l0(pagetable, a, 1);
    if(l0 == 0){
      uvmdealloc(pagetable, a, start_a);
      return 0;
    }
    for(uint idx = PX(0, a); idx < 512 && a < newsz; idx++, a += PGSIZE){
      if(l0[idx] & PTE_V)
        panic("uvmalloc: remap");
      char *mem = (char *)kalloc();
      if(mem == 0){
        uvmdealloc(pagetable, a, start_a);
        return 0;
      }
      memset(mem, 0, PGSIZE);
      l0[idx] = PA2PTE(mem) | perm | PTE_V;
    }
  }

  if(start_a < newsz){
    if(VM_PTE_IS_EXEC(perm))
      uvm_notify_exec_map(pagetable);
    push_off();
    struct proc *cur = cpus[cpuid()].proc;
    if(cur != 0 && cur->pagetable == pagetable)
      hal_tlb_notify_alloc(cur, start_a, newsz);
    pop_off();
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

// Share a parent's user mappings into a child page table using COW
// with L0 512-entry leaf batching.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  uint64 i = 0;
  int flushed = 0;

  while(i < sz){
    pte_t *old_l0 = uvm_walk_l0(old, i, 0);
    if(old_l0 == 0){
      i = uvm_skip_unmapped(old, i);
      continue;
    }
    pte_t *new_l0 = 0;
    for(uint idx = PX(0, i); idx < 512 && i < sz; idx++, i += PGSIZE){
      pte_t pte = old_l0[idx];
      if((pte & PTE_V) == 0)
        continue;
      if(new_l0 == 0){
        new_l0 = uvm_walk_l0(new, i, 1);
        if(new_l0 == 0)
          goto err;
      }
      uint64 pa = PTE2PA(pte);
      uint64 flags = PTE_FLAGS(pte);
      if(flags & PTE_W){
        flags = (flags & ~VM_PTE_WRITE_BITS) | PTE_COW;
        old_l0[idx] = PA2PTE(pa) | flags;
        flushed = 1;
      }
      if(new_l0[idx] & PTE_V)
        panic("uvmcopy: remap");
      new_l0[idx] = PA2PTE(pa) | flags | PTE_V;
      kref_inc((void *)VM_PA2KVA(pa));
    }
  }
  if(flushed){
    struct proc *cur = myproc();
    if(cur != 0 && cur->pagetable == old)
      uvm_tlb_invalidate_all_proc(cur);
    else
      hal_tlb_flush_all();
  }
  return 0;

 err:
  if(flushed){
    struct proc *cur = myproc();
    if(cur != 0 && cur->pagetable == old)
      uvm_tlb_invalidate_all_proc(cur);
    else
      hal_tlb_flush_all();
  }
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))

// Lock two processes' mm_lock in deterministic proc-pointer order.
static void
lock_two_mm(struct proc *a, struct proc *b)
{
  if(a == b){
    acquire(&a->mm_lock);
    return;
  }
  if(a < b){
    acquire(&a->mm_lock);
    acquire(&b->mm_lock);
  } else {
    acquire(&b->mm_lock);
    acquire(&a->mm_lock);
  }
}

static void
unlock_two_mm(struct proc *a, struct proc *b)
{
  if(a == b){
    release(&a->mm_lock);
    return;
  }
  if(a < b){
    release(&b->mm_lock);
    release(&a->mm_lock);
  } else {
    release(&a->mm_lock);
    release(&b->mm_lock);
  }
}

// Resolve a COW fault on pagetable at va. When p != 0, caller holds p->mm_lock.
static uint64
cow_alloc_locked(struct proc *p, pagetable_t pagetable, uint64 va)
{
  if(pagetable == 0 || va >= DEV_MMIO_BASE)
    return 0;
  va = PGROUNDDOWN(va);

  pte_t *pte = walk(pagetable, va, 0);
  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 || (*pte & PTE_COW) == 0)
    return 0;

  int is_exec = VM_PTE_IS_EXEC(*pte);
  uint64 pa = PTE2PA(*pte);
  void *kva = (void *)VM_PA2KVA(pa);
  if(kref_get(kva) == 1){
    *pte = (*pte | VM_PTE_WRITE_BITS) & ~PTE_COW;
    if(p != 0){
      if(is_exec)
        __atomic_store_n(&icache_synced_cpus[p->slot], 0U, __ATOMIC_RELEASE);
      uvm_tlb_invalidate_page_proc(p, va);
    } else {
      hal_tlb_flush_va(va);
    }
    return (uint64)kva;
  }

  char *mem = kalloc();
  if(mem == 0)
    return 0;
  memmove(mem, kva, PGSIZE);

  uint64 flags = (PTE_FLAGS(*pte) | VM_PTE_WRITE_BITS) & ~PTE_COW;
  *pte = PA2PTE(mem) | flags;
  if(p != 0){
    if(is_exec)
      __atomic_store_n(&icache_synced_cpus[p->slot], 0U, __ATOMIC_RELEASE);
    uvm_tlb_invalidate_page_proc(p, va);
  } else {
    hal_tlb_flush_va(va);
  }
  kfree(kva);
  return (uint64)mem;
}

uint64
cow_alloc_proc(struct proc *p, uint64 va)
{
  if(p == 0)
    return 0;
  acquire(&p->mm_lock);
  uint64 r = (p->pagetable != 0) ? cow_alloc_locked(p, p->pagetable, va) : 0;
  release(&p->mm_lock);
  return r;
}

uint64
cow_alloc(pagetable_t pagetable, uint64 va)
{
  struct proc *cur = myproc();
  if(cur != 0 && cur->pagetable == pagetable)
    return cow_alloc_proc(cur, va);
  return cow_alloc_locked(0, pagetable, va);
}

// Mark a PTE invalid for user access (used by exec for the stack guard page).
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
  struct proc *cur = myproc();
  if(cur != 0 && cur->pagetable == pagetable)
    uvm_tlb_invalidate_page_proc(cur, va);
}

// Allocate and map a zeroed page for a lazy sbrk() address.
// Caller must hold p->mm_lock.
static uint64
vmfault_proc_locked(struct proc *p, uint64 va, int read)
{
  char *mem;

  (void)read;
  if(p == 0 || p->pagetable == 0 || va >= DEV_MMIO_BASE || va >= p->sz)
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
  hal_tlb_notify_map(p, va);
  return VM_KVA2PA(mem);
}

uint64
vmfault_proc(struct proc *p, uint64 va, int read)
{
  if(p == 0)
    return 0;
  acquire(&p->mm_lock);
  uint64 r = vmfault_proc_locked(p, va, read);
  release(&p->mm_lock);
  return r;
}

uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  struct proc *p = myproc();
  if(p == 0 || p->pagetable != pagetable)
    return 0;
  return vmfault_proc(p, va, read);
}

// Resolve user virtual address va in pagetable to its direct-mapped kernel VA,
// faulting in lazy pages (when owner != 0) or splitting COW pages (when write != 0).
// When owner != 0, caller MUST hold owner->mm_lock.
static char *
uvm_resolve_kva_locked(struct proc *owner, pagetable_t pagetable,
                       uint64 va, int write)
{
  uint64 va0 = PGROUNDDOWN(va);
  if(pagetable == 0 || va0 >= DEV_MMIO_BASE)
    return 0;
  if(owner != 0 && owner->pagetable != pagetable)
    return 0;

  pte_t *pte = walk(pagetable, va0, 0);
  if(pte == 0 || (*pte & PTE_V) == 0){
    if(owner == 0 || vmfault_proc_locked(owner, va, !write) == 0)
      return 0;
    pte = walk(pagetable, va0, 0);
  } else if(write && (*pte & PTE_COW) && (*pte & PTE_W) == 0){
    if(cow_alloc_locked(owner, pagetable, va0) == 0)
      return 0;
    pte = walk(pagetable, va0, 0);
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

// Copy from kernel to user. Returns 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  struct proc *cur = myproc();
  struct proc *owner = (cur != 0 && cur->pagetable == pagetable) ? cur : 0;

  while(len > 0){
    uint64 va0 = PGROUNDDOWN(dstva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    uint64 n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;

    if(owner != 0)
      acquire(&owner->mm_lock);
    char *dst_kva = uvm_resolve_kva_locked(owner, pagetable, dstva, 1);
    if(dst_kva == 0){
      if(owner != 0)
        release(&owner->mm_lock);
      return -1;
    }
    memmove(dst_kva, src, n);
    if(owner != 0)
      release(&owner->mm_lock);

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
  struct proc *cur = myproc();
  struct proc *owner = (cur != 0 && cur->pagetable == pagetable) ? cur : 0;

  while(len > 0){
    uint64 va0 = PGROUNDDOWN(srcva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    uint64 n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;

    if(owner != 0)
      acquire(&owner->mm_lock);
    char *src_kva = uvm_resolve_kva_locked(owner, pagetable, srcva, 0);
    if(src_kva == 0){
      if(owner != 0)
        release(&owner->mm_lock);
      return -1;
    }
    memmove(dst, src_kva, n);
    if(owner != 0)
      release(&owner->mm_lock);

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
  struct proc *cur = myproc();
  struct proc *owner = (cur != 0 && cur->pagetable == pagetable) ? cur : 0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    uint64 va0 = PGROUNDDOWN(srcva);
    if(va0 >= DEV_MMIO_BASE)
      return -1;
    uint64 n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    if(owner != 0)
      acquire(&owner->mm_lock);
    char *p = uvm_resolve_kva_locked(owner, pagetable, srcva, 0);
    if(p == 0){
      if(owner != 0)
        release(&owner->mm_lock);
      return -1;
    }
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
    if(owner != 0)
      release(&owner->mm_lock);

    srcva = va0 + PGSIZE;
  }
  return got_null ? 0 : -1;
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
    if(peer != self && READ_ONCE(peer->killed))
      return -2;

    uint64 dst_rem = PGSIZE - (dst_va & (PGSIZE - 1));
    uint64 src_rem = PGSIZE - (src_va & (PGSIZE - 1));
    uint64 n = len;
    if(n > dst_rem)
      n = dst_rem;
    if(n > src_rem)
      n = src_rem;

    lock_two_mm(dst_p, src_p);
    char *dst_kva = uvm_resolve_kva_locked(dst_p, dst_p->pagetable, dst_va, 1);
    if(dst_kva == 0){
      unlock_two_mm(dst_p, src_p);
      return -1;
    }
    char *src_kva = uvm_resolve_kva_locked(src_p, src_p->pagetable, src_va, 0);
    if(src_kva == 0){
      unlock_two_mm(dst_p, src_p);
      return -1;
    }
    memmove(dst_kva, src_kva, n);
    unlock_two_mm(dst_p, src_p);

    len -= n;
    dst_va += n;
    src_va += n;
  }
  return 0;
}

// Reset p's user virtual address space in-place across point_of_no_return in
// execve(), reclaiming all user leaf pages, DMA/MMIO mappings, and lower-half
// page-table subtrees while keeping root pagetable + TRAMPOLINE/TRAPFRAME with
// zero kalloc() calls.
void
uvm_reset_user(struct proc *p)
{
  if(p == 0)
    return;

  acquire(&p->mm_lock);
  pagetable_t pt = p->pagetable;
  uint64 oldsz = p->sz;
  pmem_cleanup(p, pt);
  devmap_cleanup(p, pt);
  if(pt != 0){
    if(oldsz > 0)
      uvmunmap(pt, 0, PGROUNDUP(oldsz) / PGSIZE, 1);
    uint top_lim = PX(VM_PT_TOP_LEVEL, DEV_DMA_BASE);
    for(uint i = 0; i < top_lim; i++){
      pte_t pte = pt[i];
      if(pte & PTE_V){
        freewalk((pagetable_t)VM_PA2KVA(PTE2PA(pte)));
        pt[i] = 0;
      }
    }
  }
  p->sz = 0;
  p->mm_gen = uvm_alloc_mm_gen();
  uvm_invalidate_proc_slot(p);
  release(&p->mm_lock);
}

// Copy [src_va, src_va + len) from src_p into [dst_va, dst_va + len) of a
// CREATED or EXEC_WIP target process dst_p (including read-only .text/.rodata
// segments, while rejecting non-user guard pages or COW pages).
int
uvm_write_exec(struct proc *dst_p, uint64 dst_va,
               struct proc *src_p, uint64 src_va, uint64 len)
{
  if(len == 0)
    return 0;
  if(dst_p == 0 || src_p == 0 || dst_p == src_p)
    return -1;
  if(dst_va >= DEV_DMA_BASE || len > DEV_DMA_BASE - dst_va)
    return -1;
  if(src_va >= MAXVA || len > MAXVA - src_va)
    return -1;

  while(len > 0){
    if(READ_ONCE(dst_p->killed))
      return -1;

    uint64 dst_rem = PGSIZE - (dst_va & (PGSIZE - 1));
    uint64 src_rem = PGSIZE - (src_va & (PGSIZE - 1));
    uint64 n = len;
    if(n > dst_rem)
      n = dst_rem;
    if(n > src_rem)
      n = src_rem;

    lock_two_mm(dst_p, src_p);
    if(dst_p->pagetable == 0 || dst_va + n > dst_p->sz){
      unlock_two_mm(dst_p, src_p);
      return -1;
    }
    pte_t *dpte = walk(dst_p->pagetable, PGROUNDDOWN(dst_va), 0);
    if(dpte == 0 ||
       (*dpte & (PTE_V | PTE_U)) != (PTE_V | PTE_U) ||
       (*dpte & PTE_COW) != 0){
      unlock_two_mm(dst_p, src_p);
      return -1;
    }
    char *dst_kva = (char *)VM_PA2KVA(PTE2PA(*dpte) + (dst_va & (PGSIZE - 1)));
    char *src_kva = uvm_resolve_kva_locked(src_p, src_p->pagetable, src_va, 0);
    if(src_kva == 0){
      unlock_two_mm(dst_p, src_p);
      return -1;
    }
    memmove(dst_kva, src_kva, n);
    unlock_two_mm(dst_p, src_p);

    len -= n;
    dst_va += n;
    src_va += n;
  }

  __atomic_store_n(&icache_synced_cpus[dst_p->slot], 0U, __ATOMIC_RELEASE);
  return 0;
}

int
uvmmap_dev(pagetable_t pagetable, uint64 va, uint64 pa, uint64 size)
{
  if((va % PGSIZE) != 0 || (pa % PGSIZE) != 0 || (size % PGSIZE) != 0 || size == 0)
    return -1;
  if(va < DEV_MMIO_BASE || va + size < va || va + size > DEV_MMIO_TOP)
    return -1;

  struct proc *cur = myproc();
  int is_cur = (cur != 0 && cur->pagetable == pagetable);
  for(uint64 off = 0; off < size; off += PGSIZE){
    if(mappages(pagetable, va + off, PGSIZE, pa + off, VM_DEV_PERM) != 0){
      if(off > 0)
        uvmunmap(pagetable, va, off / PGSIZE, 0);
      return -1;
    }
    if(is_cur)
      hal_tlb_notify_map(cur, va + off);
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
  struct proc *cur = myproc();
  if(cur != 0 && cur->pagetable == pagetable)
    hal_tlb_notify_map(cur, va);
  return 0;
}

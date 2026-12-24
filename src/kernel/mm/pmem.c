// SPDX-License-Identifier: BSD-2-Clause
//
// User-space pinned physical memory subsystem (pmem_alloc / pmem_free).
//
// Allocates pinned, zeroed 4 KiB physical RAM pages for user-space device
// drivers (e.g. virtio_diskd) and maps them into the dedicated high virtual
// window [DEV_DMA_BASE, DEV_DMA_TOP) above p->sz and below DEV_MMIO_BASE so:
//   - uvmcopy() (fork), cow_alloc(), and uvmfree(p->sz) never touch them;
//   - uvm_copy_between() (ipc_grant_copy) can copy directly into/from these
//     coherent RAM pages without an extra driver bounce copy;
//   - each page's pure bus physical address (with arch direct-map bits
//     stripped) is returned explicitly to user space.
//
// IMPORTANT CONTIGUITY CONTRACT:
//   Each allocated page is individually 4 KiB-aligned (thus physically
//   contiguous within a single page), and a multi-page allocation is mapped
//   contiguously in user virtual memory.  However, pages across a multi-page
//   allocation are NOT guaranteed to be physically contiguous — callers MUST
//   use per-page addresses from pas_out[i] (or scatter-gather descriptors)
//   when programming DMA hardware.
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "devdrv.h"
#include "defs.h"

// Deferred quarantine pool for pages unmapped by sys_pmem_free() while the
// owning DEV_ID_BLK0 driver still has other active DMA mappings. Counted
// toward PMEM_MAX_PAGES and reclaimed once DMA hardware is quiesced.
static struct spinlock pmem_q_lock;
static struct proc *pmem_q_owner;
static void *pmem_q_pages[PMEM_MAX_PAGES];
static uint64 pmem_q_count;

void
pmeminit(void)
{
  initlock(&pmem_q_lock, "pmem_q");
  pmem_q_owner = 0;
  pmem_q_count = 0;
}

static uint64
pmem_quarantine_count(struct proc *p)
{
  acquire(&pmem_q_lock);
  uint64 n = (pmem_q_owner == p) ? pmem_q_count : 0;
  release(&pmem_q_lock);
  return n;
}

static void
pmem_quarantine_record(struct proc *p, pagetable_t pt, uint64 va, uint64 npages)
{
  acquire(&pmem_q_lock);
  if(pmem_q_owner == 0)
    pmem_q_owner = p;
  if(pmem_q_owner == p && pt != 0){
    for(uint64 i = 0; i < npages && pmem_q_count < PMEM_MAX_PAGES; i++){
      pte_t *pte = walk(pt, va + i * PGSIZE, 0);
      if(pte != 0 && (*pte & PTE_V))
        pmem_q_pages[pmem_q_count++] = (void *)VM_PA2KVA(PTE2PA(*pte));
    }
  }
  release(&pmem_q_lock);
}

static void
pmem_quarantine_drain(struct proc *p, int do_free)
{
  for(;;){
    void *page = 0;
    acquire(&pmem_q_lock);
    if(pmem_q_owner == p && pmem_q_count > 0){
      if(do_free)
        page = pmem_q_pages[--pmem_q_count];
      else
        pmem_q_count = 0;
      if(pmem_q_count == 0)
        pmem_q_owner = 0;
    }
    release(&pmem_q_lock);
    if(page == 0)
      break;
    kfree(page);
  }
}

void
pmem_init(struct proc *p)
{
  memset(p->pmem_maps, 0, sizeof(p->pmem_maps));
}

void
pmem_cleanup(struct proc *p, pagetable_t pt)
{
  int has_pmem = 0;
  for(int i = 0; i < NPMEM; i++){
    if(p->pmem_maps[i].valid){
      has_pmem = 1;
      break;
    }
  }
  uint64 has_q = pmem_quarantine_count(p);
  if(!has_pmem && has_q == 0)
    return;

  // Quiesce hardware DMA before returning pinned pages to kalloc(); if
  // quiescence cannot be confirmed, quarantine pages (do_free = 0).
  int do_free = (hal_dev_quiesce_dma() == 0) ? 1 : 0;

  for(int i = 0; i < NPMEM; i++){
    if(p->pmem_maps[i].valid){
      if(pt != 0)
        uvmunmap(pt, p->pmem_maps[i].va, p->pmem_maps[i].npages, do_free);
      memset(&p->pmem_maps[i], 0, sizeof(p->pmem_maps[i]));
    }
  }
  pmem_quarantine_drain(p, do_free);
}

// Permission gate for pinned physical memory allocation.
// Restricts pinned DMA page allocation strictly to the service process granted
// exclusive ownership of the DMA-capable block device (DEV_ID_BLK0), so
// non-DMA services can never allocate DMA pages or trigger DMA quiescence.
static int
pmem_check_perm(struct proc *p)
{
  if(!proc_dev_authorized(p, DEV_ID_BLK0))
    return -1;
  return 0;
}

// Allocate a non-overlapping virtual range [va, va + map_sz) inside
// [DEV_DMA_BASE, DEV_DMA_TOP), leaving one unmapped guard page after
// each mapping.
static int
pmem_alloc_va(struct proc *p, uint64 map_sz, uint64 *out_va)
{
  uint64 cand = DEV_DMA_BASE;
  for(int i = 0; i < NPMEM; i++){
    if(p->pmem_maps[i].valid){
      uint64 end = p->pmem_maps[i].va + (p->pmem_maps[i].npages + 1) * PGSIZE;
      if(end > cand)
        cand = end;
    }
  }
  if(cand >= DEV_DMA_BASE && cand + map_sz >= cand && cand + map_sz <= DEV_DMA_TOP){
    *out_va = cand;
    return 0;
  }

  cand = DEV_DMA_BASE;
  for(int iter = 0; iter <= NPMEM; iter++){
    if(cand < DEV_DMA_BASE || cand + map_sz < cand || cand + map_sz > DEV_DMA_TOP)
      return -1;

    int conflict = 0;
    uint64 cand_end = cand + map_sz;
    for(int i = 0; i < NPMEM; i++){
      struct pmem_map *pm = &p->pmem_maps[i];
      if(!pm->valid)
        continue;
      uint64 pm_start = pm->va;
      uint64 pm_end = pm->va + (pm->npages + 1) * PGSIZE; // include 1 guard page
      if(cand < pm_end && cand_end + PGSIZE > pm_start){
        cand = pm_end;
        conflict = 1;
        break;
      }
    }
    if(!conflict){
      *out_va = cand;
      return 0;
    }
  }
  return -1;
}

// sys_pmem_alloc(uint64 npages, uint64 *pas_out) -> user VA or (uint64)-1.
//
// Allocates npages independent 4 KiB pinned RAM pages, zeroes them, maps them
// contiguously in [DEV_DMA_BASE, DEV_DMA_TOP), and writes each page's pure
// bus physical address to pas_out[0..npages-1].
// Physical contiguity across pages is NOT guaranteed.
uint64
sys_pmem_alloc(void)
{
  uint64 npages, pas_out;
  argaddr(0, &npages);
  argaddr(1, &pas_out);

  if(npages == 0 || npages > PMEM_MAX_PAGES || pas_out == 0)
    return (uint64)-1;

  uint64 pas_bytes = npages * sizeof(uint64);
  if(pas_out + pas_bytes < pas_out || pas_out + pas_bytes > DEV_DMA_BASE)
    return (uint64)-1;

  struct proc *p = myproc();
  if(pmem_check_perm(p) < 0)
    return (uint64)-1;

  uint64 used_pages = pmem_quarantine_count(p);
  uint64 bus_pas[PMEM_MAX_PAGES];

  acquire(&p->mm_lock);
  int slot = -1;
  for(int i = 0; i < NPMEM; i++){
    if(p->pmem_maps[i].valid){
      used_pages += p->pmem_maps[i].npages;
    } else if(slot < 0){
      slot = i;
    }
  }
  if(slot < 0 || used_pages + npages > PMEM_MAX_PAGES){
    release(&p->mm_lock);
    return (uint64)-1;
  }

  uint64 map_sz = npages * PGSIZE;
  uint64 va_base = 0;
  if(pmem_alloc_va(p, map_sz, &va_base) < 0){
    release(&p->mm_lock);
    return (uint64)-1;
  }

  uint64 mapped = 0;
  for(uint64 i = 0; i < npages; i++){
    void *mem = kalloc();
    if(mem == 0)
      goto fail_locked;
    memset(mem, 0, PGSIZE);

    uint64 bus_pa = hal_kva_to_bus_pa(mem);
    if(uvmmap_dma_page(p->pagetable, va_base + i * PGSIZE, bus_pa) < 0){
      kfree(mem);
      goto fail_locked;
    }
    bus_pas[i] = bus_pa;
    mapped++;
  }

  p->pmem_maps[slot].va = va_base;
  p->pmem_maps[slot].npages = npages;
  p->pmem_maps[slot].valid = 1;
  release(&p->mm_lock);

  if(copyout(p->pagetable, pas_out, (char *)bus_pas, pas_bytes) < 0){
    acquire(&p->mm_lock);
    uvmunmap(p->pagetable, va_base, npages, 1);
    memset(&p->pmem_maps[slot], 0, sizeof(p->pmem_maps[slot]));
    release(&p->mm_lock);
    return (uint64)-1;
  }
  return va_base;

fail_locked:
  if(mapped > 0)
    uvmunmap(p->pagetable, va_base, mapped, 1);
  release(&p->mm_lock);
  return (uint64)-1;
}

// sys_pmem_free(uint64 va, uint64 npages) -> 0 on success, -1 on error.
// Requires exact match against an active pmem_alloc() mapping.
uint64
sys_pmem_free(void)
{
  uint64 va, npages;
  argaddr(0, &va);
  argaddr(1, &npages);

  if(npages == 0 || (va % PGSIZE) != 0 || va < DEV_DMA_BASE || va >= DEV_DMA_TOP)
    return (uint64)-1;

  struct proc *p = myproc();
  int target = -1;
  int other_valid = 0;
  for(int i = 0; i < NPMEM; i++){
    struct pmem_map *pm = &p->pmem_maps[i];
    if(!pm->valid)
      continue;
    if(pm->va == va && pm->npages == npages)
      target = i;
    else
      other_valid++;
  }
  if(target < 0)
    return (uint64)-1;

  struct pmem_map *pm = &p->pmem_maps[target];
  // Only globally quiesce DMA hardware when releasing the process's last
  // active DMA mapping; if other DMA mappings remain live, defer freeing
  // these pages into the process's bounded quarantine until DMA is quiesced.
  int do_free = 0;
  if(other_valid == 0)
    do_free = (hal_dev_quiesce_dma() == 0) ? 1 : 0;

  acquire(&p->mm_lock);
  if(other_valid != 0)
    pmem_quarantine_record(p, p->pagetable, pm->va, pm->npages);
  uvmunmap(p->pagetable, pm->va, pm->npages, do_free);
  memset(pm, 0, sizeof(*pm));
  release(&p->mm_lock);

  if(other_valid == 0 && do_free)
    pmem_quarantine_drain(p, 1);
  return 0;
}

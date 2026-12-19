// SPDX-License-Identifier: BSD-2-Clause
//
// User-space device MMIO mapping subsystem (dvmmap / dvmunmap).
//
// Maps whitelisted device physical ranges into a dedicated high virtual
// address window [DEV_MMIO_BASE, DEV_MMIO_TOP) above p->sz and below
// TRAPFRAME so uvmfree()/uvmcopy() never touch MMIO physical addresses.
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "devdrv.h"
#include "defs.h"

extern struct proc *initproc;

void
devmap_init(struct proc *p)
{
  memset(p->devmaps, 0, sizeof(p->devmaps));
}

void
devmap_cleanup(struct proc *p, pagetable_t pt)
{
  for(int i = 0; i < NDEVMAP; i++){
    if(p->devmaps[i].valid){
      if(pt != 0)
        uvmunmap(pt, p->devmaps[i].va, p->devmaps[i].npages, 0);
      memset(&p->devmaps[i], 0, sizeof(p->devmaps[i]));
    }
  }
}

// Permission and physical-range validation hook.
// Restricts MMIO mapping to resident service processes and init, in addition
// to enforcing the architecture MMIO whitelist.
static int
devmap_check_perm(struct proc *p, uint64 pa, uint64 size)
{
  if(p == 0 || ((p->flags & PFLAG_SERVICE) == 0 && p != initproc))
    return -1;
  if(!hal_dev_mmio_allowed(pa, size))
    return -1;
  return 0;
}

// Allocate a non-overlapping virtual range [va, va + map_sz) inside
// [DEV_MMIO_BASE, DEV_MMIO_TOP), leaving one unmapped guard page after
// each mapping.
// Fast path: bump right after the highest active mapping's end.
// Slow path: if the bump watermark reaches DEV_MMIO_TOP due to earlier
// unmapped holes, scan from DEV_MMIO_BASE to reuse a free hole.
static int
devmap_alloc_va(struct proc *p, uint64 map_sz, uint64 *out_va)
{
  uint64 cand = DEV_MMIO_BASE;
  for(int i = 0; i < NDEVMAP; i++){
    if(p->devmaps[i].valid){
      uint64 end = p->devmaps[i].va + (p->devmaps[i].npages + 1) * PGSIZE;
      if(end > cand)
        cand = end;
    }
  }
  if(cand >= DEV_MMIO_BASE && cand + map_sz >= cand && cand + map_sz <= DEV_MMIO_TOP){
    *out_va = cand;
    return 0;
  }

  cand = DEV_MMIO_BASE;
  for(int iter = 0; iter <= NDEVMAP; iter++){
    if(cand < DEV_MMIO_BASE || cand + map_sz < cand || cand + map_sz > DEV_MMIO_TOP)
      return -1;

    int conflict = 0;
    uint64 cand_end = cand + map_sz;
    for(int i = 0; i < NDEVMAP; i++){
      struct devmap *dm = &p->devmaps[i];
      if(!dm->valid)
        continue;
      uint64 dm_start = dm->va;
      uint64 dm_end = dm->va + (dm->npages + 1) * PGSIZE; // include 1 guard page
      if(cand < dm_end && cand_end + PGSIZE > dm_start){
        cand = dm_end;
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

uint64
sys_dvmmap(void)
{
  uint64 pa, size;
  argaddr(0, &pa);
  argaddr(1, &size);

  if(size == 0 || pa + size < pa)
    return (uint64)-1;

  struct proc *p = myproc();
  if(devmap_check_perm(p, pa, size) < 0)
    return (uint64)-1;

  uint64 pa_base = PGROUNDDOWN(pa);
  uint64 off = pa - pa_base;
  if(off + size < size || off + size > DEV_MMIO_SIZE)
    return (uint64)-1;

  uint64 map_sz = PGROUNDUP(off + size);
  if(map_sz == 0 || map_sz > DEV_MMIO_SIZE)
    return (uint64)-1;
  uint64 npages = map_sz / PGSIZE;

  int slot = -1;
  for(int i = 0; i < NDEVMAP; i++){
    if(!p->devmaps[i].valid){
      slot = i;
      break;
    }
  }
  if(slot < 0)
    return (uint64)-1;

  uint64 va_base = 0;
  if(devmap_alloc_va(p, map_sz, &va_base) < 0)
    return (uint64)-1;

  if(uvmmap_dev(p->pagetable, va_base, pa_base, map_sz) < 0)
    return (uint64)-1;

  p->devmaps[slot].va = va_base;
  p->devmaps[slot].pa = pa_base;
  p->devmaps[slot].npages = npages;
  p->devmaps[slot].off = off;
  p->devmaps[slot].size = size;
  p->devmaps[slot].valid = 1;

  return va_base + off;
}

uint64
sys_dvmunmap(void)
{
  uint64 va, size;
  argaddr(0, &va);
  argaddr(1, &size);

  if(size == 0 || va < DEV_MMIO_BASE || va >= DEV_MMIO_TOP)
    return (uint64)-1;

  uint64 va_base = PGROUNDDOWN(va);
  uint64 off = va - va_base;
  if(off + size < size || off + size > DEV_MMIO_SIZE)
    return (uint64)-1;
  uint64 npages = PGROUNDUP(off + size) / PGSIZE;

  struct proc *p = myproc();
  for(int i = 0; i < NDEVMAP; i++){
    struct devmap *dm = &p->devmaps[i];
    if(!dm->valid)
      continue;
    if(dm->va == va_base && dm->npages == npages &&
       ((off == dm->off && size == dm->size) ||
        (off == 0 && size == dm->npages * PGSIZE))){
      uvmunmap(p->pagetable, dm->va, dm->npages, 0);
      memset(dm, 0, sizeof(*dm));
      return 0;
    }
  }

  return (uint64)-1;
}

uint64
sys_devinfo(void)
{
  int dev_id;
  uint64 out_va;
  argint(0, &dev_id);
  argaddr(1, &out_va);

  struct proc *p = myproc();
  if(p == 0 || ((p->flags & PFLAG_SERVICE) == 0 && p != initproc))
    return (uint64)-1;

  if(out_va == 0)
    return (uint64)-1;

  struct dev_info info;
  if(hal_dev_info(dev_id, &info) < 0)
    return (uint64)-1;

  if(copyout(p->pagetable, out_va, (char *)&info, sizeof(info)) < 0)
    return (uint64)-1;
  return 0;
}

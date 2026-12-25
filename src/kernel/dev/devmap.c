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

// Orthogonal per-device exclusive authority table (mirrors irq_auth_* in irq.c,
// never overloading IPC endpoint capabilities).
//   - Granted exclusively by initproc via SYS_dev_grant(pid, dev_id) to a
//     PFLAG_SERVICE driver process.
//   - Preserved across kexec() so initproc can grant device ownership before
//     the child executes its driver binary.
//   - Released on kexit() / freeproc() via devmap_exit_cleanup(p) after DMA
//     quiescence and MMIO unmap complete.
static struct spinlock dev_auth_lock;
static struct proc *dev_auth_owner[NDEV_ID];
static int dev_auth_pid[NDEV_ID];

static int
dev_delegatable(int dev_id)
{
  return dev_id == DEV_ID_UART0 || dev_id == DEV_ID_BLK0;
}

void
devmapinit(void)
{
  initlock(&dev_auth_lock, "dev_auth");
  for(int i = 0; i < NDEV_ID; i++){
    dev_auth_owner[i] = 0;
    dev_auth_pid[i] = 0;
  }
}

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

void
devmap_exit_cleanup(struct proc *p)
{
  if(p == 0)
    return;

  // Quiesce DMA while p still holds exclusive DEV_ID_BLK0 ownership so a
  // crashing driver with no active pmem_maps cannot leave bus-master DMA on,
  // and no restarted driver can claim DEV_ID_BLK0 before quiescence completes.
  acquire(&dev_auth_lock);
  int owns_blk = (dev_auth_owner[DEV_ID_BLK0] == p);
  release(&dev_auth_lock);

  if(owns_blk)
    (void)hal_dev_quiesce_dma();

  acquire(&dev_auth_lock);
  for(int i = 0; i < NDEV_ID; i++){
    if(dev_auth_owner[i] == p){
      dev_auth_owner[i] = 0;
      dev_auth_pid[i] = 0;
    }
  }
  release(&dev_auth_lock);
}

static int
dev_authority_grant(struct proc *p, int dev_id)
{
  if(p == 0 || !dev_delegatable(dev_id))
    return -1;
  if((p->flags & PFLAG_SERVICE) == 0)
    return -1;

  acquire(&dev_auth_lock);
  if(dev_auth_owner[dev_id] != 0){
    release(&dev_auth_lock);
    return -1;
  }
  dev_auth_owner[dev_id] = p;
  dev_auth_pid[dev_id] = __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE);
  release(&dev_auth_lock);
  return 0;
}

int
dev_grant_pid(int pid, int dev_id)
{
  if(pid <= 0 || !dev_delegatable(dev_id))
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(proc_is_prestart(p->state) && p->pid == pid &&
       p->frozen_owner == initproc && !p->killed){
      int rc = dev_authority_grant(p, dev_id);
      release(&p->lock);
      return rc;
    }
    release(&p->lock);
  }
  return -1;
}

int
proc_dev_authorized(struct proc *p, int dev_id)
{
  if(p == 0 || !dev_delegatable(dev_id))
    return 0;
  if((p->flags & PFLAG_SERVICE) == 0)
    return 0;

  acquire(&dev_auth_lock);
  int ok = (dev_auth_owner[dev_id] == p &&
            dev_auth_pid[dev_id] == __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE));
  release(&dev_auth_lock);
  return ok;
}

static int
pa_range_within(uint64 pa, uint64 size, uint64 base, uint64 limit)
{
  return size > 0 && base <= limit &&
         pa >= base && pa <= limit && size <= limit - pa;
}

static int
dev_mmio_matches_device(int dev_id, uint64 pa, uint64 size)
{
  struct dev_info info;
  if(hal_dev_info(dev_id, &info) < 0)
    return 0;

  if(info.size > 0){
    uint64 p_base = PGROUNDDOWN(info.pa);
    uint64 p_limit = PGROUNDUP(info.pa + info.size);
    if(pa_range_within(pa, size, p_base, p_limit))
      return 1;
  }
  if(info.mmio_size > 0){
    uint64 m_base = PGROUNDDOWN(info.mmio_pa);
    uint64 m_limit = PGROUNDUP(info.mmio_pa + info.mmio_size);
    if(pa_range_within(pa, size, m_base, m_limit))
      return 1;
  }
  return 0;
}

// Permission and physical-range validation hook.
// Restricts MMIO mapping strictly to the service process granted exclusive
// authority for the matching hardware device, in addition to enforcing the
// architecture MMIO whitelist.
static int
devmap_check_perm(struct proc *p, uint64 pa, uint64 size)
{
  if(p == 0 || !hal_dev_mmio_allowed(pa, size))
    return -1;
  for(int dev_id = 1; dev_id < NDEV_ID; dev_id++){
    if(proc_dev_authorized(p, dev_id) &&
       dev_mmio_matches_device(dev_id, pa, size))
      return 0;
  }
  return -1;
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

  acquire(&p->mm_lock);
  int slot = -1;
  for(int i = 0; i < NDEVMAP; i++){
    if(!p->devmaps[i].valid){
      slot = i;
      break;
    }
  }
  if(slot < 0){
    release(&p->mm_lock);
    return (uint64)-1;
  }

  uint64 va_base = 0;
  if(devmap_alloc_va(p, map_sz, &va_base) < 0){
    release(&p->mm_lock);
    return (uint64)-1;
  }

  if(uvmmap_dev(p->pagetable, va_base, pa_base, map_sz) < 0){
    release(&p->mm_lock);
    return (uint64)-1;
  }

  p->devmaps[slot].va = va_base;
  p->devmaps[slot].pa = pa_base;
  p->devmaps[slot].npages = npages;
  p->devmaps[slot].off = off;
  p->devmaps[slot].size = size;
  p->devmaps[slot].valid = 1;
  release(&p->mm_lock);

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
  acquire(&p->mm_lock);
  for(int i = 0; i < NDEVMAP; i++){
    struct devmap *dm = &p->devmaps[i];
    if(!dm->valid)
      continue;
    if(dm->va == va_base && dm->npages == npages &&
       ((off == dm->off && size == dm->size) ||
        (off == 0 && size == dm->npages * PGSIZE))){
      uvmunmap(p->pagetable, dm->va, dm->npages, 0);
      memset(dm, 0, sizeof(*dm));
      release(&p->mm_lock);
      return 0;
    }
  }
  release(&p->mm_lock);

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
  if(p == 0 || (p != initproc && !proc_dev_authorized(p, dev_id)))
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

uint64
sys_dev_grant(void)
{
  int pid, dev_id;
  argint(0, &pid);
  argint(1, &dev_id);
  if(myproc() != initproc)
    return (uint64)-1;
  return (uint64)dev_grant_pid(pid, dev_id);
}

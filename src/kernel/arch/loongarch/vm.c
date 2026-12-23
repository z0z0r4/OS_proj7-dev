#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "loongarch.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"

pagetable_t kernel_pagetable;
int la_asid_enabled = 0;

void
tlbinit(void)
{
  invtlb_all();
  w_csr_stlbps(0xcU);
  w_csr_asid(CSR_ASID_KERNEL);
  if(cpuid() == 0){
    uint32 asidbits = (r_csr_asid() >> CSR_ASID_BITS_SHIFT) & 0xffU;
    __atomic_store_n(&la_asid_enabled,
                     (asidbits >= 7U && (1U << asidbits) > (uint32)NPROC) ? 1 : 0,
                     __ATOMIC_RELEASE);
  }
  w_csr_tlbrehi(0xcU);
}

void
kvminit(void)
{
  kernel_pagetable = (pagetable_t) kalloc();
  if(kernel_pagetable == 0)
    panic("kvminit");
  memset(kernel_pagetable, 0, PGSIZE);
  proc_mapstacks(kernel_pagetable);
}

void
kvminithart(void)
{
  w_csr_pgdl((uint64)kernel_pagetable);
  w_csr_pwcl((PTEWIDTH << 30)|(DIR2WIDTH << 25)|(DIR2BASE << 20)|(DIR1WIDTH << 15)|(DIR1BASE << 10)|(PTWIDTH << 5)|(PTBASE << 0));
  w_csr_pwch((DIR4WIDTH << 18)|(DIR3WIDTH << 6)|(DIR3BASE << 0));
  tlbinit();
}

void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, uint64 perm)
{
  perm |= PTE_P | PTE_D | PTE_MAT;
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 3; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V) {
      pagetable = (pagetable_t)(PTE2PA(*pte) | DMWIN_MASK);
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      __atomic_store_n(pte, PA2PTE(pagetable) | PTE_V, __ATOMIC_RELEASE);
    }
  }
  return &pagetable[PX(0, va)];
}

int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, uint64 perm)
{
  uint64 a, last;
  pte_t *pte;

  if(size == 0)
    panic("mappages: size");

  a = PGROUNDDOWN(va);
  last = PGROUNDDOWN(va + size - 1);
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
  if((perm & PTE_U) && VM_PTE_IS_EXEC(perm))
    uvm_notify_exec_map(pagetable);
  return 0;
}

void
freewalk(pagetable_t pagetable)
{
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (PTE_FLAGS(pte) == PTE_V)){
      uint64 child = (PTE2PA(pte) | DMWIN_MASK);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

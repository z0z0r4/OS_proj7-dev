// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

#ifdef ARCH_LOONGARCH
#define KALLOC_BASE RAMBASE
#else
#define KALLOC_BASE KERNBASE
#endif
#define KALLOC_NPAGES ((PHYSTOP - KALLOC_BASE) / PGSIZE)

struct {
  struct spinlock lock;
  struct run *freelist;
  int refcount[KALLOC_NPAGES];
} kmem;

static inline int
pa_to_idx(void *pa)
{
  uint64 addr = (uint64)pa;
  if((addr % PGSIZE) != 0 || addr < KALLOC_BASE || addr >= PHYSTOP)
    return -1;
  return (int)((addr - KALLOC_BASE) / PGSIZE);
}

int
kref_inc(void *pa)
{
  int idx = pa_to_idx(pa);
  if(idx < 0)
    return -1;
  int cur = __atomic_load_n(&kmem.refcount[idx], __ATOMIC_RELAXED);
  for(;;){
    if(cur < 1)
      panic("kref_inc: refcount < 1");
    if(__atomic_compare_exchange_n(&kmem.refcount[idx], &cur, cur + 1, 1,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return cur + 1;
  }
}

int
kref_get(void *pa)
{
  int idx = pa_to_idx(pa);
  if(idx < 0)
    return -1;
  return __atomic_load_n(&kmem.refcount[idx], __ATOMIC_ACQUIRE);
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
#ifdef ARCH_LOONGARCH
  freerange((void*)RAMBASE, (void*)RAMSTOP);
#else
  freerange(end, (void*)PHYSTOP);
#endif
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE){
    int idx = pa_to_idx(p);
    if(idx < 0)
      panic("freerange: bad pa");
    __atomic_store_n(&kmem.refcount[idx], 1, __ATOMIC_RELAXED);
    kfree(p);
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

#ifdef ARCH_LOONGARCH
  if(((uint64)pa % PGSIZE) != 0 || (uint64)pa < RAMBASE || (uint64)pa >= PHYSTOP)
    panic("kfree");
#else
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");
#endif

  int idx = pa_to_idx(pa);
  if(idx < 0)
    panic("kfree: bad idx");

  int prev = __atomic_fetch_sub(&kmem.refcount[idx], 1, __ATOMIC_ACQ_REL);
  if(prev <= 0)
    panic("kfree: refcount <= 0");
  if(prev > 1)
    return;

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r){
    kmem.freelist = r->next;
    int idx = pa_to_idx(r);
    if(idx < 0 || __atomic_load_n(&kmem.refcount[idx], __ATOMIC_RELAXED) != 0)
      panic("kalloc: bad refcount");
    __atomic_store_n(&kmem.refcount[idx], 1, __ATOMIC_RELEASE);
  }
  release(&kmem.lock);

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}

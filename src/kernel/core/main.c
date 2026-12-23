#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "defs.h"

static int started = 0;

// start() jumps here in supervisor mode on all CPUs.
void
main()
{
  if(cpuid() == 0){
    early_uart_init();
    printfinit();
    printf("\n");
    printf("xv6 kernel is booting\n");
    printf("\n");
    kinit();         // physical page allocator
    kvminit();       // create kernel page table
    kvminithart();   // turn on paging
    procinit();      // process table
    ipcinit();       // microkernel IPC endpoints
    execinit();      // user-space ELF stream loader binding
    irqinit();       // user-space IRQ routing table
    devmapinit();    // user-space device authority table
    pmeminit();      // user-space DMA page quarantine table
    trapinit();      // trap vectors
    trapinithart();  // install kernel trap vector
    hal_intr_init(); // set up interrupt controller
    hal_intr_inithart();
    initramfsinit(); // read-only in-memory cpio boot archive
    userinit();      // first user process
    __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
    hal_boot_secondary();
  } else {
    while(__atomic_load_n(&started, __ATOMIC_ACQUIRE) == 0)
      ;
    printf("hart %d starting\n", cpuid());
    kvminithart();    // turn on paging
    trapinithart();   // install kernel trap vector
    hal_intr_inithart();
  }

  scheduler();        
}

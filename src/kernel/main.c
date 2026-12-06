#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "defs.h"

volatile static int started = 0;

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
    irqinit();       // user-space IRQ routing table
    trapinit();      // trap vectors
    trapinithart();  // install kernel trap vector
    hal_intr_init(); // set up interrupt controller
    hal_intr_inithart();
    binit();         // buffer cache
    iinit();         // inode table
    kfs_tmp_init();  // temporary raw-inode bridge for vfsd
    vfsinit();       // virtual file system
    initramfsinit(); // read-only in-memory cpio boot archive
    hal_disk_init(); // emulated hard disk
    userinit();      // first user process
    __sync_synchronize();
    started = 1;
    hal_boot_secondary();
  } else {
    while(started == 0)
      ;
    __sync_synchronize();
    printf("hart %d starting\n", cpuid());
    kvminithart();    // turn on paging
    trapinithart();   // install kernel trap vector
    hal_intr_inithart();
  }

  scheduler();        
}

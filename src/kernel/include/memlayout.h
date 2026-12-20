#ifdef ARCH_LOONGARCH

#define DMWIN_MASK    0x9000000000000000UL
#define DMWIN_UC_MASK 0x8000000000000000UL

#define UART0 (0x1fe001e0UL | DMWIN_UC_MASK)
#define UART0_IRQ 2
#define VIRTIO0_IRQ 17

#define LS7A_PCH_REG_BASE (0x10000000UL | DMWIN_UC_MASK)
#define LS7A_INT_MASK_REG (LS7A_PCH_REG_BASE + 0x020)
#define LS7A_INT_EDGE_REG (LS7A_PCH_REG_BASE + 0x060)
#define LS7A_INT_CLEAR_REG (LS7A_PCH_REG_BASE + 0x080)
#define LS7A_INT_HTMSI_VEC_REG (LS7A_PCH_REG_BASE + 0x200)
#define LS7A_INT_STATUS_REG (LS7A_PCH_REG_BASE + 0x3a0)
#define LS7A_INT_POL_REG (LS7A_PCH_REG_BASE + 0x3e0)

#define PCI_ECAM (0x20000000UL | DMWIN_UC_MASK)
#define PCI_MMIO_BASE (0x40000000UL | DMWIN_UC_MASK)
#define PCI_MMIO_SIZE 0x40000000UL
#define FW_CFG_BASE (0x1e020000UL | DMWIN_UC_MASK)

#define KERNBASE (0x9000000000200000UL)
#define RAMBASE (0x90000000UL | DMWIN_MASK)
#define PHYSTOP (RAMBASE + 128*1024*1024)
#define RAMSTOP PHYSTOP

#define KSTACK(p) (TRAPFRAME - ((p)+1)* 2*PGSIZE)
#define TRAPFRAME (MAXVA - PGSIZE)
#define TRAMPOLINE TRAPFRAME
#define DEV_MMIO_TOP (TRAPFRAME - PGSIZE)
#define DEV_MMIO_SIZE (1UL << 30)
#define DEV_MMIO_BASE (DEV_MMIO_TOP - DEV_MMIO_SIZE)
#define DEV_DMA_TOP (DEV_MMIO_BASE - PGSIZE)
#define DEV_DMA_SIZE (64UL << 20)
#define DEV_DMA_BASE (DEV_DMA_TOP - DEV_DMA_SIZE)

#else

// Physical memory layout

// qemu -machine virt is set up like this,
// based on qemu's hw/riscv/virt.c:
//
// 00001000 -- boot ROM, provided by qemu
// 02000000 -- CLINT
// 0C000000 -- PLIC
// 10000000 -- uart0 
// 10001000 -- virtio disk 
// 80000000 -- qemu's boot ROM loads the kernel here,
//             then jumps here.
// unused RAM after 80000000.

// the kernel uses physical memory thus:
// 80000000 -- entry.S, then kernel text and data
// end -- start of kernel page allocation area
// PHYSTOP -- end RAM used by the kernel

// qemu puts UART registers here in physical memory.
#define UART0 0x10000000L
#define UART0_IRQ 10

// Core Local Interruptor (CLINT) for M-mode software IPI relay.
#define CLINT 0x02000000L
#define CLINT_MSIP(hart) (CLINT + 4*(hart))

// virtio mmio interface
#define VIRTIO0 0x10001000
#define VIRTIO0_IRQ 1

// qemu puts platform-level interrupt controller (PLIC) here.
#define PLIC 0x0c000000L
#define PLIC_PRIORITY (PLIC + 0x0)
#define PLIC_PENDING (PLIC + 0x1000)
#define PLIC_SENABLE(hart) (PLIC + 0x2080 + (hart)*0x100)
#define PLIC_SPRIORITY(hart) (PLIC + 0x201000 + (hart)*0x2000)
#define PLIC_SCLAIM(hart) (PLIC + 0x201004 + (hart)*0x2000)

// the kernel expects there to be RAM
// for use by the kernel and user pages
// from physical address 0x80000000 to PHYSTOP.
#define KERNBASE 0x80000000L
#define PHYSTOP (KERNBASE + 128*1024*1024)

// map the trampoline page to the highest address,
// in both user and kernel space.
#define TRAMPOLINE (MAXVA - PGSIZE)

// map kernel stacks beneath the trampoline,
// each surrounded by invalid guard pages.
#define KSTACK(p) (TRAMPOLINE - ((p)+1)* 2*PGSIZE)

// User memory layout.
// Address zero first:
//   text
//   original data and bss
//   fixed-size stack
//   expandable heap
//   ...
//   TRAPFRAME (p->trapframe, used by the trampoline)
//   TRAMPOLINE (the same page as in the kernel)
#define TRAPFRAME (TRAMPOLINE - PGSIZE)
#define DEV_MMIO_TOP (TRAPFRAME - PGSIZE)
#define DEV_MMIO_SIZE (1UL << 30)
#define DEV_MMIO_BASE (DEV_MMIO_TOP - DEV_MMIO_SIZE)
#define DEV_DMA_TOP (DEV_MMIO_BASE - PGSIZE)
#define DEV_DMA_SIZE (64UL << 20)
#define DEV_DMA_BASE (DEV_DMA_TOP - DEV_DMA_SIZE)

#endif

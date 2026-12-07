#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "loongarch.h"
#include "spinlock.h"
#include "defs.h"

static struct spinlock extioi_lock;
static uint64 extioi_enabled_mask;

void extioi_init(void)
{
    initlock(&extioi_lock, "extioi");
    extioi_enabled_mask = 0;

    iocsr_writeq(extioi_enabled_mask,
                 LOONGARCH_IOCSR_EXTIOI_EN_BASE);

    iocsr_writeq(0x01UL,LOONGARCH_IOCSR_EXTIOI_MAP_BASE);

    iocsr_writeq(0x1UL << ((UART0_IRQ % 8) * 8),
                 LOONGARCH_IOCSR_EXTIOI_ROUTE_BASE + (UART0_IRQ & ~7UL));
    iocsr_writeq(0x1UL << ((VIRTIO0_IRQ % 8) * 8),
                 LOONGARCH_IOCSR_EXTIOI_ROUTE_BASE + (VIRTIO0_IRQ & ~7UL));

    iocsr_writeq(0x1,LOONGARCH_IOCSR_EXRIOI_NODETYPE_BASE);
}

void
extioiinit(void)
{
    extioi_init();
}

void
extioi_enable_irq(int irq)
{
    if(irq <= 0 || irq >= 64)
        return;

    acquire(&extioi_lock);
    uint64 route_reg = LOONGARCH_IOCSR_EXTIOI_ROUTE_BASE + ((uint64)irq & ~7UL);
    uint64 route = iocsr_readq(route_reg);
    route |= (0x1UL << ((irq % 8) * 8));
    iocsr_writeq(route, route_reg);
    extioi_enabled_mask |= (1UL << irq);
    iocsr_writeq(extioi_enabled_mask, LOONGARCH_IOCSR_EXTIOI_EN_BASE);
    release(&extioi_lock);
}

void
extioi_disable_irq(int irq)
{
    if(irq <= 0 || irq >= 64)
        return;

    acquire(&extioi_lock);
    extioi_enabled_mask &= ~(1UL << irq);
    iocsr_writeq(extioi_enabled_mask, LOONGARCH_IOCSR_EXTIOI_EN_BASE);
    release(&extioi_lock);
}

uint64
extioi_claim(void)
{
    return iocsr_readq(LOONGARCH_IOCSR_EXTIOI_ISR_BASE);
}

void extioi_complete(uint64 irq)
{
    iocsr_writeq(irq, LOONGARCH_IOCSR_EXTIOI_ISR_BASE);
}

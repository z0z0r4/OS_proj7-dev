#define LOONGARCH_CSR_CRMD		    0x0	    /* Current mode info */
#define LOONGARCH_CSR_CPUID		    0x20	/* CPU core id */

#define LOONGARCH_CSR_SAVE0		    0x30    /* Kscratch registers */

#define LOONGARCH_CSR_DMWIN0		0x180	/* 64 direct map win0: MEM & IF */
#define LOONGARCH_CSR_DMWIN1		0x181	/* 64 direct map win1: MEM & IF */
#define LOONGARCH_CSR_DMWIN2		0x182	/* 64 direct map win2: MEM */
#define LOONGARCH_CSR_DMWIN3		0x183	/* 64 direct map win3: MEM */

#define LOONGARCH_CSR_TLBEHI		0x11	/* TLB EntryHi */
#define LOONGARCH_CSR_ASID		0x18	/* Address space ID */
#define LOONGARCH_CSR_ASID_BITS_SHIFT	16
#define LOONGARCH_CSR_ASID_BITS_10	(10 << LOONGARCH_CSR_ASID_BITS_SHIFT)
#define LOONGARCH_CSR_ASID_KERNEL	LOONGARCH_CSR_ASID_BITS_10
#define LOONGARCH_CSR_PGDL          0x19
#define LOONGARCH_CSR_PGD           0x1b
#define LOONGARCH_CSR_TLBRENTRY		0x88	/* TLB refill exception entry */
#define LOONGARCH_CSR_TLBRBADV		0x89	/* TLB refill badvaddr */
#define LOONGARCH_CSR_TLBRSAVE		0x8b	/* KScratch for TLB refill exception */
#define LOONGARCH_CSR_TLBRELO0		0x8c	/* TLB refill EntryLo0 */
#define LOONGARCH_CSR_TLBRELO1		0x8d	/* TLB refill EntryLo1 */

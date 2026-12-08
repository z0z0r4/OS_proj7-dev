#include "kernel/types.h"
#include "include/stat.h"
#include "user/user.h"

#define MAP_FAILED ((uint64)-1)

static void
fail(const char *msg)
{
  printf("dvmmaptest: FAIL: %s\n", msg);
  exit(1);
}

static void
test_hw_read_and_unmap(void)
{
#ifdef ARCH_LOONGARCH
  // 1. Sub-page aligned UART0 mapping (offset +0x1e0)
  uint64 uart_pa = 0x1fe001e0UL;
  uint64 va = dvmmap(uart_pa, 8);
  if(va == MAP_FAILED)
    fail("loongarch uart0 dvmmap failed");
  if((va & 0xfffUL) != 0x1e0UL)
    fail("loongarch uart0 sub-page offset mismatch");
  volatile uchar *lsr = (volatile uchar *)(va + 5);
  uchar lsr_val = *lsr;
  if(lsr_val == 0)
    fail("loongarch uart0 lsr read zero");
  if(dvmunmap(va, 8) != 0)
    fail("loongarch uart0 dvmunmap failed");
  if(dvmunmap(va, 8) != -1)
    fail("loongarch uart0 double dvmunmap should fail");

  // 2. Scan PCI ECAM bus 0 for VirtIO-BLK (vendor 0x1af4, device 0x1042)
  uint64 ecam_va = dvmmap(0x20000000UL, 0x100000UL);
  if(ecam_va == MAP_FAILED)
    fail("loongarch pci ecam dvmmap failed");
  int found_virtio = 0;
  for(uint dev = 0; dev < 32; dev++){
    volatile uint16 *cfg = (volatile uint16 *)(ecam_va + ((uint64)dev << 15));
    uint16 vendor = cfg[0];
    uint16 device = cfg[1];
    if(vendor == 0x1af4 && device == 0x1042){
      found_virtio = 1;
      break;
    }
  }
  if(!found_virtio)
    fail("loongarch pci ecam virtio-blk not found");
  if(dvmunmap(ecam_va, 0x100000UL) != 0)
    fail("loongarch pci ecam dvmunmap failed");
#else
  // 1. Page-aligned VIRTIO0 mapping: verify magic 0x74726976 and device_id 2
  uint64 virtio_pa = 0x10001000UL;
  uint64 va = dvmmap(virtio_pa, 4096);
  if(va == MAP_FAILED)
    fail("riscv virtio0 dvmmap failed");
  if((va & 0xfffUL) != 0)
    fail("riscv virtio0 va not page-aligned");
  uint32 magic = *(volatile uint32 *)(va + 0x000);
  uint32 devid = *(volatile uint32 *)(va + 0x008);
  if(magic != 0x74726976U)
    fail("riscv virtio0 magic mismatch");
  if(devid != 2U)
    fail("riscv virtio0 device id mismatch");
  if(dvmunmap(va, 4096) != 0)
    fail("riscv virtio0 dvmunmap failed");
  if(dvmunmap(va, 4096) != -1)
    fail("riscv virtio0 double dvmunmap should fail");

  // 2. Sub-page aligned offset into VIRTIO0 (+0x008 = device id)
  uint64 sub_va = dvmmap(virtio_pa + 0x008UL, 4);
  if(sub_va == MAP_FAILED)
    fail("riscv sub-page dvmmap failed");
  if((sub_va & 0xfffUL) != 0x008UL)
    fail("riscv sub-page offset mismatch");
  if(*(volatile uint32 *)sub_va != 2U)
    fail("riscv sub-page read mismatch");
  if(dvmunmap(sub_va, 4) != 0)
    fail("riscv sub-page dvmunmap failed");
#endif
}

static void
test_invalid_args(void)
{
#ifdef ARCH_LOONGARCH
  uint64 valid_pa = 0x1fe001e0UL;
  uint64 ram_pa = 0x90000000UL;
  uint64 irqctl_pa = 0x10000000UL; // LS7A PCH
  if(dvmmap(0x800000001fe001e0UL, 8) != MAP_FAILED)
    fail("dmwin-tagged pa should be rejected");
#else
  uint64 valid_pa = 0x10001000UL;
  uint64 ram_pa = 0x80000000UL;
  uint64 irqctl_pa = 0x0c000000UL; // PLIC
#endif

  if(dvmmap(valid_pa, 0) != MAP_FAILED)
    fail("zero size should fail");
  if(dvmmap((uint64)-0x1000UL, 0x2000UL) != MAP_FAILED)
    fail("overflow pa+size should fail");
  if(dvmmap(ram_pa, 4096) != MAP_FAILED)
    fail("ram pa should be rejected");
  if(dvmmap(irqctl_pa, 4096) != MAP_FAILED)
    fail("irq controller pa should be rejected");
  if(dvmunmap(0, 4096) != -1)
    fail("unmap va=0 should fail");
  if(dvmunmap(0x1000, 0) != -1)
    fail("unmap size=0 should fail");
}

static void
test_slots_and_reuse(void)
{
#ifdef ARCH_LOONGARCH
  uint64 pa = 0x1fe001e0UL;
  uint64 sz = 8;
#else
  uint64 pa = 0x10001000UL;
  uint64 sz = 4096;
#endif
  uint64 vas[8];

  for(int i = 0; i < 8; i++){
    vas[i] = dvmmap(pa, sz);
    if(vas[i] == MAP_FAILED)
      fail("slot fill failed");
    for(int j = 0; j < i; j++){
      if(vas[i] == vas[j])
        fail("duplicate va allocated");
    }
  }
  if(dvmmap(pa, sz) != MAP_FAILED)
    fail("9th mapping should exceed NDEVMAP");

  for(int i = 0; i < 8; i++){
    if(dvmunmap(vas[i], sz) != 0)
      fail("slot unmap failed");
  }

  uint64 again = dvmmap(pa, sz);
  if(again == MAP_FAILED)
    fail("remap after full unmap failed");
  if(again != vas[0])
    fail("watermark did not reset to DEV_MMIO_BASE after full unmap");
  if(dvmunmap(again, sz) != 0)
    fail("final unmap failed");

  // Interleaved unmap/remap: free slot 0 while slot 1 stays active, then
  // allocate two more mappings to verify out-of-order slots never collide.
  uint64 v0 = dvmmap(pa, sz);
  uint64 v1 = dvmmap(pa, sz);
  if(v0 == MAP_FAILED || v1 == MAP_FAILED || v1 <= v0)
    fail("interleaved initial map failed");
  if(dvmunmap(v0, sz) != 0)
    fail("interleaved unmap v0 failed");
  uint64 v2 = dvmmap(pa, sz); // reuses slot 0, fast-path bumps past v1
  uint64 v3 = dvmmap(pa, sz); // uses slot 2, fast-path bumps past v2 (in slot 0)
  if(v2 == MAP_FAILED || v3 == MAP_FAILED)
    fail("interleaved remap failed");
  if(v2 <= v1 || v3 <= v2)
    fail("fastpath bump order mismatch");
  if(dvmunmap(v1, sz) != 0 || dvmunmap(v2, sz) != 0 || dvmunmap(v3, sz) != 0)
    fail("interleaved cleanup unmap failed");
}

static void
test_lifecycle(void)
{
#ifdef ARCH_LOONGARCH
  uint64 pa = 0x1fe001e0UL;
  uint64 sz = 8;
#else
  uint64 pa = 0x10001000UL;
  uint64 sz = 4096;
#endif
  int st = 0;

  // 1. exit() with active mapping (no explicit dvmunmap)
  int pid = fork();
  if(pid < 0)
    fail("fork for exit test failed");
  if(pid == 0){
    uint64 va = dvmmap(pa, sz);
    if(va == MAP_FAILED)
      exit(2);
    volatile uchar b = *(volatile uchar *)va;
    (void)b;
    exit(0);
  }
  if(wait(&st) != pid || st != 0)
    fail("child exit with active devmap failed");

  // 2. fork() must not inherit parent's device mapping
  uint64 pva = dvmmap(pa, sz);
  if(pva == MAP_FAILED)
    fail("parent dvmmap failed");
  pid = fork();
  if(pid < 0)
    fail("fork for inherit test failed");
  if(pid == 0){
    if(dvmunmap(pva, sz) != -1)
      exit(3);
    exit(0);
  }
  if(wait(&st) != pid || st != 0)
    fail("child inherit test failed");
  if(dvmunmap(pva, sz) != 0)
    fail("parent dvmunmap after fork failed");

  // 3. exec() with active mapping must clean old pagetable cleanly
  pid = fork();
  if(pid < 0)
    fail("fork for exec test failed");
  if(pid == 0){
    uint64 va = dvmmap(pa, sz);
    if(va == MAP_FAILED)
      exit(4);
    char *argv[] = { "dvmmaptest", "--exec-ok", 0 };
    exec("dvmmaptest", argv);
    exit(5);
  }
  if(wait(&st) != pid || st != 0)
    fail("child exec with active devmap failed");
}

int
main(int argc, char *argv[])
{
  if(argc == 2 && strcmp(argv[1], "--exec-ok") == 0){
    exit(0);
  }

  test_hw_read_and_unmap();
  test_invalid_args();
  test_slots_and_reuse();
  test_lifecycle();

  printf("dvmmaptest: ALL_OK\n");
  exit(0);
}

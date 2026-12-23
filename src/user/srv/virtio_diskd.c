// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space VirtIO block driver (virtio_diskd).
//
// Cache-free pure block I/O service:
//   - Discovers hardware transport (VirtIO-MMIO v2 or VirtIO-PCI Modern) via
//     devinfo(dev_id, &info), with zero compile-time architecture conditionals.
//   - Maps MMIO / PCI BAR windows via dvmmap() and allocates pinned DMA pages
//     via pmem_alloc() (respecting page-wise non-contiguity via scatter-gather).
//   - Receives interrupts via irq_bind()/irq_enable()/irq_ack() and performs a
//     user-space post-irq_ack() used-ring recheck.
//   - Serves concurrent BLK_OP_READ / BLK_OP_WRITE IPC requests using deferred
//     rcvid replies and zero-bounce-copy ipc_grant_read()/ipc_grant_write().
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "kernel/include/ipc.h"
#include "kernel/include/devdrv.h"
#include "abi/blk_abi.h"
#include "user/lib/user.h"
#include "user/lib/ipc_loop.h"

#define PGSIZE               4096UL
#define MAP_FAILED           ((uint64)-1)
#define BLK_IRQ_NOTIFY_BIT   (1ULL << 1)

// VirtQueue parameters (64 descriptors fit easily in one 4 KiB page;
// MAX_WAITERS is a power of 2 >= NPROC so unsigned ring wraparound stays exact).
#define VQ_NUM               64
#define MAX_INFLIGHT         8
#define PAGES_PER_SLOT       2   // 2 * 4 KiB = 8 KiB == BLK_MAX_IO_BLOCKS * BLK_BSIZE
#define MAX_WAITERS          128

_Static_assert(MAX_WAITERS >= NPROC, "MAX_WAITERS must accommodate NPROC");
_Static_assert((MAX_WAITERS & (MAX_WAITERS - 1)) == 0,
               "MAX_WAITERS must be a power of two");

// VirtIO MMIO v2 register offsets
#define VMMIO_MAGIC_VALUE         0x000
#define VMMIO_VERSION             0x004
#define VMMIO_DEVICE_ID           0x008
#define VMMIO_VENDOR_ID           0x00c
#define VMMIO_DEVICE_FEATURES     0x010
#define VMMIO_DEVICE_FEATURES_SEL 0x014
#define VMMIO_DRIVER_FEATURES     0x020
#define VMMIO_DRIVER_FEATURES_SEL 0x024
#define VMMIO_QUEUE_SEL           0x030
#define VMMIO_QUEUE_NUM_MAX       0x034
#define VMMIO_QUEUE_NUM           0x038
#define VMMIO_QUEUE_READY         0x044
#define VMMIO_QUEUE_NOTIFY        0x050
#define VMMIO_INTERRUPT_STATUS    0x060
#define VMMIO_INTERRUPT_ACK       0x064
#define VMMIO_STATUS              0x070
#define VMMIO_QUEUE_DESC_LOW      0x080
#define VMMIO_QUEUE_DESC_HIGH     0x084
#define VMMIO_DRIVER_DESC_LOW     0x090
#define VMMIO_DRIVER_DESC_HIGH    0x094
#define VMMIO_DEVICE_DESC_LOW     0x0a0
#define VMMIO_DEVICE_DESC_HIGH    0x0a4
#define VMMIO_CONFIG              0x100

// VirtIO status bits & feature bits
#define VIRTIO_S_ACKNOWLEDGE      1
#define VIRTIO_S_DRIVER           2
#define VIRTIO_S_DRIVER_OK        4
#define VIRTIO_S_FEATURES_OK      8
#define VIRTIO_F_VERSION_1        32

// VirtQueue descriptor flags
#define VRING_DESC_F_NEXT         1
#define VRING_DESC_F_WRITE        2

// VirtIO block request types
#define VIRTIO_BLK_T_IN           0
#define VIRTIO_BLK_T_OUT          1

// PCI configuration space & VirtIO PCI capability constants
#define PCI_VENDOR_ID             0x00
#define PCI_DEVICE_ID             0x02
#define PCI_COMMAND               0x04
#define PCI_STATUS                0x06
#define PCI_BAR0                  0x10
#define PCI_CAPABILITY_LIST       0x34

#define PCI_STATUS_CAP_LIST       0x10

#define PCI_CMD_IO                0x1
#define PCI_CMD_MEMORY            0x2
#define PCI_CMD_MASTER            0x4

#define PCI_VENDOR_VIRTIO         0x1af4
#define PCI_DEVICE_VIRTIO_BLK     0x1042

#define PCI_CAP_ID_VNDR           0x09
#define VPCI_CAP_COMMON_CFG       1
#define VPCI_CAP_NOTIFY_CFG       2
#define VPCI_CAP_ISR_CFG          3
#define VPCI_CAP_DEVICE_CFG       4

struct virtq_desc {
  uint64 addr;
  uint32 len;
  uint16 flags;
  uint16 next;
};

struct virtq_avail {
  uint16 flags;
  uint16 idx;
  uint16 ring[VQ_NUM];
  uint16 unused;
};

struct virtq_used_elem {
  uint32 id;
  uint32 len;
};

struct virtq_used {
  uint16 flags;
  uint16 idx;
  struct virtq_used_elem ring[VQ_NUM];
};

struct virtio_blk_req {
  uint32 type;
  uint32 reserved;
  uint64 sector;
};

struct vpci_common_cfg {
  uint32 device_feature_select;
  uint32 device_feature;
  uint32 driver_feature_select;
  uint32 driver_feature;
  uint16 msix_config;
  uint16 num_queues;
  uint8  device_status;
  uint8  config_generation;
  uint16 queue_select;
  uint16 queue_size;
  uint16 queue_msix_vector;
  uint16 queue_enable;
  uint16 queue_notify_off;
  uint32 queue_desc_lo;
  uint32 queue_desc_hi;
  uint32 queue_driver_lo;
  uint32 queue_driver_hi;
  uint32 queue_device_lo;
  uint32 queue_device_hi;
};

// All control headers & status bytes fit inside one pinned 4 KiB page.
struct blk_meta_page {
  struct virtio_blk_req reqs[MAX_INFLIGHT];
  volatile uchar status[MAX_INFLIGHT];
};

struct inflight_slot {
  int    active;
  int    is_write;
  uint64 rcvid;
  uint32 nbytes;
  uint16 head_desc;
};

struct pending_req {
  uint64 rcvid;
  uint64 tag;
  uint64 blockno;
  uint64 nblocks;
  uint64 badge;
};

// Driver runtime state
static int    recv_cap;
static int    dev_id;
static int    blk_irq;
static uint32 bus_type;
static uint64 disk_blocks;  // total capacity in BLK_BSIZE blocks

// MMIO transport handle
static volatile uint32 *mmio_base;

// PCI transport handles
static uint64 ecam_va;
static uint   pci_devno;
static uint64 bar_pa[6];
static uint64 bar_sz[6];
static uint64 bar_va[6];
static volatile struct vpci_common_cfg *pci_common;
static volatile uint16 *pci_notify;
static volatile uint8  *pci_isr;
static volatile uint32 *pci_devcfg;
static uint32 pci_notify_mult;
static uint64 pci_notify_limit;

// Pinned DMA memory regions (each ring is 1 single page; iobuf pool spans
// multiple pages that are virtually contiguous but NOT physically contiguous).
static struct virtq_desc  *vq_desc;
static struct virtq_avail *vq_avail;
static volatile struct virtq_used *vq_used;
static struct blk_meta_page *meta_page;
static uchar  *iobuf_va;

static uint64 desc_pa;
static uint64 avail_pa;
static uint64 used_pa;
static uint64 meta_pa;
static uint64 iobuf_pas[MAX_INFLIGHT * PAGES_PER_SLOT];

static uchar  desc_free[VQ_NUM];
static uint16 used_idx;
static int    desc_to_slot[VQ_NUM];
static struct inflight_slot slots[MAX_INFLIGHT];

static struct pending_req waiters[MAX_WAITERS];
static uint waiter_r;
static uint waiter_w;

// ---- MMIO helpers ----

static inline uint32
mmio_r32(uint32 off)
{
  return mmio_base[off / 4];
}

static inline void
mmio_w32(uint32 off, uint32 val)
{
  mmio_base[off / 4] = val;
}

// ---- PCI ECAM helpers ----

static inline uint64
pci_cfg_va(uint dev, uint off)
{
  return ecam_va + ((uint64)dev << 15) + off;
}

static inline uint8
pci_r8(uint dev, uint off)
{
  return *(volatile uint8 *)pci_cfg_va(dev, off);
}

static inline uint16
pci_r16(uint dev, uint off)
{
  return *(volatile uint16 *)pci_cfg_va(dev, off);
}

static inline uint32
pci_r32(uint dev, uint off)
{
  return *(volatile uint32 *)pci_cfg_va(dev, off);
}

static inline void
pci_w16(uint dev, uint off, uint16 v)
{
  *(volatile uint16 *)pci_cfg_va(dev, off) = v;
}

static inline void
pci_w32(uint dev, uint off, uint32 v)
{
  *(volatile uint32 *)pci_cfg_va(dev, off) = v;
}

static uint64
align_up(uint64 v, uint64 align)
{
  return (v + align - 1) & ~(align - 1);
}

static void
write_reg64_split(volatile uint32 *lo, volatile uint32 *hi, uint64 val)
{
  *lo = (uint32)val;
  *hi = (uint32)(val >> 32);
  io_fence();
}

// ---- Transport-independent VirtIO ops ----

static uint8
vt_get_status(void)
{
  io_fence();
  if(bus_type == DEV_BUS_PCI)
    return pci_common->device_status;
  return (uint8)mmio_r32(VMMIO_STATUS);
}

static void
vt_set_status(uint8 status)
{
  io_fence();
  if(bus_type == DEV_BUS_PCI)
    pci_common->device_status = status;
  else
    mmio_w32(VMMIO_STATUS, status);
  io_fence();
}

static uint64
vt_get_features(void)
{
  uint64 f;
  if(bus_type == DEV_BUS_PCI){
    pci_common->device_feature_select = 0;
    io_fence();
    f = pci_common->device_feature;
    pci_common->device_feature_select = 1;
    io_fence();
    f |= ((uint64)pci_common->device_feature) << 32;
    return f;
  }
  mmio_w32(VMMIO_DEVICE_FEATURES_SEL, 0);
  io_fence();
  f = mmio_r32(VMMIO_DEVICE_FEATURES);
  mmio_w32(VMMIO_DEVICE_FEATURES_SEL, 1);
  io_fence();
  f |= ((uint64)mmio_r32(VMMIO_DEVICE_FEATURES)) << 32;
  return f;
}

static void
vt_set_features(uint64 f)
{
  if(bus_type == DEV_BUS_PCI){
    pci_common->driver_feature_select = 0;
    io_fence();
    pci_common->driver_feature = (uint32)f;
    pci_common->driver_feature_select = 1;
    io_fence();
    pci_common->driver_feature = (uint32)(f >> 32);
    io_fence();
    return;
  }
  mmio_w32(VMMIO_DRIVER_FEATURES_SEL, 0);
  io_fence();
  mmio_w32(VMMIO_DRIVER_FEATURES, (uint32)f);
  mmio_w32(VMMIO_DRIVER_FEATURES_SEL, 1);
  io_fence();
  mmio_w32(VMMIO_DRIVER_FEATURES, (uint32)(f >> 32));
  io_fence();
}

static int
vt_setup_queue0(void)
{
  if(bus_type == DEV_BUS_PCI){
    pci_common->queue_select = 0;
    io_fence();
    if(pci_common->queue_enable)
      pci_common->queue_enable = 0;
    uint16 max = pci_common->queue_size;
    if(max < VQ_NUM)
      return -1;
    pci_common->queue_size = VQ_NUM;
    io_fence();
    write_reg64_split(&pci_common->queue_desc_lo, &pci_common->queue_desc_hi, desc_pa);
    write_reg64_split(&pci_common->queue_driver_lo, &pci_common->queue_driver_hi, avail_pa);
    write_reg64_split(&pci_common->queue_device_lo, &pci_common->queue_device_hi, used_pa);
    pci_common->queue_msix_vector = 0xffff;
    pci_common->queue_enable = 1;
    io_fence();
    return 0;
  }

  mmio_w32(VMMIO_QUEUE_SEL, 0);
  io_fence();
  if(mmio_r32(VMMIO_QUEUE_READY) != 0)
    return -1;
  uint32 max = mmio_r32(VMMIO_QUEUE_NUM_MAX);
  if(max < VQ_NUM)
    return -1;
  mmio_w32(VMMIO_QUEUE_NUM, VQ_NUM);
  mmio_w32(VMMIO_QUEUE_DESC_LOW, (uint32)desc_pa);
  mmio_w32(VMMIO_QUEUE_DESC_HIGH, (uint32)(desc_pa >> 32));
  mmio_w32(VMMIO_DRIVER_DESC_LOW, (uint32)avail_pa);
  mmio_w32(VMMIO_DRIVER_DESC_HIGH, (uint32)(avail_pa >> 32));
  mmio_w32(VMMIO_DEVICE_DESC_LOW, (uint32)used_pa);
  mmio_w32(VMMIO_DEVICE_DESC_HIGH, (uint32)(used_pa >> 32));
  io_fence();
  mmio_w32(VMMIO_QUEUE_READY, 1);
  io_fence();
  return 0;
}

static uint64
vt_read_capacity_sectors(void)
{
  uint64 lo, hi;
  io_fence();
  if(bus_type == DEV_BUS_PCI){
    lo = pci_devcfg[0];
    hi = pci_devcfg[1];
  } else {
    lo = mmio_r32(VMMIO_CONFIG);
    hi = mmio_r32(VMMIO_CONFIG + 4);
  }
  return lo | (hi << 32);
}

static void
vt_notify_queue0(void)
{
  io_fence();
  if(bus_type == DEV_BUS_PCI){
    pci_common->queue_select = 0;
    io_fence();
    uint16 off = pci_common->queue_notify_off;
    uint64 noff = (uint64)off * (uint64)pci_notify_mult;
    if(noff + sizeof(uint16) > pci_notify_limit)
      return;
    *(volatile uint16 *)((uint64)pci_notify + noff) = 0;
  } else {
    mmio_w32(VMMIO_QUEUE_NOTIFY, 0);
  }
  io_fence();
}

static void
vt_intr_ack(void)
{
  if(bus_type == DEV_BUS_PCI){
    (void)*pci_isr;
  } else {
    uint32 st = mmio_r32(VMMIO_INTERRUPT_STATUS);
    mmio_w32(VMMIO_INTERRUPT_ACK, st & 0x3U);
  }
  io_fence();
}

// ---- PCI transport initialization ----

static uint64
pci_map_bar_cap(uint8 bar, uint32 off, uint64 size)
{
  if(bar >= 6 || bar_pa[bar] == 0 || bar_sz[bar] == 0)
    return 0;
  if(size == 0 || size > bar_sz[bar] || (uint64)off > bar_sz[bar] - size)
    return 0;
  if(bar_va[bar] == 0){
    uint64 va = dvmmap(bar_pa[bar], bar_sz[bar]);
    if(va == MAP_FAILED)
      return 0;
    bar_va[bar] = va;
  }
  return bar_va[bar] + off;
}

static int
pci_bar_overlaps(int upto, uint64 base, uint64 sz)
{
  for(int j = 0; j < upto; j++){
    if(bar_sz[j] == 0)
      continue;
    if(base < bar_pa[j] + bar_sz[j] && bar_pa[j] < base + sz)
      return 1;
  }
  return 0;
}

static int
init_pci_transport(const struct dev_info *info)
{
  ecam_va = dvmmap(info->pa, info->size);
  if(ecam_va == MAP_FAILED)
    return -1;

  // Locate the instance-th VirtIO block PCI device on bus 0.
  int found = 0;
  uint32 seen = 0;
  for(uint dev = 0; dev < 32; dev++){
    uint16 vendor = pci_r16(dev, PCI_VENDOR_ID);
    uint16 device = pci_r16(dev, PCI_DEVICE_ID);
    if(vendor == PCI_VENDOR_VIRTIO && device == PCI_DEVICE_VIRTIO_BLK){
      if(seen == info->instance){
        pci_devno = dev;
        found = 1;
        break;
      }
      seen++;
    }
  }
  if(!found)
    return -1;

  // Disable PCI decoding and Bus Master before probing BAR sizes (TRAP-07).
  pci_w16(pci_devno, PCI_COMMAND, 0);
  io_fence();

  uint64 win_base = info->mmio_pa;
  uint64 win_limit = info->mmio_pa + info->mmio_size;
  uint64 next_mmio = win_base;

  for(int i = 0; i < 6; i++){
    uint off = PCI_BAR0 + (uint)i * 4;
    uint32 old = pci_r32(pci_devno, off);

    pci_w32(pci_devno, off, 0xffffffffU);
    uint32 low = pci_r32(pci_devno, off);
    pci_w32(pci_devno, off, old);

    if(low == 0 || low == 0xffffffffU)
      continue;
    if(low & 0x1U)
      continue;  // skip I/O BARs

    int type = (int)((low >> 1) & 0x3U);
    if(type == 0x2 && i + 1 < 6){
      uint32 oldhi = pci_r32(pci_devno, off + 4);
      pci_w32(pci_devno, off + 4, 0xffffffffU);
      uint32 high = pci_r32(pci_devno, off + 4);
      pci_w32(pci_devno, off + 4, oldhi);

      uint64 mask = ((uint64)high << 32) | (low & ~0xfU);
      uint64 sz = (uint64)(0 - mask);
      if(sz == 0)
        continue;
      uint64 map_sz = align_up(sz, PGSIZE);
      uint64 existing = ((uint64)oldhi << 32) | (old & ~0xfU);
      uint64 addr;
      if(existing >= win_base && existing + map_sz >= existing &&
         existing + map_sz <= win_limit && (existing & (map_sz - 1)) == 0 &&
         !pci_bar_overlaps(i, existing, map_sz)){
        addr = existing;
        if(addr + map_sz > next_mmio)
          next_mmio = addr + map_sz;
      } else {
        addr = align_up(next_mmio, map_sz);
        if(addr < next_mmio || addr + map_sz < addr || addr + map_sz > win_limit)
          return -1;
        next_mmio = addr + map_sz;
        pci_w32(pci_devno, off, (uint32)addr);
        pci_w32(pci_devno, off + 4, (uint32)(addr >> 32));
      }
      bar_pa[i] = addr;
      bar_sz[i] = map_sz;
      i++;
    } else {
      uint32 mask = low & ~0xfU;
      uint64 sz = (uint32)(0 - mask);
      if(sz == 0)
        continue;
      uint64 map_sz = align_up(sz, PGSIZE);
      uint64 existing = old & ~0xfU;
      uint64 addr;
      if(existing >= win_base && existing + map_sz >= existing &&
         existing + map_sz <= win_limit && (existing & (map_sz - 1)) == 0 &&
         !pci_bar_overlaps(i, existing, map_sz)){
        addr = existing;
        if(addr + map_sz > next_mmio)
          next_mmio = addr + map_sz;
      } else {
        addr = align_up(next_mmio, map_sz);
        if(addr < next_mmio || addr + map_sz < addr || addr + map_sz > win_limit)
          return -1;
        next_mmio = addr + map_sz;
        pci_w32(pci_devno, off, (uint32)addr);
      }
      bar_pa[i] = addr;
      bar_sz[i] = map_sz;
    }
  }

  // Parse VirtIO PCI capabilities with bounded traversal and BAR size checks.
  if((pci_r16(pci_devno, PCI_STATUS) & PCI_STATUS_CAP_LIST) == 0)
    return -1;
  uint cap = (uint)(pci_r8(pci_devno, PCI_CAPABILITY_LIST) & ~3U);
  for(int steps = 0; cap != 0 && steps < 48; steps++){
    if(cap < 0x40 || cap + 2 > 256)
      break;
    uint8 id = pci_r8(pci_devno, cap);
    uint next = (uint)(pci_r8(pci_devno, cap + 1) & ~3U);
    if(id == PCI_CAP_ID_VNDR && cap + 16 <= 256){
      uint8 cfg_type = pci_r8(pci_devno, cap + 3);
      uint8 bar = pci_r8(pci_devno, cap + 4);
      uint32 offset = pci_r32(pci_devno, cap + 8);
      if(cfg_type == VPCI_CAP_COMMON_CFG){
        pci_common = (volatile struct vpci_common_cfg *)
          pci_map_bar_cap(bar, offset, sizeof(struct vpci_common_cfg));
      } else if(cfg_type == VPCI_CAP_NOTIFY_CFG && cap + 20 <= 256){
        uint64 nva = pci_map_bar_cap(bar, offset, sizeof(uint16));
        if(nva != 0){
          pci_notify = (volatile uint16 *)nva;
          pci_notify_mult = pci_r32(pci_devno, cap + 16);
          pci_notify_limit = bar_sz[bar] - offset;
        }
      } else if(cfg_type == VPCI_CAP_ISR_CFG){
        pci_isr = (volatile uint8 *)pci_map_bar_cap(bar, offset, sizeof(uint8));
      } else if(cfg_type == VPCI_CAP_DEVICE_CFG){
        pci_devcfg = (volatile uint32 *)pci_map_bar_cap(bar, offset, sizeof(uint64));
      }
    }
    cap = next;
  }

  if(!pci_common || !pci_notify || !pci_isr || !pci_devcfg)
    return -1;

  // Enable target BAR decoding only; keep PCI_CMD_MASTER disabled until VirtIO
  // reset completes and fresh DMA ring addresses are programmed.
  pci_w16(pci_devno, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_MEMORY);
  io_fence();
  return 0;
}

static int
init_mmio_transport(const struct dev_info *info)
{
  uint64 va = dvmmap(info->pa, info->size);
  if(va == MAP_FAILED)
    return -1;
  mmio_base = (volatile uint32 *)va;

  if(mmio_r32(VMMIO_MAGIC_VALUE) != 0x74726976U ||
     mmio_r32(VMMIO_VERSION) != 2U ||
     mmio_r32(VMMIO_DEVICE_ID) != 2U ||
     mmio_r32(VMMIO_VENDOR_ID) != 0x554d4551U){
    return -1;
  }
  return 0;
}

// ---- VirtQueue descriptor management ----

static int
alloc_desc(void)
{
  for(int i = 0; i < VQ_NUM; i++){
    if(desc_free[i]){
      desc_free[i] = 0;
      return i;
    }
  }
  return -1;
}

static void
free_desc(int i)
{
  vq_desc[i].addr = 0;
  vq_desc[i].len = 0;
  vq_desc[i].flags = 0;
  vq_desc[i].next = 0;
  desc_free[i] = 1;
}

static void
free_chain(int head)
{
  int i = head;
  for(int steps = 0; steps < VQ_NUM; steps++){
    if(i < 0 || i >= VQ_NUM)
      break;
    uint16 flags = vq_desc[i].flags;
    uint16 nxt = vq_desc[i].next;
    free_desc(i);
    if((flags & VRING_DESC_F_NEXT) == 0)
      break;
    i = (int)nxt;
  }
}

static int
alloc_n_desc(int n, int *idx)
{
  for(int i = 0; i < n; i++){
    idx[i] = alloc_desc();
    if(idx[i] < 0){
      for(int j = 0; j < i; j++)
        free_desc(idx[j]);
      return -1;
    }
  }
  return 0;
}

static int
alloc_slot(void)
{
  for(int s = 0; s < MAX_INFLIGHT; s++){
    if(!slots[s].active)
      return s;
  }
  return -1;
}

static struct ipc_loop srv_loop;

static void
reply_status(uint64 rcvid, int status)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  ipc_loop_reply(&srv_loop, rcvid, &rep);
}

// Submit one validated block read/write request onto a free inflight slot.
static void
submit_slot(int s, uint64 rcvid, int is_write, uint64 blockno, uint64 nblocks)
{
  uint32 nbytes = (uint32)(nblocks * BLK_BSIZE);
  uchar *slot_va = iobuf_va + (uint64)s * PAGES_PER_SLOT * PGSIZE;

  if(is_write){
    if(ipc_grant_read(rcvid, 0, slot_va, 0, nbytes) != EIPC_OK){
      reply_status(rcvid, -1);
      return;
    }
  }

  // Scatter-gather across per-page bus PAs (pmem_alloc pages are NOT
  // guaranteed to be physically contiguous across pages).
  int ndata = (nbytes > PGSIZE) ? 2 : 1;
  int ndesc = ndata + 2;  // header + data page(s) + 1-byte status
  int idx[4];
  if(alloc_n_desc(ndesc, idx) < 0){
    reply_status(rcvid, EIPC_BUSY);
    return;
  }

  struct virtio_blk_req *hdr = &meta_page->reqs[s];
  hdr->type = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
  hdr->reserved = 0;
  hdr->sector = blockno * (BLK_BSIZE / BLK_SECTOR_SIZE);

  uint64 hdr_off = (uint64)((uchar *)hdr - (uchar *)meta_page);
  uint64 st_off = (uint64)((uchar *)&meta_page->status[s] - (uchar *)meta_page);
  meta_page->status[s] = 0xff;

  vq_desc[idx[0]].addr = meta_pa + hdr_off;
  vq_desc[idx[0]].len = sizeof(struct virtio_blk_req);
  vq_desc[idx[0]].flags = VRING_DESC_F_NEXT;
  vq_desc[idx[0]].next = (uint16)idx[1];

  uint16 data_flags = is_write ? 0 : VRING_DESC_F_WRITE;
  if(ndata == 1){
    vq_desc[idx[1]].addr = iobuf_pas[s * PAGES_PER_SLOT];
    vq_desc[idx[1]].len = nbytes;
    vq_desc[idx[1]].flags = data_flags | VRING_DESC_F_NEXT;
    vq_desc[idx[1]].next = (uint16)idx[2];

    vq_desc[idx[2]].addr = meta_pa + st_off;
    vq_desc[idx[2]].len = 1;
    vq_desc[idx[2]].flags = VRING_DESC_F_WRITE;
    vq_desc[idx[2]].next = 0;
  } else {
    vq_desc[idx[1]].addr = iobuf_pas[s * PAGES_PER_SLOT];
    vq_desc[idx[1]].len = PGSIZE;
    vq_desc[idx[1]].flags = data_flags | VRING_DESC_F_NEXT;
    vq_desc[idx[1]].next = (uint16)idx[2];

    vq_desc[idx[2]].addr = iobuf_pas[s * PAGES_PER_SLOT + 1];
    vq_desc[idx[2]].len = nbytes - PGSIZE;
    vq_desc[idx[2]].flags = data_flags | VRING_DESC_F_NEXT;
    vq_desc[idx[2]].next = (uint16)idx[3];

    vq_desc[idx[3]].addr = meta_pa + st_off;
    vq_desc[idx[3]].len = 1;
    vq_desc[idx[3]].flags = VRING_DESC_F_WRITE;
    vq_desc[idx[3]].next = 0;
  }

  slots[s].active = 1;
  slots[s].is_write = is_write;
  slots[s].rcvid = rcvid;
  slots[s].nbytes = nbytes;
  slots[s].head_desc = (uint16)idx[0];
  desc_to_slot[idx[0]] = s;

  vq_avail->ring[vq_avail->idx % VQ_NUM] = (uint16)idx[0];
  io_fence();
  vq_avail->idx += 1;
  io_fence();
  vt_notify_queue0();
}

static void
pump_waiters(void)
{
  while(waiter_r != waiter_w){
    int s = alloc_slot();
    if(s < 0)
      break;
    struct pending_req pr = waiters[waiter_r++ % MAX_WAITERS];
    submit_slot(s, pr.rcvid, pr.tag == BLK_OP_WRITE, pr.blockno, pr.nblocks);
  }
}

static void
drain_used_ring(void)
{
  io_fence();
  while(used_idx != vq_used->idx){
    io_fence();
    uint32 id = vq_used->ring[used_idx % VQ_NUM].id;
    used_idx += 1;

    if(id >= VQ_NUM)
      continue;
    int s = desc_to_slot[id];
    if(s < 0 || s >= MAX_INFLIGHT || !slots[s].active)
      continue;

    struct inflight_slot done = slots[s];
    uchar st = meta_page->status[s];

    desc_to_slot[id] = -1;
    slots[s].active = 0;
    free_chain(done.head_desc);

    int rep_status = -1;
    if(st == 0){
      if(done.is_write){
        rep_status = (int)done.nbytes;
      } else {
        uchar *slot_va = iobuf_va + (uint64)s * PAGES_PER_SLOT * PGSIZE;
        if(ipc_grant_write(done.rcvid, 0, 0, slot_va, done.nbytes) == EIPC_OK)
          rep_status = (int)done.nbytes;
      }
    }
    reply_status(done.rcvid, rep_status);
    pump_waiters();
  }
}

static void
service_blk_irq(void)
{
  vt_intr_ack();
  drain_used_ring();
  irq_ack(blk_irq, recv_cap);

  // User-space post-ACK recheck (mirrors uartd): catch any completion that
  // arrived between draining the used ring and completing the IRQ controller.
  io_fence();
  if(used_idx != vq_used->idx){
    vt_intr_ack();
    drain_used_ring();
  }
}

static int
init_blk_hw(void)
{
  struct dev_info info;
  if(devinfo(dev_id, &info) < 0)
    return -1;

  bus_type = info.bus_type;
  blk_irq = info.irq;

  if(bus_type == DEV_BUS_PCI){
    if(init_pci_transport(&info) < 0)
      return -1;
  } else if(bus_type == DEV_BUS_MMIO){
    if(init_mmio_transport(&info) < 0)
      return -1;
  } else {
    return -1;
  }

  // Reset VirtIO device immediately (while PCI_CMD_MASTER is still gated off
  // on PCI) so stale queue state from a previous driver instance is cleared
  // before allocating or programming fresh DMA buffers.
  vt_set_status(0);
  while(vt_get_status() != 0)
    ;

  // Allocate pinned DMA pages (each queue ring = 1 page; iobuf pool = 8 pages,
  // physically non-contiguous across pages and tracked per-page in iobuf_pas[]).
  uint64 va;
  va = pmem_alloc(1, &desc_pa);
  if(va == MAP_FAILED)
    return -1;
  vq_desc = (struct virtq_desc *)va;

  va = pmem_alloc(1, &avail_pa);
  if(va == MAP_FAILED)
    return -1;
  vq_avail = (struct virtq_avail *)va;

  va = pmem_alloc(1, &used_pa);
  if(va == MAP_FAILED)
    return -1;
  vq_used = (volatile struct virtq_used *)va;

  va = pmem_alloc(1, &meta_pa);
  if(va == MAP_FAILED)
    return -1;
  meta_page = (struct blk_meta_page *)va;

  va = pmem_alloc(MAX_INFLIGHT * PAGES_PER_SLOT, iobuf_pas);
  if(va == MAP_FAILED)
    return -1;
  iobuf_va = (uchar *)va;

  uint8 status = VIRTIO_S_ACKNOWLEDGE;
  vt_set_status(status);
  status |= VIRTIO_S_DRIVER;
  vt_set_status(status);

  // Negotiate minimal clean feature set (VirtIO 1.0+ version bit only).
  uint64 dev_feat = vt_get_features();
  uint64 drv_feat = dev_feat & (1ULL << VIRTIO_F_VERSION_1);
  vt_set_features(drv_feat);

  status |= VIRTIO_S_FEATURES_OK;
  vt_set_status(status);
  if((vt_get_status() & VIRTIO_S_FEATURES_OK) == 0)
    return -1;

  if(vt_setup_queue0() < 0)
    return -1;

  uint64 cap_sectors = vt_read_capacity_sectors();
  disk_blocks = cap_sectors / (BLK_BSIZE / BLK_SECTOR_SIZE);
  if(disk_blocks == 0)
    return -1;

  for(int i = 0; i < VQ_NUM; i++){
    desc_free[i] = 1;
    desc_to_slot[i] = -1;
  }
  used_idx = 0;

  if(irq_bind(blk_irq, recv_cap, BLK_IRQ_NOTIFY_BIT) != EIPC_OK)
    return -1;
  if(irq_enable(blk_irq, recv_cap) != EIPC_OK)
    return -1;

  if(bus_type == DEV_BUS_PCI){
    pci_w16(pci_devno, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_MEMORY | PCI_CMD_MASTER);
    io_fence();
  }

  status |= VIRTIO_S_DRIVER_OK;
  vt_set_status(status);
  return 0;
}

static int
resolve_volume(uint64 badge, uint64 *base_out, uint64 *size_out)
{
  uint64 base = 0;
  uint64 size = 0;

  if(badge == 0){
    return EIPC_PERM;
  } else if(badge == BLK_VOL_RAW){
    base = 0;
    size = disk_blocks;
  } else if(badge == BLK_VOL_XV6){
    if(disk_blocks < FSSIZE)
      return EIPC_INVAL;
    base = 0;
    size = FSSIZE;
  } else if(badge == BLK_VOL_EXT2){
    if(disk_blocks < (uint64)FSSIZE + EXT2SIZE)
      return EIPC_INVAL;
    base = FSSIZE;
    size = EXT2SIZE;
  } else if(badge == BLK_VOL_FAT32){
    if(disk_blocks <= FAT32START)
      return EIPC_INVAL;
    base = FAT32START;
    size = disk_blocks - FAT32START;
  } else {
    return EIPC_PERM;
  }

  *base_out = base;
  *size_out = size;
  return EIPC_OK;
}

static void
handle_io_req(const struct ipc_request_msg *req)
{
  uint64 vol_base = 0, vol_size = 0;
  int vrc = resolve_volume(req->badge, &vol_base, &vol_size);
  if(vrc != EIPC_OK){
    reply_status(req->rcvid, vrc);
    return;
  }

  int is_write = (req->tag == BLK_OP_WRITE);
  uint64 blockno = req->data[0];
  uint64 nblocks = req->data[1];

  if(nblocks == 0 || nblocks > BLK_MAX_IO_BLOCKS){
    reply_status(req->rcvid, EIPC_INVAL);
    return;
  }
  if(blockno >= vol_size || nblocks > vol_size - blockno){
    reply_status(req->rcvid, EIPC_INVAL);
    return;
  }
  uint64 phys_blockno = vol_base + blockno;

  uint32 nbytes = (uint32)(nblocks * BLK_BSIZE);
  uint16 need_flag = is_write ? IPC_GRANT_R : IPC_GRANT_W;
  if((req->grant_flags[0] & need_flag) == 0 || req->grant_len[0] < nbytes){
    reply_status(req->rcvid, EIPC_INVAL);
    return;
  }

  int s = alloc_slot();
  if(s >= 0){
    submit_slot(s, req->rcvid, is_write, phys_blockno, nblocks);
    return;
  }

  if(waiter_w - waiter_r >= MAX_WAITERS){
    reply_status(req->rcvid, EIPC_BUSY);
    return;
  }
  struct pending_req *pr = &waiters[waiter_w++ % MAX_WAITERS];
  pr->rcvid = req->rcvid;
  pr->tag = req->tag;
  pr->blockno = phys_blockno;
  pr->nblocks = nblocks;
  pr->badge = req->badge;
}

int
main(int argc, char *argv[])
{
  if(argc < 2)
    exit(1);

  recv_cap = ipc_cap_find(CAP_NAME_SELF);
  if(recv_cap < 0)
    exit(1);
  dev_id = atoi(argv[1]);

  if(init_blk_hw() < 0)
    exit(1);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & BLK_IRQ_NOTIFY_BIT)
        service_blk_irq();
      continue;
    }

    if(req.tag == BLK_OP_PING){
      if(req.rcvid != 0)
        reply_status(req.rcvid, 0);
    } else if(req.tag == BLK_OP_INFO){
      if(req.rcvid != 0){
        struct ipc_reply_msg rep;
        memset(&rep, 0, sizeof(rep));
        uint64 vol_base = 0, vol_size = 0;
        int vrc = resolve_volume(req.badge, &vol_base, &vol_size);
        if(vrc != EIPC_OK){
          rep.status = vrc;
        } else {
          rep.status = 0;
          rep.data[0] = vol_size;
          rep.data[1] = BLK_BSIZE;
          rep.data[2] = BLK_MAX_IO_BLOCKS;
          rep.data[3] = req.badge;
        }
        ipc_loop_reply(&srv_loop, req.rcvid, &rep);
      }
    } else if(req.tag == BLK_OP_READ || req.tag == BLK_OP_WRITE){
      if(req.rcvid != 0)
        handle_io_req(&req);
    } else if(req.rcvid != 0){
      reply_status(req.rcvid, EIPC_INVAL);
    }
  }

  exit(0);
}

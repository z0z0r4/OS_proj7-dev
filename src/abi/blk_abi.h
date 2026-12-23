#ifndef _ABI_BLK_ABI_H_
#define _ABI_BLK_ABI_H_

// Process-local capability name for virtio_diskd endpoint
#define CAP_NAME_BLKD       "virtio_diskd"

// Logical block and hardware sector sizes (bytes)
#define BLK_BSIZE           1024U
#define BLK_SECTOR_SIZE     512U

// Max logical blocks per single IPC read/write RPC (8 * 1024 = 8 KiB = 2 pages,
// exercising scatter-gather DMA across non-contiguous pmem_alloc() pages).
#define BLK_MAX_IO_BLOCKS   8U

// Block driver IPC opcodes (FS service -> virtio_diskd)
//   BLK_OP_PING  : initialize hardware & verify driver ready; resp.status = 0
//   BLK_OP_INFO  : resp.data[0] = volume capacity in BLK_BSIZE blocks,
//                  resp.data[1] = BLK_BSIZE,
//                  resp.data[2] = BLK_MAX_IO_BLOCKS,
//                  resp.data[3] = volume badge / logical dev id
//   BLK_OP_READ  : req.data[0] = start blockno, req.data[1] = nblocks
//                  grant[0] (W): caller buffer (>= nblocks * BLK_BSIZE bytes)
//                  resp.status = bytes read (>= 0) or < 0 on error
//   BLK_OP_WRITE : req.data[0] = start blockno, req.data[1] = nblocks
//                  grant[0] (R): caller buffer (>= nblocks * BLK_BSIZE bytes)
//                  resp.status = bytes written (>= 0) or < 0 on error
#define BLK_OP_PING         1
#define BLK_OP_INFO         2
#define BLK_OP_READ         3
#define BLK_OP_WRITE        4

// Volume badges stamped on CAP_W capabilities for partition isolation.
// Badge 0 (unbadged control/supervisor handle) is never valid for disk I/O.
#define BLK_VOL_XV6         1UL
#define BLK_VOL_EXT2        2UL
#define BLK_VOL_FAT32       3UL
#define BLK_VOL_RAW         0x524157UL

#endif // _ABI_BLK_ABI_H_

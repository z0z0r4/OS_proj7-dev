#ifndef _INCLUDE_FS_PARAM_H_
#define _INCLUDE_FS_PARAM_H_

// User-space FD table, pipe, mount, and VFS parameters
#define NOFILE              16                  // open files per process
#define NFILE              100                  // open files per system
#define NPIPE               64                  // active pipes system-wide
#define PIPESIZE           512                  // pipe ring buffer bytes
#define NINODE              64                  // maximum active inodes/nodes per FS backend
#define NVNODE             (NINODE * 3)         // maximum cached vnodes in vfsd
#define NMOUNT               8                  // maximum active mount table entries
#define NEXEC_SLOT          16                  // maximum concurrent kernel exec stream handles
#define UMOUNT_DRAIN_BUDGET 12                  // bounded open-backoff budget while draining umount
#define NDEV                10                  // maximum major device number

// Block cache, WAL redo log, and logical volume layout parameters
#define ROOTDEV              1                  // device number of file system root disk
#define EXT2DEV              2                  // logical device number of ext2 disk image
#define FAT32DEV             3                  // logical device number of fat32 disk image
#define MAXOPBLOCKS         10                  // max # of blocks any FS op writes
#define LOGBLOCKS           (MAXOPBLOCKS * 3)   // max data blocks in on-disk WAL log
#define NBUF                (LOGBLOCKS + 34)    // size of per-daemon user-space disk block cache
#define FSSIZE            4000                  // size of root xv6fs in blocks
#define EXT2SIZE          8192                  // ext2 image size in xv6 blocks
#define FAT32START          (FSSIZE + EXT2SIZE) // fat32 image start in xv6 blocks

#endif // _INCLUDE_FS_PARAM_H_

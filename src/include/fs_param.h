#ifndef _INCLUDE_FS_PARAM_H_
#define _INCLUDE_FS_PARAM_H_

// User-space VFS, FD table, block cache, and disk-partition parameters.
#define NOFILE       16                  // open files per process
#define NFILE       100                  // open files per system
#define NINODE       50                  // maximum number of active i-nodes per backend
#define NDEV         10                  // maximum major device number
#define ROOTDEV       1                  // device number of file system root disk
#define EXT2DEV       2                  // logical device number of ext2 disk image
#define EXT2SIZE   8192                  // ext2 image size in xv6 blocks
#define FAT32DEV      3                  // logical device number of fat32 disk image
#define MAXOPBLOCKS  10                  // max # of blocks any FS op writes
#define LOGBLOCKS    (MAXOPBLOCKS*3)     // max data blocks in on-disk log
#define NBUF         (LOGBLOCKS + 32)    // size of user-space disk block cache
#define FSSIZE       4000                // size of root xv6fs in blocks
#define FAT32START   (FSSIZE + EXT2SIZE) // fat32 image start in xv6 blocks

#endif // _INCLUDE_FS_PARAM_H_

#ifndef _KERNEL_KFS_TMP_H_
#define _KERNEL_KFS_TMP_H_

// Temporary raw-inode bridge commands exclusively for user-space vfsd.
// Physically isolated so it can be discarded in one piece once disk/FS
// backends move to user space.
#define KFS_OPEN   1
#define KFS_READI  2
#define KFS_WRITEI 3
#define KFS_STATI  4
#define KFS_IPUT     5
#define KFS_BIND     6
#define KFS_BIND_BLK 7
#define KFS_BIND_FS  8

#define KFS_FS_XV6   1
#define KFS_FS_EXT2  2
#define KFS_FS_FAT32 3

struct kfs_open_info {
  int   kslot;
  short type;
  short major;
};

_Static_assert(sizeof(struct kfs_open_info) == 8, "kfs_open_info must be 8 bytes");

#endif // _KERNEL_KFS_TMP_H_

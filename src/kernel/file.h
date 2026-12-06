#include "vfs.h"

#define major(dev)  ((dev) >> 16 & 0xFFFF)
#define minor(dev)  ((dev) & 0xFFFF)
#define	mkdev(m,n)  ((uint)((m)<<16| (n)))

// in-memory copy of an inode
struct inode {
  uint dev;           // Device number
  uint inum;          // Inode number
  int ref;            // Reference count
  int unhashed;       // Detached from iget() lookup (protected by itable.lock)
  struct sleeplock lock; // protects everything below here
  int valid;          // inode has been read from disk?

  enum fs_type fstype;      // file system type
  struct mount *mnt;        // mount instance
  struct inode_ops *ops;    // inode operation table

  short type;         // copy of disk inode
  short major;
  short minor;
  short nlink;
  uint size;
  uint nblocks;       // allocated fs-block count (used by ext2 for O(1) i_blocks)
  uint addrs[NDIRECT+2];   // +1: xv6 single indirect; +2: ext2 double indirect
};

#define CONSOLE 1

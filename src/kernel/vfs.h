// SPDX-License-Identifier: BSD-2-Clause
#ifndef XV6_VFS_H
#define XV6_VFS_H

#include "types.h"

struct vnode;
struct mount;
struct stat;

enum fs_type {
  FS_NONE = 0,
  FS_XV6 = 1,
  FS_EXT2,
  FS_FAT32,
};

enum mount_state {
  MOUNT_FREE = 0,
  MOUNTING,
  MOUNTED,
  MOUNT_UNMOUNTING,
};

#define NMOUNT 8

// Common VFS node. Holds ONLY cross-FS identity, reference counting,
// concurrency serialization, mount membership, basic classification, and
// an opaque pointer to the backend's private node structure.
struct vnode {
  uint dev;                  // Device number
  uint inum;                 // Node number within mount
  int ref;                   // Reference count (protected by vtable.lock)
  int unhashed;              // Detached from vget() lookup (protected by vtable.lock)
  struct sleeplock lock;     // Serializes node content & backend fs_private
  int valid;                 // Backend state loaded? (acquire/release fast path)

  struct mount *mnt;         // Mount instance
  struct vnode_ops *ops;     // Backend vnode operation table

  short type;                // T_DIR / T_FILE / T_DEVICE
  short major;               // Device major (T_DEVICE only)
  short minor;               // Device minor (T_DEVICE only)

  void *fs_private;          // Opaque filesystem-private node state
};

// Per-vnode operations. Each filesystem backend provides its own table.
//
// Locking contract:
//   - All methods (including evict()) are invoked with UNLOCKED vnode pointers.
//   - Each backend manages its own internal vlock() and transaction boundaries
//     (e.g., xv6fs WAL begin_op/end_op) strictly outside vlock().
//   - evict() is invoked exclusively by vput() when ref drops from 1 to 0 on
//     an unhashed vnode with no concurrent users; it reclaims disk resources if
//     nlink == 0 and releases the backend's fs_private slot.
struct vnode_ops {
  int  (*read)(struct vnode *vp, int user_dst, uint64 dst, uint off, uint n);
  int  (*readdir)(struct vnode *vp, int user_dst, uint64 dst, uint *off, uint n);
  int  (*write)(struct vnode *vp, int user_src, uint64 src, uint off, uint n);
  void (*stat)(struct vnode *vp, struct stat *st);
  void (*trunc)(struct vnode *vp);
  struct vnode *(*lookup)(struct vnode *dp, char *name);
  struct vnode *(*create)(struct vnode *dp, char *name, short type,
                          short major, short minor, int open_existing);
  int  (*unlink)(struct vnode *dp, char *name);
  int  (*link)(struct vnode *ip, struct vnode *dp, char *name);
  void (*evict)(struct vnode *vp);
};

// Per-filesystem operations. Each backend validates and initializes a mount.
struct fs_ops {
  int  (*mount)(struct mount *mnt);
  void (*unmount)(struct mount *mnt);
};

struct mount {
  enum mount_state state;
  int readers;               // pins pointers until vdup() completes
  enum fs_type fstype;
  uint dev;
  struct vnode *mountpoint;
  struct vnode *parent;
  struct vnode *root;
  struct fs_ops *fsops;
  struct vnode_ops *vops;
  void *fs_private;
};

#endif

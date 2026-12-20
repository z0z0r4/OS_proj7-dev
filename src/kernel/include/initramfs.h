#ifndef _KERNEL_INITRAMFS_H_
#define _KERNEL_INITRAMFS_H_

// Read-only in-memory boot archive (SVR4 'newc' 070701 cpio) descriptor.
struct initramfs_entry {
  const char  *name;
  const uchar *data;
  uint64       size;
  uint32       mode;
  uint32       ino;
};

#endif // _KERNEL_INITRAMFS_H_

// SPDX-License-Identifier: BSD-2-Clause
//
// Temporary raw-inode kernel bridge for user-space vfsd.
// Isolates all remaining in-kernel disk/inode calls behind a single
// vfsd-only syscall so kernel FD/ofile[] is completely eliminated without
// prematurely rewriting virtio_disk or disk filesystems in user space.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"
#include "kfs_tmp.h"

static struct {
  struct spinlock lock;
  struct inode *ips[NFILE];
  int owner_pid;
} kfs_table;

void
kfs_tmp_init(void)
{
  initlock(&kfs_table.lock, "kfs_tmp");
  memset(kfs_table.ips, 0, sizeof(kfs_table.ips));
  kfs_table.owner_pid = 0;
}

static int
kfs_slot_alloc(struct inode *ip)
{
  acquire(&kfs_table.lock);
  for(int i = 0; i < NFILE; i++){
    if(kfs_table.ips[i] == 0){
      kfs_table.ips[i] = ip;
      release(&kfs_table.lock);
      return i;
    }
  }
  release(&kfs_table.lock);
  return -1;
}

static struct inode *
kfs_slot_get(int slot)
{
  if(slot < 0 || slot >= NFILE)
    return 0;
  acquire(&kfs_table.lock);
  struct inode *ip = kfs_table.ips[slot];
  release(&kfs_table.lock);
  return ip;
}

static int
do_kfs_open(int caller_pid, uint64 upath, int omode, uint64 uinfo)
{
  char path[MAXPATH];
  struct proc *self = myproc();
  if(fetchstr(upath, path, MAXPATH) < 0)
    return -1;

  struct inode *caller_cwd = 0;
  if(path[0] != '/'){
    caller_cwd = proc_dup_cwd(caller_pid);
    if(caller_cwd == 0)
      return -1;
  }

  struct inode *saved_cwd = self->cwd;
  if(caller_cwd != 0)
    self->cwd = caller_cwd;

  begin_op();
  struct inode *ip = 0;
  if(omode & O_CREATE){
    ip = fs_create(path, T_FILE, 0, 0);
    if(ip == 0){
      end_op();
      self->cwd = saved_cwd;
      if(caller_cwd)
        iput(caller_cwd);
      return -1;
    }
  } else {
    if((ip = namei(path)) == 0){
      end_op();
      self->cwd = saved_cwd;
      if(caller_cwd)
        iput(caller_cwd);
      return -1;
    }
    ilock(ip);
    if(ip->type == T_DIR && omode != O_RDONLY){
      iunlockput(ip);
      end_op();
      self->cwd = saved_cwd;
      if(caller_cwd)
        iput(caller_cwd);
      return -1;
    }
  }

  self->cwd = saved_cwd;
  if(caller_cwd)
    iput(caller_cwd);

  if(ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)){
    iunlockput(ip);
    end_op();
    return -1;
  }

  int kslot = kfs_slot_alloc(ip);
  if(kslot < 0){
    iunlockput(ip);
    end_op();
    return -1;
  }

  if((omode & O_TRUNC) && ip->type == T_FILE)
    vfs_itrunc(ip);

  struct kfs_open_info info;
  info.kslot = kslot;
  info.type = ip->type;
  info.major = ip->major;

  iunlock(ip);
  end_op();

  if(copyout(self->pagetable, uinfo, (char *)&info, sizeof(info)) < 0){
    acquire(&kfs_table.lock);
    kfs_table.ips[kslot] = 0;
    release(&kfs_table.lock);
    begin_op();
    iput(ip);
    end_op();
    return -1;
  }
  return 0;
}

static int
do_kfs_readi(int kslot, uint64 ubuf, uint64 uoff_ptr, int n)
{
  if(n < 0)
    return -1;
  struct inode *ip = kfs_slot_get(kslot);
  if(ip == 0)
    return -1;

  struct proc *self = myproc();
  uint off = 0;
  if(copyin(self->pagetable, (char *)&off, uoff_ptr, sizeof(off)) < 0)
    return -1;

  int r = 0;
  ilock(ip);
  if(ip->type == T_DIR){
    r = vfs_readdir(ip, 1, ubuf, &off, (uint)n);
  } else if((r = vfs_readi(ip, 1, ubuf, off, (uint)n)) > 0){
    off += (uint)r;
  }
  iunlock(ip);

  if(r > 0){
    if(copyout(self->pagetable, uoff_ptr, (char *)&off, sizeof(off)) < 0)
      return -1;
  }
  return r;
}

static int
do_kfs_writei(int kslot, uint64 ubuf, uint64 uoff_ptr, int n)
{
  if(n < 0)
    return -1;
  struct inode *ip = kfs_slot_get(kslot);
  if(ip == 0)
    return -1;

  struct proc *self = myproc();
  uint off = 0;
  if(copyin(self->pagetable, (char *)&off, uoff_ptr, sizeof(off)) < 0)
    return -1;

  int max = ((MAXOPBLOCKS - 1 - 1 - 2) / 2) * BSIZE;
  int i = 0;
  while(i < n){
    int n1 = n - i;
    if(n1 > max)
      n1 = max;

    begin_op();
    ilock(ip);
    int r = vfs_writei(ip, 1, ubuf + (uint64)i, off, (uint)n1);
    if(r > 0)
      off += (uint)r;
    iunlock(ip);
    end_op();

    if(r != n1)
      break;
    i += r;
  }

  if(i > 0){
    if(copyout(self->pagetable, uoff_ptr, (char *)&off, sizeof(off)) < 0)
      return -1;
  }
  return (i == n) ? n : -1;
}

static int
do_kfs_stati(int kslot, uint64 ust)
{
  struct inode *ip = kfs_slot_get(kslot);
  if(ip == 0)
    return -1;

  struct stat st;
  ilock(ip);
  vfs_stati(ip, &st);
  iunlock(ip);

  if(copyout(myproc()->pagetable, ust, (char *)&st, sizeof(st)) < 0)
    return -1;
  return 0;
}

static int
do_kfs_iput(int kslot)
{
  if(kslot < 0 || kslot >= NFILE)
    return -1;

  acquire(&kfs_table.lock);
  struct inode *ip = kfs_table.ips[kslot];
  kfs_table.ips[kslot] = 0;
  release(&kfs_table.lock);

  if(ip == 0)
    return -1;

  begin_op();
  iput(ip);
  end_op();
  return 0;
}

uint64
sys_kfs_cmd(void)
{
  struct proc *self = myproc();
  int op;
  uint64 a1, a2, a3, a4;
  argint(0, &op);
  argaddr(1, &a1);
  argaddr(2, &a2);
  argaddr(3, &a3);
  argaddr(4, &a4);

  if(op == KFS_BIND){
    if(!(self->flags & PFLAG_SERVICE))
      return (uint64)-1;
    acquire(&kfs_table.lock);
    if(kfs_table.owner_pid != 0 && kfs_table.owner_pid != self->pid){
      release(&kfs_table.lock);
      return (uint64)-1;
    }
    kfs_table.owner_pid = self->pid;
    release(&kfs_table.lock);
    return 0;
  }

  acquire(&kfs_table.lock);
  int allowed = (kfs_table.owner_pid > 0 && self->pid == kfs_table.owner_pid);
  release(&kfs_table.lock);
  if(!allowed)
    return (uint64)-1;

  switch(op){
  case KFS_OPEN:
    return (uint64)do_kfs_open((int)a1, a2, (int)a3, a4);
  case KFS_READI:
    return (uint64)do_kfs_readi((int)a1, a2, a3, (int)a4);
  case KFS_WRITEI:
    return (uint64)do_kfs_writei((int)a1, a2, a3, (int)a4);
  case KFS_STATI:
    return (uint64)do_kfs_stati((int)a1, a2);
  case KFS_IPUT:
    return (uint64)do_kfs_iput((int)a1);
  default:
    return (uint64)-1;
  }
}

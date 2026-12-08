// SPDX-License-Identifier: BSD-2-Clause
//
// Path and namespace system calls (non-FD).
// All FD/ofile operations live in user-space vfsd + ulib.
// All FS-specific logic and WAL transactions live inside each FS backend.

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "sleeplock.h"
#include "vfs.h"

uint64
sys_mount(void)
{
  char fstype[16], path[MAXPATH];
  int dev;

  if(argstr(0, fstype, sizeof(fstype)) < 0 ||
     argstr(1, path, MAXPATH) < 0)
    return -1;
  argint(2, &dev);

  return vfs_mount(fstype, path, dev);
}

uint64
sys_umount(void)
{
  char path[MAXPATH];

  if(argstr(0, path, MAXPATH) < 0)
    return -1;
  return vfs_umount(path);
}

uint64
sys_link(void)
{
  char new[MAXPATH], old[MAXPATH];

  if(argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;
  return vfs_link_path(old, new);
}

uint64
sys_unlink(void)
{
  char path[MAXPATH];

  if(argstr(0, path, MAXPATH) < 0)
    return -1;
  return vfs_unlink_path(path);
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct vnode *vp;

  if(argstr(0, path, MAXPATH) < 0)
    return -1;
  if((vp = vfs_create_path(path, T_DIR, 0, 0, 0)) == 0)
    return -1;
  vput(vp);
  return 0;
}

uint64
sys_mknod(void)
{
  struct vnode *vp;
  char path[MAXPATH];
  int major, minor;

  argint(1, &major);
  argint(2, &minor);
  if(argstr(0, path, MAXPATH) < 0 ||
     (vp = vfs_create_path(path, T_DEVICE, major, minor, 0)) == 0)
    return -1;
  vput(vp);
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct vnode *vp;
  struct proc *p = myproc();

  if(argstr(0, path, MAXPATH) < 0 || (vp = vfs_namei(path)) == 0)
    return -1;
  if(vp->type != T_DIR){
    vput(vp);
    return -1;
  }
  if(p->cwd)
    vput(p->cwd);
  p->cwd = vp;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if(argstr(0, path, MAXPATH) < 0)
    return -1;
  memset(argv, 0, sizeof(argv));
  for(i = 0; ; i++){
    if(i >= NELEM(argv))
      goto bad;
    if(fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0)
      goto bad;
    if(uarg == 0){
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if(argv[i] == 0)
      goto bad;
    if(fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

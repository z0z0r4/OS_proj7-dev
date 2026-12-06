// SPDX-License-Identifier: BSD-2-Clause
//
// Thin kernel devsw[CONSOLE] proxy forwarding POSIX read()/write() on
// FD_DEVICE(CONSOLE) to user-space consdrvd via generic kernel IPC.
//

#include "types.h"
#include "param.h"
#include "riscv.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "file.h"
#include "proc.h"
#include "ipc.h"
#include "cons_abi.h"
#include "defs.h"

extern struct proc *initproc;

static struct {
  struct spinlock lock;
  struct ipc_endpoint *ep;
  uint64 ep_gen;
  uint64 badge;
} cons_proxy;

static int
cons_proxy_call(uint64 op, uint64 user_va, int n, uint16 grant_flags)
{
  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 badge = 0;

  acquire(&cons_proxy.lock);
  if(cons_proxy.ep != 0 &&
     ipc_ep_retain_send(cons_proxy.ep, cons_proxy.ep_gen) == EIPC_OK){
    ep = cons_proxy.ep;
    ep_gen = cons_proxy.ep_gen;
    badge = cons_proxy.badge;
  }
  release(&cons_proxy.lock);

  if(ep == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = op;
  req.data[0] = (uint64)n;

  grant.va = user_va;
  grant.len = (uint32)n;
  grant.flags = grant_flags;

  int rc = ipc_kcall_grant(ep, ep_gen, badge, &req, &resp, &grant, 1);
  ipc_ep_release_send(ep);

  if(rc != EIPC_OK)
    return -1;
  return resp.status;
}

static int
cons_proxy_read(int user_dst, uint64 dst, int n)
{
  if(n == 0)
    return 0;
  if(n < 0 || !user_dst)
    return -1;
  return cons_proxy_call(CONS_OP_READ, dst, n, IPC_GRANT_W);
}

static int
cons_proxy_write(int user_src, uint64 src, int n)
{
  if(n == 0)
    return 0;
  if(n < 0)
    return -1;
  if(!user_src){
    const char *s = (const char *)src;
    for(int i = 0; i < n; i++)
      early_uart_putc((unsigned char)s[i]);
    return n;
  }
  return cons_proxy_call(CONS_OP_WRITE, src, n, IPC_GRANT_R);
}

void
cons_proxy_init(void)
{
  initlock(&cons_proxy.lock, "cons_proxy");
  cons_proxy.ep = 0;
  cons_proxy.ep_gen = 0;
  cons_proxy.badge = 0;
  devsw[CONSOLE].read = cons_proxy_read;
  devsw[CONSOLE].write = cons_proxy_write;
}

uint64
sys_dev_register(void)
{
  int major, cap;
  argint(0, &major);
  argint(1, &cap);

  struct proc *p = myproc();
  if(p != initproc)
    return (uint64)-1;
  if(major != CONSOLE)
    return (uint64)-1;

  struct ipc_endpoint *new_ep = 0;
  uint64 new_gen = 0;
  uint64 new_badge = 0;
  if(cap >= 0){
    if(ipc_cap_retain_send(p, cap, &new_ep, &new_gen, &new_badge) != EIPC_OK)
      return (uint64)-1;
  }

  acquire(&cons_proxy.lock);
  struct ipc_endpoint *old_ep = cons_proxy.ep;
  cons_proxy.ep = new_ep;
  cons_proxy.ep_gen = new_gen;
  cons_proxy.badge = new_badge;
  release(&cons_proxy.lock);

  if(old_ep != 0)
    ipc_ep_release_send(old_ep);

  return 0;
}

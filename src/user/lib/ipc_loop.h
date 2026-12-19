// SPDX-License-Identifier: BSD-2-Clause
//
// Shared ipc_reply_recv() loop helper for resident user-space services.
// Coalesces the final reply of each event-loop iteration (both synchronous
// request handlers and asynchronous IRQ I/O completions) into ipc_reply_recv().
//

#ifndef _USER_IPC_LOOP_H_
#define _USER_IPC_LOOP_H_

#include "kernel/include/types.h"
#include "kernel/include/ipc.h"

struct ipc_loop {
  int recv_cap;
  uint64 pending_rcvid;
  struct ipc_reply_msg pending_rep;
};

static inline void
ipc_loop_init(struct ipc_loop *lp, int recv_cap)
{
  lp->recv_cap = recv_cap;
  lp->pending_rcvid = 0;
  memset(&lp->pending_rep, 0, sizeof(lp->pending_rep));
}

static inline void
ipc_loop_reply(struct ipc_loop *lp, uint64 rcvid, const struct ipc_reply_msg *rep)
{
  if(rcvid == 0)
    return;
  if(lp->pending_rcvid != 0)
    ipc_reply(lp->pending_rcvid, &lp->pending_rep);
  lp->pending_rcvid = rcvid;
  lp->pending_rep = *rep;
}

static inline void
ipc_loop_flush(struct ipc_loop *lp)
{
  if(lp->pending_rcvid != 0){
    ipc_reply(lp->pending_rcvid, &lp->pending_rep);
    lp->pending_rcvid = 0;
  }
}

static inline int
ipc_loop_next(struct ipc_loop *lp, struct ipc_request_msg *req)
{
  uint64 rcvid = lp->pending_rcvid;
  lp->pending_rcvid = 0;
  return ipc_reply_recv(lp->recv_cap, rcvid,
                        rcvid ? &lp->pending_rep : 0, req);
}

#endif // _USER_IPC_LOOP_H_

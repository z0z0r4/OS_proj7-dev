#include "types.h"
#include "param.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

//
// Microkernel-oriented pure IPC subsystem for xv6-riscv.
//
// Contains ONLY software IPC primitives (endpoints, capabilities, synchronous
// rendezvous send/recv, multi-slot deferred RPC call/reply via rcvid, and
// asynchronous notification bitmasks). Hardware interrupt routing and PLIC
// control live separately in irq.c and plic.c.
//
// Lock ordering hierarchy within IPC:
//   1. ep->lock          (per-endpoint spinlock in endpoints[])
//   2. p->lock           (per-process spinlock; when locking two procs,
//                         lock_two_procs() always locks lower address first)
//

struct ipc_endpoint {
  struct spinlock lock;
  uint64 gen;                       // Monotonic allocation generation (prevents ABA)
  int refcnt;                       // Total references (caps + external kernel sources)
  int recv_refs;                    // Caps holding CAP_R
  int send_refs;                    // Caps holding CAP_W + external kernel sources
  int ext_sources;                  // Attached kernel notification sources (e.g. IRQs)
  struct proc *sendq_head;          // FIFO queue of BLOCKED_SEND procs
  struct proc *sendq_tail;
  struct proc *recvq_head;          // FIFO queue of BLOCKED_RECV procs
  struct proc *recvq_tail;
  uint64 notify_pending;            // Asynchronous notification bitmask
};

static struct ipc_endpoint endpoints[NIPC_EP];

// Lock two distinct processes in deterministic address order.
static void
lock_two_procs(struct proc *a, struct proc *b)
{
  if(a == b)
    panic("lock_two_procs: same proc");
  if(a < b){
    acquire(&a->lock);
    acquire(&b->lock);
  } else {
    acquire(&b->lock);
    acquire(&a->lock);
  }
}

static void
unlock_two_procs(struct proc *a, struct proc *b)
{
  if(a < b){
    release(&b->lock);
    release(&a->lock);
  } else {
    release(&a->lock);
    release(&b->lock);
  }
}

// Queue helpers (caller must hold ep->lock)
static void
sendq_push(struct ipc_endpoint *ep, struct proc *p)
{
  p->ipc_qnext = 0;
  if(ep->sendq_tail)
    ep->sendq_tail->ipc_qnext = p;
  else
    ep->sendq_head = p;
  ep->sendq_tail = p;
}

static struct proc *
sendq_pop(struct ipc_endpoint *ep)
{
  struct proc *p = ep->sendq_head;
  if(p){
    ep->sendq_head = p->ipc_qnext;
    if(ep->sendq_head == 0)
      ep->sendq_tail = 0;
    p->ipc_qnext = 0;
  }
  return p;
}

static int
sendq_remove(struct ipc_endpoint *ep, struct proc *target)
{
  struct proc *prev = 0;
  for(struct proc *cur = ep->sendq_head; cur != 0; prev = cur, cur = cur->ipc_qnext){
    if(cur == target){
      if(prev)
        prev->ipc_qnext = cur->ipc_qnext;
      else
        ep->sendq_head = cur->ipc_qnext;
      if(ep->sendq_tail == cur)
        ep->sendq_tail = prev;
      cur->ipc_qnext = 0;
      return 1;
    }
  }
  return 0;
}

static void
recvq_push(struct ipc_endpoint *ep, struct proc *p)
{
  p->ipc_qnext = 0;
  if(ep->recvq_tail)
    ep->recvq_tail->ipc_qnext = p;
  else
    ep->recvq_head = p;
  ep->recvq_tail = p;
}

static struct proc *
recvq_pop(struct ipc_endpoint *ep)
{
  struct proc *p = ep->recvq_head;
  if(p){
    ep->recvq_head = p->ipc_qnext;
    if(ep->recvq_head == 0)
      ep->recvq_tail = 0;
    p->ipc_qnext = 0;
  }
  return p;
}

static int
recvq_remove(struct ipc_endpoint *ep, struct proc *target)
{
  struct proc *prev = 0;
  for(struct proc *cur = ep->recvq_head; cur != 0; prev = cur, cur = cur->ipc_qnext){
    if(cur == target){
      if(prev)
        prev->ipc_qnext = cur->ipc_qnext;
      else
        ep->recvq_head = cur->ipc_qnext;
      if(ep->recvq_tail == cur)
        ep->recvq_tail = prev;
      cur->ipc_qnext = 0;
      return 1;
    }
  }
  return 0;
}

void
ipcinit(void)
{
  for(int i = 0; i < NIPC_EP; i++){
    initlock(&endpoints[i].lock, "ipc_ep");
    endpoints[i].gen = 0;
    endpoints[i].refcnt = 0;
    endpoints[i].recv_refs = 0;
    endpoints[i].send_refs = 0;
    endpoints[i].ext_sources = 0;
    endpoints[i].sendq_head = 0;
    endpoints[i].sendq_tail = 0;
    endpoints[i].recvq_head = 0;
    endpoints[i].recvq_tail = 0;
    endpoints[i].notify_pending = 0;
  }
}

// Allocate a free capability slot in p (caller is p itself).
static int
alloc_cap_slot(struct proc *p)
{
  for(int i = 0; i < NOIPC; i++){
    if(!p->ipc_caps[i].used)
      return i;
  }
  return -1;
}

// Validate capability index and required rights for process p.
static int
lookup_cap(struct proc *p, int cap, uint32 req_rights,
           struct ipc_endpoint **ep_out, uint64 *badge_out)
{
  if(cap < 0 || cap >= NOIPC)
    return EIPC_INVAL;
  if(!p->ipc_caps[cap].used || p->ipc_caps[cap].ep == 0)
    return EIPC_INVAL;
  if((p->ipc_caps[cap].rights & req_rights) != req_rights)
    return EIPC_PERM;

  if(ep_out)
    *ep_out = p->ipc_caps[cap].ep;
  if(badge_out)
    *badge_out = p->ipc_caps[cap].badge;
  return EIPC_OK;
}

// Validate that process p holds capability `cap` with exactly `rights`.
// Service creation requires a receive-only server capability; unlike
// lookup_cap(), which checks a superset, this rejects any extra rights.
// Returns 0 on an exact match, -1 otherwise.
int
ipc_cap_check(struct proc *p, int cap, uint32 rights)
{
  if(p == 0 || cap < 0 || cap >= NOIPC)
    return -1;
  if(!p->ipc_caps[cap].used || p->ipc_caps[cap].ep == 0)
    return -1;
  if(p->ipc_caps[cap].rights != rights)
    return -1;
  return 0;
}

#define IPC_RCVID_PROC_BITS 7
#define IPC_RCVID_PROC_MASK ((1ULL << IPC_RCVID_PROC_BITS) - 1)
#define IPC_RCVID_GEN_MASK  ((1ULL << (64 - IPC_RCVID_PROC_BITS)) - 1)

_Static_assert(NPROC <= (1 << IPC_RCVID_PROC_BITS), "NPROC exceeds IPC_RCVID_PROC_BITS");

static int
decode_rcvid(uint64 rcvid, struct proc **caller_out, uint64 *gen_out)
{
  if(rcvid == 0)
    return EIPC_INVAL;
  int cidx = (int)(rcvid & IPC_RCVID_PROC_MASK);
  uint64 gen = rcvid >> IPC_RCVID_PROC_BITS;
  if(gen == 0 || cidx < 0 || cidx >= NPROC)
    return EIPC_INVAL;
  *caller_out = &proc[cidx];
  *gen_out = gen;
  return EIPC_OK;
}

// Bind caller to server srv for a pending reply and mint an ABA-safe rcvid.
// Caller must hold both srv->lock and caller->lock.
static uint64
bind_reply_caller_locked(struct proc *srv, struct proc *caller)
{
  uint64 gen = (++srv->ipc_reply_gen) & IPC_RCVID_GEN_MASK;
  if(gen == 0)
    gen = (++srv->ipc_reply_gen) & IPC_RCVID_GEN_MASK;

  int cidx = (int)(caller - proc);
  caller->ipc_replier = srv;
  caller->ipc_caller_gen = gen;
  return (gen << IPC_RCVID_PROC_BITS) | (uint64)cidx;
}

// Cancel one specific pending caller identified by rcvid on server srv.
static void
cancel_reply_rcvid(struct proc *srv, uint64 rcvid, int err)
{
  struct proc *caller = 0;
  uint64 gen = 0;
  if(decode_rcvid(rcvid, &caller, &gen) != EIPC_OK || caller == srv)
    return;

  int woke = 0;
  lock_two_procs(srv, caller);
  if(caller->state == BLOCKED_REPLY &&
     caller->ipc_replier == srv &&
     caller->ipc_caller_gen == gen){
    caller->ipc_replier = 0;
    caller->ipc_caller_gen = 0;
    caller->ipc_ret = err;
    caller->state = RUNNABLE;
    woke = 1;
  }
  unlock_two_procs(srv, caller);
  if(woke)
    wakeup_idle_cpus();
}

// Cancel all unanswered callers attached to server srv with error code err.
static void
cancel_all_pending_callers(struct proc *srv, int err)
{
  int woke = 0;
  for(int i = 0; i < NPROC; i++){
    struct proc *caller = &proc[i];
    if(caller == srv)
      continue;
    lock_two_procs(srv, caller);
    if(caller->state == BLOCKED_REPLY && caller->ipc_replier == srv){
      caller->ipc_replier = 0;
      caller->ipc_caller_gen = 0;
      caller->ipc_ret = err;
      caller->state = RUNNABLE;
      woke = 1;
    }
    unlock_two_procs(srv, caller);
  }
  if(woke)
    wakeup_idle_cpus();
}

// Wake all queued senders or receivers when an endpoint loses all receivers or senders.
// Caller must hold ep->lock.
static void
ep_wake_dead_queues(struct ipc_endpoint *ep)
{
  int woke = 0;
  if(ep->recv_refs == 0){
    struct proc *s;
    while((s = sendq_pop(ep)) != 0){
      acquire(&s->lock);
      s->ipc_wait_ep = 0;
      s->ipc_ret = EIPC_DEAD;
      s->state = RUNNABLE;
      release(&s->lock);
      woke = 1;
    }
  }
  if(ep->send_refs == 0 && ep->notify_pending == 0){
    struct proc *r;
    while((r = recvq_pop(ep)) != 0){
      acquire(&r->lock);
      r->ipc_wait_ep = 0;
      r->ipc_ret = EIPC_DEAD;
      r->state = RUNNABLE;
      release(&r->lock);
      woke = 1;
    }
  }
  if(woke)
    wakeup_idle_cpus();
}

// Deliver an asynchronous notification bitmask to ep (non-blocking, ISR-safe).
// Caller must hold ep->lock.
static void
ep_notify_locked(struct ipc_endpoint *ep, uint64 bits)
{
  if(bits == 0)
    return;

  struct proc *r = recvq_pop(ep);
  if(r != 0){
    uint64 merged = ep->notify_pending | bits;
    ep->notify_pending = 0;
    memset(&r->ipc_buf, 0, sizeof(r->ipc_buf));
    r->ipc_buf.tag = IPC_TAG_NOTIFY;
    r->ipc_buf.badge = 0;
    r->ipc_buf.notify = merged;
    r->ipc_buf.rcvid = 0;

    acquire(&r->lock);
    r->ipc_wait_ep = 0;
    r->ipc_ret = EIPC_OK;
    r->state = RUNNABLE;
    release(&r->lock);
    wakeup_idle_cpus();
  } else {
    ep->notify_pending |= bits;
  }
}

//
// Kernel-internal Endpoint API (used by subsystems such as irq.c)
//

int
ipc_cap_resolve(struct proc *p, int cap, uint32 req_rights,
                struct ipc_endpoint **ep_out, uint64 *ep_gen_out,
                uint64 *badge_out)
{
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, req_rights, &ep, &badge);
  if(rc < 0)
    return rc;

  if(ep_gen_out){
    acquire(&ep->lock);
    *ep_gen_out = ep->gen;
    release(&ep->lock);
  }
  if(ep_out)
    *ep_out = ep;
  if(badge_out)
    *badge_out = badge;
  return EIPC_OK;
}

int
ipc_ep_attach_source(struct ipc_endpoint *ep, uint64 ep_gen)
{
  acquire(&ep->lock);
  if(ep->gen != ep_gen || ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  ep->refcnt++;
  ep->send_refs++;
  ep->ext_sources++;
  release(&ep->lock);
  return EIPC_OK;
}

void
ipc_ep_detach_source(struct ipc_endpoint *ep)
{
  acquire(&ep->lock);
  ep->ext_sources--;
  ep->send_refs--;
  ep->refcnt--;
  ep_wake_dead_queues(ep);
  if(ep->refcnt == 0)
    ep->notify_pending = 0;
  release(&ep->lock);
}

void
ipc_ep_notify(struct ipc_endpoint *ep, uint64 bits)
{
  acquire(&ep->lock);
  if(ep->recv_refs > 0)
    ep_notify_locked(ep, bits);
  release(&ep->lock);
}

int
ipc_cap_retain_send(struct proc *p, int cap, struct ipc_endpoint **ep_out,
                    uint64 *ep_gen_out, uint64 *badge_out)
{
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  acquire(&ep->lock);
  if(ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  ep->refcnt++;
  ep->send_refs++;
  uint64 gen = ep->gen;
  release(&ep->lock);

  if(ep_out)
    *ep_out = ep;
  if(ep_gen_out)
    *ep_gen_out = gen;
  if(badge_out)
    *badge_out = badge;
  return EIPC_OK;
}

int
ipc_ep_retain_send(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0)
    return EIPC_INVAL;
  acquire(&ep->lock);
  if(ep->gen != ep_gen || ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  ep->refcnt++;
  ep->send_refs++;
  release(&ep->lock);
  return EIPC_OK;
}

void
ipc_ep_release_send(struct ipc_endpoint *ep)
{
  if(ep == 0)
    return;
  acquire(&ep->lock);
  ep->send_refs--;
  ep->refcnt--;
  ep_wake_dead_queues(ep);
  if(ep->refcnt == 0)
    ep->notify_pending = 0;
  release(&ep->lock);
}

// Non-interruptible synchronous kernel-originated RPC (sender_pid = 0).
int
ipc_kcall(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
          const struct ipc_request_msg *req, struct ipc_reply_msg *resp)
{
  if(ep == 0 || req == 0 || resp == 0)
    return EIPC_INVAL;

  struct proc *self = myproc();
  struct ipc_request_msg kmsg;
  memset(&kmsg, 0, sizeof(kmsg));
  kmsg.tag = req->tag;
  memmove(kmsg.data, req->data, sizeof(kmsg.data));
  if(kmsg.tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;
  kmsg.badge = badge;

  acquire(&ep->lock);
  if(ep->gen != ep_gen || ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }

  struct proc *srv = recvq_pop(ep);
  if(srv != 0){
    lock_two_procs(self, srv);
    uint64 rcvid = bind_reply_caller_locked(srv, self);

    self->ipc_ngrants = 0;
    self->ipc_nonintr = 1;

    kmsg.rcvid = rcvid;
    memmove(&srv->ipc_buf, &kmsg, sizeof(kmsg));
    srv->ipc_wait_ep = 0;
    srv->ipc_ret = EIPC_OK;
    srv->state = RUNNABLE;

    self->ipc_wait_ep = 0;
    self->ipc_ret = EIPC_OK;
    self->state = BLOCKED_REPLY;

    release(&srv->lock);
    release(&ep->lock);
    wakeup_idle_cpus();

    sched();
    self->ipc_nonintr = 0;
    int ret = self->ipc_ret;
    if(ret == EIPC_OK)
      *resp = self->ipc_reply_buf;
    release(&self->lock);
    return ret;
  }

  acquire(&self->lock);
  self->ipc_ngrants = 0;
  self->ipc_nonintr = 1;
  memmove(&self->ipc_buf, &kmsg, sizeof(kmsg));
  self->ipc_need_reply = 1;
  self->ipc_wait_ep = ep;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_SEND;
  sendq_push(ep, self);

  release(&ep->lock);
  sched();
  self->ipc_nonintr = 0;
  int ret = self->ipc_ret;
  if(ret == EIPC_OK)
    *resp = self->ipc_reply_buf;
  release(&self->lock);
  return ret;
}

// Close one capability slot of process p.
static int
ipc_close_slot(struct proc *p, int cap)
{
  if(cap < 0 || cap >= NOIPC || !p->ipc_caps[cap].used)
    return EIPC_INVAL;

  struct ipc_endpoint *ep = p->ipc_caps[cap].ep;
  uint32 rights = p->ipc_caps[cap].rights;

  p->ipc_caps[cap].used = 0;
  p->ipc_caps[cap].rights = 0;
  p->ipc_caps[cap].badge = 0;
  p->ipc_caps[cap].ep = 0;

  int detach_ext = 0;
  uint64 ep_gen = 0;
  acquire(&ep->lock);
  if(rights & CAP_R){
    ep->recv_refs--;
    if(ep->recv_refs == 0 && ep->ext_sources > 0){
      detach_ext = 1;
      ep_gen = ep->gen;
    }
  }
  if(rights & CAP_W)
    ep->send_refs--;
  ep->refcnt--;
  ep_wake_dead_queues(ep);
  if(ep->refcnt == 0)
    ep->notify_pending = 0;
  release(&ep->lock);

  if(detach_ext)
    irq_unbind_ep(ep, ep_gen);

  return EIPC_OK;
}

// Lifecycle hooks called from proc.c
void
ipc_proc_init(struct proc *p)
{
  memset(p->ipc_caps, 0, sizeof(p->ipc_caps));
  memset(&p->ipc_buf, 0, sizeof(p->ipc_buf));
  memset(&p->ipc_reply_buf, 0, sizeof(p->ipc_reply_buf));
  p->ipc_ret = 0;
  p->ipc_need_reply = 0;
  p->ipc_qnext = 0;
  p->ipc_wait_ep = 0;
  p->ipc_replier = 0;
  p->ipc_caller_gen = 0;
  p->ipc_nonintr = 0;
  memset(p->ipc_grants, 0, sizeof(p->ipc_grants));
  p->ipc_ngrants = 0;
  p->ipc_grant_in_use = 0;
}

void
ipc_proc_fork(struct proc *parent, struct proc *child)
{
  for(int i = 0; i < NOIPC; i++){
    if(parent->ipc_caps[i].used){
      struct ipc_endpoint *ep = parent->ipc_caps[i].ep;
      uint32 rights = parent->ipc_caps[i].rights;
      acquire(&ep->lock);
      ep->refcnt++;
      if(rights & CAP_R)
        ep->recv_refs++;
      if(rights & CAP_W)
        ep->send_refs++;
      release(&ep->lock);
      child->ipc_caps[i] = parent->ipc_caps[i];
    }
  }
}

// Copy exactly one capability slot from parent to child, keeping the same
// slot index so the capability number passed through exec remains valid.
// The slot is validated before any reference count is touched: on failure
// the endpoint state is unchanged. The child slot must be free (allocproc()
// initialized it via ipc_proc_init()). Ordinary fork() keeps using the
// full-table ipc_proc_fork() above.
int
ipc_proc_fork_slot(struct proc *parent, struct proc *child, int slot)
{
  if(parent == 0 || child == 0 || slot < 0 || slot >= NOIPC)
    return -1;
  if(!parent->ipc_caps[slot].used || parent->ipc_caps[slot].ep == 0)
    return -1;

  struct ipc_endpoint *ep = parent->ipc_caps[slot].ep;
  uint32 rights = parent->ipc_caps[slot].rights;

  acquire(&ep->lock);
  ep->refcnt++;
  if(rights & CAP_R)
    ep->recv_refs++;
  if(rights & CAP_W)
    ep->send_refs++;
  release(&ep->lock);

  child->ipc_caps[slot] = parent->ipc_caps[slot];
  return 0;
}

void
ipc_proc_exit(struct proc *p)
{
  if(p->ipc_grant_in_use != 0)
    panic("ipc_proc_exit: grant in use");

  // Wake all clients waiting in BLOCKED_REPLY for this server.
  cancel_all_pending_callers(p, EIPC_DEAD);

  // Close all open capabilities.
  for(int i = 0; i < NOIPC; i++){
    if(p->ipc_caps[i].used)
      ipc_close_slot(p, i);
  }
}

// Safely wake a killed process that is blocked in IPC.
// Called by kkill() after setting p->killed = 1 and releasing p->lock.
void
ipc_proc_kill(struct proc *p, int pid)
{
  acquire(&p->lock);

  // Loop in case p transitions from BLOCKED_SEND -> BLOCKED_REPLY during lock drop.
  while(p->pid == pid &&
        !p->ipc_nonintr &&
        (p->state == BLOCKED_SEND || p->state == BLOCKED_RECV || p->state == BLOCKED_REPLY)){
    if(p->state == BLOCKED_SEND || p->state == BLOCKED_RECV){
      struct ipc_endpoint *ep = p->ipc_wait_ep;
      release(&p->lock);
      if(ep == 0)
        return;

      acquire(&ep->lock);
      acquire(&p->lock);
      if(p->pid == pid && !p->ipc_nonintr && p->ipc_wait_ep == ep &&
         (p->state == BLOCKED_SEND || p->state == BLOCKED_RECV)){
        if(p->state == BLOCKED_SEND)
          sendq_remove(ep, p);
        else
          recvq_remove(ep, p);
        p->ipc_wait_ep = 0;
        p->ipc_ret = EIPC_INTR;
        p->state = RUNNABLE;
        release(&p->lock);
        release(&ep->lock);
        wakeup_idle_cpus();
        return;
      }
      // State changed in the window; drop ep->lock and re-evaluate under p->lock.
      release(&ep->lock);
    } else if(p->state == BLOCKED_REPLY){
      struct proc *srv = p->ipc_replier;
      release(&p->lock);
      if(srv == 0)
        return;

      lock_two_procs(p, srv);
      if(p->pid == pid && !p->ipc_nonintr && p->state == BLOCKED_REPLY && p->ipc_replier == srv){
        p->ipc_replier = 0;
        p->ipc_caller_gen = 0;
        p->ipc_ret = EIPC_INTR;
        p->state = RUNNABLE;
        unlock_two_procs(p, srv);
        wakeup_idle_cpus();
        return;
      }
      unlock_two_procs(p, srv);
      acquire(&p->lock);
    }
  }

  release(&p->lock);
}

// Drain any active cross-space copies and clear call-scoped memory grants.
// Caller must hold self->lock (with noff == 1).
static void
drain_and_clear_grants_locked(struct proc *self)
{
  while(self->ipc_grant_in_use > 0){
    self->chan = &self->ipc_grant_in_use;
    self->state = SLEEPING;
    sched();
    self->chan = 0;
  }
  self->ipc_ngrants = 0;
  memset(self->ipc_grants, 0, sizeof(self->ipc_grants));
}

// Core send / call / call_grant engine shared by user syscalls and kernel IPC clients.
static int
ipc_send_core(struct proc *self, struct ipc_endpoint *ep, uint64 ep_gen,
              uint64 badge, const struct ipc_request_msg *req_in, int is_call,
              struct ipc_reply_msg *resp_out,
              const struct ipc_grant *grants_in, int ngrants)
{
  if(ngrants < 0 || ngrants > NIPC_GRANTS)
    return EIPC_INVAL;
  if(!is_call && ngrants > 0)
    return EIPC_INVAL;
  if(ngrants > 0 && grants_in == 0)
    return EIPC_INVAL;

  struct ipc_grant kgrants[NIPC_GRANTS];
  memset(kgrants, 0, sizeof(kgrants));
  for(int i = 0; i < ngrants; i++){
    kgrants[i] = grants_in[i];
    if((kgrants[i].flags & ~IPC_GRANT_ALL) != 0)
      return EIPC_INVAL;
    if(kgrants[i].flags == IPC_GRANT_NONE){
      if(kgrants[i].len != 0)
        return EIPC_INVAL;
      kgrants[i].va = 0;
    } else if(kgrants[i].len > 0){
      if(kgrants[i].va >= MAXVA || (uint64)kgrants[i].len > MAXVA - kgrants[i].va)
        return EIPC_INVAL;
    }
  }

  struct ipc_request_msg kmsg;
  memset(&kmsg, 0, sizeof(kmsg));
  memmove(&kmsg, req_in, sizeof(kmsg));
  if(kmsg.tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;
  kmsg.badge = badge;
  kmsg.notify = 0;
  kmsg.rcvid = 0;
  kmsg.sender_pid = 0;
  for(int i = 0; i < NIPC_GRANTS; i++){
    if(i < ngrants){
      kmsg.grant_len[i] = kgrants[i].len;
      kmsg.grant_flags[i] = kgrants[i].flags;
    } else {
      kmsg.grant_len[i] = 0;
      kmsg.grant_flags[i] = 0;
    }
  }

  acquire(&ep->lock);
  if((ep_gen != 0 && ep->gen != ep_gen) || ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }

  // Fast path for one-way ipc_send (does not consume a server reply slot).
  if(!is_call){
    struct proc *srv = recvq_pop(ep);
    if(srv != 0){
      memmove(&srv->ipc_buf, &kmsg, sizeof(kmsg));
      acquire(&srv->lock);
      srv->ipc_wait_ep = 0;
      srv->ipc_ret = EIPC_OK;
      srv->state = RUNNABLE;
      release(&srv->lock);
      release(&ep->lock);
      wakeup_idle_cpus();
      return EIPC_OK;
    }
  } else if(ep->recvq_head != 0){
    // Fast path for ipc_call / ipc_call_grant: hand off directly to waiting receiver.
    struct proc *srv = ep->recvq_head;
    lock_two_procs(self, srv);
    if(self->killed){
      unlock_two_procs(self, srv);
      release(&ep->lock);
      return EIPC_INTR;
    }
    recvq_pop(ep);

    uint64 rcvid = bind_reply_caller_locked(srv, self);

      memmove(self->ipc_grants, kgrants, sizeof(kgrants));
      self->ipc_ngrants = ngrants;

      kmsg.rcvid = rcvid;
      memmove(&srv->ipc_buf, &kmsg, sizeof(kmsg));
      srv->ipc_wait_ep = 0;
      srv->ipc_ret = EIPC_OK;
      srv->state = RUNNABLE;

      self->ipc_wait_ep = 0;
      self->ipc_ret = EIPC_OK;
      self->state = BLOCKED_REPLY;

      release(&srv->lock);
      release(&ep->lock);
      wakeup_idle_cpus();
      // Only self->lock is held here (noff == 1), satisfying sched().
      sched();
      drain_and_clear_grants_locked(self);
      int ret = self->ipc_ret;
    if(ret == EIPC_OK && resp_out != 0)
      memmove(resp_out, &self->ipc_reply_buf, sizeof(*resp_out));
    release(&self->lock);
    return ret;
  }

  // Slow path: no eligible receiver ready yet; enqueue self on ep->sendq.
  acquire(&self->lock);
  if(self->killed){
    release(&self->lock);
    release(&ep->lock);
    return EIPC_INTR;
  }

  if(is_call){
    memmove(self->ipc_grants, kgrants, sizeof(kgrants));
    self->ipc_ngrants = ngrants;
  }
  memmove(&self->ipc_buf, &kmsg, sizeof(kmsg));
  self->ipc_need_reply = is_call;
  self->ipc_wait_ep = ep;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_SEND;
  sendq_push(ep, self);

  release(&ep->lock);
  // Hold only self->lock across sched().
  sched();
  if(is_call)
    drain_and_clear_grants_locked(self);
  int ret = self->ipc_ret;
  if(is_call && ret == EIPC_OK && resp_out != 0)
    memmove(resp_out, &self->ipc_reply_buf, sizeof(*resp_out));
  release(&self->lock);
  return ret;
}

int
ipc_kcall_grant(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
                const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                const struct ipc_grant *grants, int ngrants)
{
  if(ep == 0 || req == 0 || resp == 0)
    return EIPC_INVAL;
  return ipc_send_core(myproc(), ep, ep_gen, badge, req, 1, resp, grants, ngrants);
}

// Core send / call / call_grant implementation.
static int
do_ipc_send(struct proc *self, struct ipc_endpoint *ep, uint64 badge,
            uint64 ureq_addr, int is_call, uint64 uresp_addr,
            uint64 ugrants_addr, int ngrants)
{
  if(ngrants < 0 || ngrants > NIPC_GRANTS)
    return EIPC_INVAL;
  if(!is_call && ngrants > 0)
    return EIPC_INVAL;
  if(ngrants > 0 && ugrants_addr == 0)
    return EIPC_INVAL;

  struct ipc_grant kgrants[NIPC_GRANTS];
  memset(kgrants, 0, sizeof(kgrants));
  if(ngrants > 0){
    if(copyin(self->pagetable, (char *)kgrants, ugrants_addr,
              (uint64)ngrants * sizeof(struct ipc_grant)) < 0)
      return EIPC_INVAL;
    for(int i = 0; i < ngrants; i++){
      if((kgrants[i].flags & ~IPC_GRANT_ALL) != 0)
        return EIPC_INVAL;
      if(kgrants[i].flags == IPC_GRANT_NONE){
        if(kgrants[i].len != 0)
          return EIPC_INVAL;
        kgrants[i].va = 0;
      } else if(kgrants[i].len > 0){
        if(kgrants[i].va >= MAXVA || (uint64)kgrants[i].len > MAXVA - kgrants[i].va)
          return EIPC_INVAL;
      }
    }
  }

  struct ipc_request_msg kmsg;
  memset(&kmsg, 0, sizeof(kmsg));
  if(copyin(self->pagetable, (char *)&kmsg, ureq_addr, sizeof(kmsg)) < 0)
    return EIPC_INVAL;
  if(kmsg.tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;
  kmsg.badge = badge;
  kmsg.notify = 0;
  kmsg.rcvid = 0;
  kmsg.sender_pid = self->pid;
  for(int i = 0; i < NIPC_GRANTS; i++){
    if(i < ngrants){
      kmsg.grant_len[i] = kgrants[i].len;
      kmsg.grant_flags[i] = kgrants[i].flags;
    } else {
      kmsg.grant_len[i] = 0;
      kmsg.grant_flags[i] = 0;
    }
  }

  acquire(&ep->lock);
  if(ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }

  // Fast path for one-way ipc_send (does not consume a server reply slot).
  if(!is_call){
    struct proc *srv = recvq_pop(ep);
    if(srv != 0){
      memmove(&srv->ipc_buf, &kmsg, sizeof(kmsg));
      acquire(&srv->lock);
      srv->ipc_wait_ep = 0;
      srv->ipc_ret = EIPC_OK;
      srv->state = RUNNABLE;
      release(&srv->lock);
      release(&ep->lock);
      wakeup_idle_cpus();
      return EIPC_OK;
    }
  } else if(ep->recvq_head != 0){
    // Fast path for ipc_call / ipc_call_grant: hand off directly to waiting receiver.
    struct proc *srv = ep->recvq_head;
    lock_two_procs(self, srv);
    if(self->killed){
      unlock_two_procs(self, srv);
      release(&ep->lock);
      return EIPC_INTR;
    }
    recvq_pop(ep);

    uint64 rcvid = bind_reply_caller_locked(srv, self);
    memmove(self->ipc_grants, kgrants, sizeof(kgrants));
    self->ipc_ngrants = ngrants;

    kmsg.rcvid = rcvid;
    memmove(&srv->ipc_buf, &kmsg, sizeof(kmsg));
    srv->ipc_wait_ep = 0;
    srv->ipc_ret = EIPC_OK;
    srv->state = RUNNABLE;

    self->ipc_wait_ep = 0;
    self->ipc_ret = EIPC_OK;
    self->state = BLOCKED_REPLY;

    release(&srv->lock);
    release(&ep->lock);
    wakeup_idle_cpus();
    // Only self->lock is held here (noff == 1), satisfying sched().
    sched();
    drain_and_clear_grants_locked(self);
    int ret = self->ipc_ret;
    struct ipc_reply_msg resp;
    memmove(&resp, &self->ipc_reply_buf, sizeof(resp));
    release(&self->lock);

    if(ret == EIPC_OK && uresp_addr != 0){
      if(copyout(self->pagetable, uresp_addr, (char *)&resp, sizeof(resp)) < 0)
        return EIPC_INVAL;
    }
    return ret;
  }

  // Slow path: no eligible receiver ready yet; enqueue self on ep->sendq.
  acquire(&self->lock);
  if(self->killed){
    release(&self->lock);
    release(&ep->lock);
    return EIPC_INTR;
  }

  if(is_call){
    memmove(self->ipc_grants, kgrants, sizeof(kgrants));
    self->ipc_ngrants = ngrants;
  }
  memmove(&self->ipc_buf, &kmsg, sizeof(kmsg));
  self->ipc_need_reply = is_call;
  self->ipc_wait_ep = ep;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_SEND;
  sendq_push(ep, self);

  release(&ep->lock);
  // Hold only self->lock across sched().
  sched();
  if(is_call)
    drain_and_clear_grants_locked(self);
  int ret = self->ipc_ret;
  struct ipc_reply_msg resp;
  memmove(&resp, &self->ipc_reply_buf, sizeof(resp));
  release(&self->lock);

  if(is_call && ret == EIPC_OK && uresp_addr != 0){
    if(copyout(self->pagetable, uresp_addr, (char *)&resp, sizeof(resp)) < 0)
      return EIPC_INVAL;
  }
  return ret;
}

// Core receive implementation.
static int
do_ipc_recv(struct proc *self, struct ipc_endpoint *ep, uint64 umsg_addr)
{
  if(umsg_addr == 0)
    return EIPC_INVAL;

  struct ipc_request_msg kmsg;
  acquire(&ep->lock);

  // Priority 1: Consume pending asynchronous notifications without blocking.
  if(ep->notify_pending != 0){
    memset(&kmsg, 0, sizeof(kmsg));
    kmsg.tag = IPC_TAG_NOTIFY;
    kmsg.badge = 0;
    kmsg.notify = ep->notify_pending;
    kmsg.rcvid = 0;
    ep->notify_pending = 0;
    release(&ep->lock);

    if(copyout(self->pagetable, umsg_addr, (char *)&kmsg, sizeof(kmsg)) < 0)
      return EIPC_INVAL;
    return EIPC_OK;
  }

  // Priority 2: Dequeue the next FIFO sender from ep->sendq.
  struct proc *cli = sendq_pop(ep);
  if(cli != 0){
    if(!cli->ipc_need_reply){
      memmove(&kmsg, &cli->ipc_buf, sizeof(kmsg));
      kmsg.rcvid = 0;

      acquire(&cli->lock);
      cli->ipc_wait_ep = 0;
      cli->ipc_ret = EIPC_OK;
      cli->state = RUNNABLE;
      release(&cli->lock);
      release(&ep->lock);
      wakeup_idle_cpus();

      if(copyout(self->pagetable, umsg_addr, (char *)&kmsg, sizeof(kmsg)) < 0)
        return EIPC_INVAL;
      return EIPC_OK;
    }

    // Sender used ipc_call(): bind pending reply and transition BLOCKED_SEND -> BLOCKED_REPLY.
    lock_two_procs(self, cli);
    uint64 rcvid = bind_reply_caller_locked(self, cli);
    memmove(&kmsg, &cli->ipc_buf, sizeof(kmsg));
    kmsg.rcvid = rcvid;
    cli->ipc_wait_ep = 0;
    cli->state = BLOCKED_REPLY;
    unlock_two_procs(self, cli);
    release(&ep->lock);

    if(copyout(self->pagetable, umsg_addr, (char *)&kmsg, sizeof(kmsg)) < 0){
      cancel_reply_rcvid(self, rcvid, EIPC_DEAD);
      return EIPC_INVAL;
    }
    return EIPC_OK;
  }

  // Priority 3: If no senders exist at all, return EOF/DEAD immediately.
  if(ep->send_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }

  // Slow path: block on ep->recvq.
  acquire(&self->lock);
  if(self->killed){
    release(&self->lock);
    release(&ep->lock);
    return EIPC_INTR;
  }

  self->ipc_wait_ep = ep;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_RECV;
  recvq_push(ep, self);

  release(&ep->lock);
  sched();
  int ret = self->ipc_ret;
  memmove(&kmsg, &self->ipc_buf, sizeof(kmsg));
  release(&self->lock);

  if(ret == EIPC_OK){
    if(copyout(self->pagetable, umsg_addr, (char *)&kmsg, sizeof(kmsg)) < 0){
      if(kmsg.rcvid != 0)
        cancel_reply_rcvid(self, kmsg.rcvid, EIPC_DEAD);
      return EIPC_INVAL;
    }
  }
  return ret;
}

// Core reply implementation.
static int
do_ipc_reply(struct proc *self, uint64 rcvid, uint64 ureply_addr)
{
  if(ureply_addr == 0)
    return EIPC_INVAL;

  struct proc *caller = 0;
  uint64 gen = 0;
  int rc = decode_rcvid(rcvid, &caller, &gen);
  if(rc != EIPC_OK)
    return rc;

  struct ipc_reply_msg kreply;
  if(copyin(self->pagetable, (char *)&kreply, ureply_addr, sizeof(kreply)) < 0)
    return EIPC_INVAL;

  if(caller == self)
    return EIPC_DEAD;

  int delivered = 0;
  lock_two_procs(self, caller);
  if(caller->state == BLOCKED_REPLY &&
     caller->ipc_replier == self &&
     caller->ipc_caller_gen == gen){
    memmove(&caller->ipc_reply_buf, &kreply, sizeof(kreply));
    caller->ipc_ret = EIPC_OK;
    caller->ipc_replier = 0;
    caller->ipc_caller_gen = 0;
    caller->state = RUNNABLE;
    delivered = 1;
  }
  unlock_two_procs(self, caller);
  if(delivered)
    wakeup_idle_cpus();

  return delivered ? EIPC_OK : EIPC_DEAD;
}

//
// System call handlers
//

uint64
sys_ipc_ep_create(void)
{
  struct proc *p = myproc();
  int slot = alloc_cap_slot(p);
  if(slot < 0)
    return EIPC_NOSPACE;

  struct ipc_endpoint *ep = 0;
  for(int i = 0; i < NIPC_EP; i++){
    acquire(&endpoints[i].lock);
    if(endpoints[i].refcnt == 0){
      ep = &endpoints[i];
      ep->gen++;
      ep->refcnt = 1;
      ep->recv_refs = 1;
      ep->send_refs = 1;
      ep->ext_sources = 0;
      ep->sendq_head = 0;
      ep->sendq_tail = 0;
      ep->recvq_head = 0;
      ep->recvq_tail = 0;
      ep->notify_pending = 0;
      release(&endpoints[i].lock);
      break;
    }
    release(&endpoints[i].lock);
  }

  if(ep == 0)
    return EIPC_NOSPACE;

  p->ipc_caps[slot].used = 1;
  p->ipc_caps[slot].rights = CAP_ALL;
  p->ipc_caps[slot].badge = 0;
  p->ipc_caps[slot].ep = ep;
  return slot;
}

uint64
sys_ipc_cap_mint(void)
{
  int src_cap, rights_int;
  uint64 badge;
  argint(0, &src_cap);
  argint(1, &rights_int);
  argaddr(2, &badge);

  uint32 new_rights = (uint32)rights_int;
  if(new_rights == 0 || (new_rights & ~CAP_ALL) != 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  int rc = lookup_cap(p, src_cap, CAP_GRANT, &ep, 0);
  if(rc < 0)
    return rc;

  // Monotonic attenuation: cannot amplify rights beyond source capability.
  if((p->ipc_caps[src_cap].rights & new_rights) != new_rights)
    return EIPC_PERM;

  int dst_slot = alloc_cap_slot(p);
  if(dst_slot < 0)
    return EIPC_NOSPACE;

  acquire(&ep->lock);
  ep->refcnt++;
  if(new_rights & CAP_R)
    ep->recv_refs++;
  if(new_rights & CAP_W)
    ep->send_refs++;
  release(&ep->lock);

  p->ipc_caps[dst_slot].used = 1;
  p->ipc_caps[dst_slot].rights = new_rights;
  p->ipc_caps[dst_slot].badge = badge;
  p->ipc_caps[dst_slot].ep = ep;
  return dst_slot;
}

uint64
sys_ipc_close(void)
{
  int cap;
  argint(0, &cap);
  return ipc_close_slot(myproc(), cap);
}

uint64
sys_ipc_send(void)
{
  int cap;
  uint64 umsg;
  argint(0, &cap);
  argaddr(1, &umsg);

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  return do_ipc_send(p, ep, badge, umsg, 0, 0, 0, 0);
}

uint64
sys_ipc_recv(void)
{
  int cap;
  uint64 umsg;
  argint(0, &cap);
  argaddr(1, &umsg);

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  int rc = lookup_cap(p, cap, CAP_R, &ep, 0);
  if(rc < 0)
    return rc;

  return do_ipc_recv(p, ep, umsg);
}

uint64
sys_ipc_call(void)
{
  int cap;
  uint64 ureq, uresp;
  argint(0, &cap);
  argaddr(1, &ureq);
  argaddr(2, &uresp);

  if(ureq == 0 || uresp == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  return do_ipc_send(p, ep, badge, ureq, 1, uresp, 0, 0);
}

uint64
sys_ipc_call_grant(void)
{
  int cap, ngrants;
  uint64 ureq, uresp, ugrants;
  argint(0, &cap);
  argaddr(1, &ureq);
  argaddr(2, &uresp);
  argaddr(3, &ugrants);
  argint(4, &ngrants);

  if(ureq == 0 || uresp == 0)
    return EIPC_INVAL;
  if(ngrants < 0 || ngrants > NIPC_GRANTS)
    return EIPC_INVAL;
  if(ngrants > 0 && ugrants == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  return do_ipc_send(p, ep, badge, ureq, 1, uresp, ugrants, ngrants);
}

static int
do_ipc_grant_copy(struct proc *self, uint64 rcvid, int gslot, int dir,
                  uint64 offset, uint64 srv_va, uint64 len)
{
  if(rcvid == 0)
    return EIPC_INVAL;
  if(gslot < 0 || gslot >= NIPC_GRANTS)
    return EIPC_INVAL;
  if(dir != IPC_GRANT_TO_CALLER && dir != IPC_GRANT_FROM_CALLER)
    return EIPC_INVAL;
  if(len > 0 && (srv_va >= MAXVA || len > MAXVA - srv_va))
    return EIPC_INVAL;

  struct proc *caller = 0;
  uint64 gen = 0;
  int rc = decode_rcvid(rcvid, &caller, &gen);
  if(rc != EIPC_OK)
    return rc;
  if(caller == self)
    return EIPC_DEAD;

  lock_two_procs(self, caller);
  if(caller->state != BLOCKED_REPLY ||
     caller->ipc_replier != self ||
     caller->ipc_caller_gen != gen ||
     caller->killed){
    unlock_two_procs(self, caller);
    return EIPC_DEAD;
  }

  if(gslot >= caller->ipc_ngrants){
    unlock_two_procs(self, caller);
    return EIPC_PERM;
  }

  struct ipc_grant *g = &caller->ipc_grants[gslot];
  uint16 req_flag = (dir == IPC_GRANT_TO_CALLER) ? IPC_GRANT_W : IPC_GRANT_R;
  if((g->flags & req_flag) == 0){
    unlock_two_procs(self, caller);
    return EIPC_PERM;
  }
  if(offset > (uint64)g->len || len > (uint64)g->len - offset){
    unlock_two_procs(self, caller);
    return EIPC_INVAL;
  }
  if(len == 0){
    unlock_two_procs(self, caller);
    return EIPC_OK;
  }

  uint64 cli_va = g->va + offset;
  caller->ipc_grant_in_use++;
  unlock_two_procs(self, caller);

  int copy_rc;
  if(dir == IPC_GRANT_TO_CALLER)
    copy_rc = uvm_copy_between(caller, cli_va, self, srv_va, len);
  else
    copy_rc = uvm_copy_between(self, srv_va, caller, cli_va, len);

  acquire(&caller->lock);
  caller->ipc_grant_in_use--;
  int need_wake = (caller->ipc_grant_in_use == 0 &&
                   caller->state == SLEEPING &&
                   caller->chan == &caller->ipc_grant_in_use);
  release(&caller->lock);

  if(need_wake)
    wakeup(&caller->ipc_grant_in_use);

  if(copy_rc == 0)
    return EIPC_OK;
  if(copy_rc == -2)
    return EIPC_DEAD;
  return EIPC_INVAL;
}

uint64
sys_ipc_grant_copy(void)
{
  uint64 rcvid, offset, srv_va, len;
  int gslot, dir;
  argaddr(0, &rcvid);
  argint(1, &gslot);
  argint(2, &dir);
  argaddr(3, &offset);
  argaddr(4, &srv_va);
  argaddr(5, &len);
  return do_ipc_grant_copy(myproc(), rcvid, gslot, dir, offset, srv_va, len);
}

uint64
sys_ipc_reply(void)
{
  uint64 rcvid, ureply;
  argaddr(0, &rcvid);
  argaddr(1, &ureply);
  return do_ipc_reply(myproc(), rcvid, ureply);
}

uint64
sys_ipc_reply_recv(void)
{
  int recv_cap;
  uint64 rcvid, ureply, unext_req;
  argint(0, &recv_cap);
  argaddr(1, &rcvid);
  argaddr(2, &ureply);
  argaddr(3, &unext_req);

  struct proc *self = myproc();
  struct ipc_endpoint *ep = 0;
  int rc = lookup_cap(self, recv_cap, CAP_R, &ep, 0);
  if(rc < 0)
    return rc;

  // Step 1: Reply to caller identified by rcvid if ureply != 0.
  // If that caller already exited/was killed (EIPC_DEAD), keep serving.
  if(ureply != 0){
    rc = do_ipc_reply(self, rcvid, ureply);
    if(rc < 0 && rc != EIPC_DEAD)
      return rc;
  } else if(rcvid != 0){
    return EIPC_INVAL;
  }

  // Step 2: Immediately block/receive next incoming message on recv_cap.
  return do_ipc_recv(self, ep, unext_req);
}

uint64
sys_ipc_notify(void)
{
  int cap;
  uint64 bits;
  argint(0, &cap);
  argaddr(1, &bits);

  if(bits == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, 0);
  if(rc < 0)
    return rc;

  acquire(&ep->lock);
  if(ep->recv_refs == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  ep_notify_locked(ep, bits);
  release(&ep->lock);
  return EIPC_OK;
}

#include "types.h"
#include "param.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))

//
// Microkernel-oriented pure IPC subsystem for xv6-riscv.
//
// Contains ONLY software IPC primitives (endpoints, capabilities, synchronous
// rendezvous send/recv, multi-slot deferred RPC call/reply via rcvid, and
// asynchronous notification bitmasks). Hardware interrupt routing and PLIC
// control live separately in irq.c and plic.c.
//
// Lock ordering hierarchy within IPC:
//   1. ep->lock          (per-endpoint spinlock in endpoints[]; NEVER hold two
//                         endpoint locks simultaneously)
//   2. async_lock        (global static AsyncCall slot pool lock)
//   3. p->lock           (per-process spinlock; when locking two procs,
//                         lock_two_procs() always locks lower address first)
//   4. p->mm_lock        (never acquired while holding ep/async/proc locks)
//

enum {
  CAP_BIT_R       = 0,
  CAP_BIT_W       = 1,
  CAP_BIT_GRANT_R = 2,
  CAP_BIT_GRANT_W = 3,
  CAP_BIT_N       = 4,
  NCAP_RIGHTS     = 5,
};

_Static_assert((1U << CAP_BIT_R) == CAP_R, "CAP_BIT_R mismatch");
_Static_assert((1U << CAP_BIT_W) == CAP_W, "CAP_BIT_W mismatch");
_Static_assert((1U << CAP_BIT_GRANT_R) == CAP_GRANT_R, "CAP_BIT_GRANT_R mismatch");
_Static_assert((1U << CAP_BIT_GRANT_W) == CAP_GRANT_W, "CAP_BIT_GRANT_W mismatch");
_Static_assert((1U << CAP_BIT_N) == CAP_N, "CAP_BIT_N mismatch");
_Static_assert(CAP_ALL == ((1U << NCAP_RIGHTS) - 1U), "CAP_ALL mismatch");

struct ipc_sq_node {
  struct ipc_sq_node *next;
  int is_async;
  void *obj;
};

enum async_state {
  ASYNC_FREE = 0,
  ASYNC_PREPARING,
  ASYNC_QUEUED,
  ASYNC_IN_SERVICE,
  ASYNC_COMPLETING,
  ASYNC_COMPLETED,
  ASYNC_DETACHING,
};

struct ipc_async_slot {
  enum async_state state;
  int cancelled;
  struct proc *caller;
  struct ipc_endpoint *target_ep;
  struct ipc_endpoint *reply_ep;
  uint64 reply_ep_epoch;
  struct proc *replier;
  uint64 caller_gen;
  uint64 cookie;
  struct ipc_grant grants[NIPC_GRANTS];
  int ngrants;
  int grant_in_use;
  struct ipc_request_msg req_buf;
  struct ipc_reply_msg reply_buf;
  int ipc_ret;
  struct ipc_sq_node sq_node;
  struct ipc_async_slot *comp_next;
};

struct ipc_endpoint {
  struct spinlock lock;
  uint64 receiver_epoch;            // Monotonic receiver incarnation ID (0 when no CAP_R exists)
  struct proc *receiver;            // Sole process holding CAP_R (0 when none)
  struct proc *recv_waiter;         // Single BLOCKED_RECV waiter (0 if not blocked in recv)
  int refcnt;                       // Total capability slots referencing this endpoint
  int cap_refs[NCAP_RIGHTS];        // Per-right capability slot counts indexed by CAP_BIT_*
  int ksources_refs;                // Kernel input sources attached to current receiver_epoch
  int async_inflight_refs;          // In-flight AsyncCall slots targeting current receiver_epoch
  struct ipc_sq_node *sendq_head;   // FIFO queue of sync procs & async call slots
  struct ipc_sq_node *sendq_tail;
  struct ipc_async_slot *compq_head;// FIFO queue of completed AsyncCall items
  struct ipc_async_slot *compq_tail;
  uint64 notify_pending;            // Asynchronous notification bitmask
};

static struct ipc_endpoint endpoints[NIPC_EP];
static uint64 next_receiver_epoch;
static struct spinlock async_lock;
static struct ipc_async_slot async_pool[NIPC_ASYNC];
static int proc_async_cnt[NPROC];
static struct ipc_sq_node proc_sq_nodes[NPROC];

static uint64
alloc_receiver_epoch(void)
{
  uint64 e = __atomic_add_fetch(&next_receiver_epoch, 1, __ATOMIC_RELAXED);
  if(e == 0)
    e = __atomic_add_fetch(&next_receiver_epoch, 1, __ATOMIC_RELAXED);
  return e;
}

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
sendq_push_node(struct ipc_endpoint *ep, struct ipc_sq_node *node)
{
  node->next = 0;
  if(ep->sendq_tail)
    ep->sendq_tail->next = node;
  else
    ep->sendq_head = node;
  ep->sendq_tail = node;
}

static void
sendq_push(struct ipc_endpoint *ep, struct proc *p)
{
  struct ipc_sq_node *node = &proc_sq_nodes[p->slot];
  node->is_async = 0;
  node->obj = p;
  sendq_push_node(ep, node);
}

static void
sendq_push_async(struct ipc_endpoint *ep, struct ipc_async_slot *slot)
{
  slot->sq_node.is_async = 1;
  slot->sq_node.obj = slot;
  sendq_push_node(ep, &slot->sq_node);
}

static struct ipc_sq_node *
sendq_pop(struct ipc_endpoint *ep)
{
  struct ipc_sq_node *node = ep->sendq_head;
  if(node){
    ep->sendq_head = node->next;
    if(ep->sendq_head == 0)
      ep->sendq_tail = 0;
    node->next = 0;
  }
  return node;
}

static int
sendq_remove_node(struct ipc_endpoint *ep, struct ipc_sq_node *target)
{
  struct ipc_sq_node *prev = 0;
  for(struct ipc_sq_node *cur = ep->sendq_head; cur != 0; prev = cur, cur = cur->next){
    if(cur == target){
      if(prev)
        prev->next = cur->next;
      else
        ep->sendq_head = cur->next;
      if(ep->sendq_tail == cur)
        ep->sendq_tail = prev;
      cur->next = 0;
      return 1;
    }
  }
  return 0;
}

static int
sendq_remove(struct ipc_endpoint *ep, struct proc *target)
{
  return sendq_remove_node(ep, &proc_sq_nodes[target->slot]);
}

static void
compq_push_locked(struct ipc_endpoint *ep, struct ipc_async_slot *s)
{
  s->comp_next = 0;
  if(ep->compq_tail)
    ep->compq_tail->comp_next = s;
  else
    ep->compq_head = s;
  ep->compq_tail = s;
}

static struct ipc_async_slot *
compq_pop_locked(struct ipc_endpoint *ep)
{
  struct ipc_async_slot *s = ep->compq_head;
  if(s){
    ep->compq_head = s->comp_next;
    if(ep->compq_head == 0)
      ep->compq_tail = 0;
    s->comp_next = 0;
  }
  return s;
}

static int
compq_remove_locked(struct ipc_endpoint *ep, struct ipc_async_slot *target)
{
  struct ipc_async_slot *prev = 0;
  for(struct ipc_async_slot *cur = ep->compq_head; cur != 0; prev = cur, cur = cur->comp_next){
    if(cur == target){
      if(prev)
        prev->comp_next = cur->comp_next;
      else
        ep->compq_head = cur->comp_next;
      if(ep->compq_tail == cur)
        ep->compq_tail = prev;
      cur->comp_next = 0;
      return 1;
    }
  }
  return 0;
}

static struct proc *
take_recv_waiter_locked(struct ipc_endpoint *ep)
{
  struct proc *r = ep->recv_waiter;
  ep->recv_waiter = 0;
  return r;
}

void
ipcinit(void)
{
  next_receiver_epoch = 0;
  initlock(&async_lock, "ipc_async");
  memset(async_pool, 0, sizeof(async_pool));
  memset(proc_async_cnt, 0, sizeof(proc_async_cnt));
  memset(proc_sq_nodes, 0, sizeof(proc_sq_nodes));
  for(int i = 0; i < NIPC_EP; i++){
    initlock(&endpoints[i].lock, "ipc_ep");
    endpoints[i].receiver_epoch = 0;
    endpoints[i].receiver = 0;
    endpoints[i].recv_waiter = 0;
    endpoints[i].refcnt = 0;
    memset(endpoints[i].cap_refs, 0, sizeof(endpoints[i].cap_refs));
    endpoints[i].ksources_refs = 0;
    endpoints[i].async_inflight_refs = 0;
    endpoints[i].sendq_head = 0;
    endpoints[i].sendq_tail = 0;
    endpoints[i].compq_head = 0;
    endpoints[i].compq_tail = 0;
    endpoints[i].notify_pending = 0;
  }
}

// Return non-zero if any current data-plane sender/notifier (CAP_W / CAP_N),
// control-plane producer-minting authority (CAP_GRANT_W), epoch-attached
// kernel source, or pending AsyncCall completion exists on ep.
// Caller must hold ep->lock.
static int
ep_has_potential_producers_locked(const struct ipc_endpoint *ep)
{
  return ep->cap_refs[CAP_BIT_W] > 0 ||
         ep->cap_refs[CAP_BIT_N] > 0 ||
         ep->cap_refs[CAP_BIT_GRANT_W] > 0 ||
         ep->ksources_refs > 0 ||
         ep->async_inflight_refs > 0 ||
         ep->compq_head != 0;
}

// Account for one newly installed capability slot holding `rights` on `ep`.
// Caller must hold ep->lock and, when `rights & CAP_R`, must have already
// verified `ep->receiver == 0` and bound `ep->receiver`.
static void
ep_hold_caps_locked(struct ipc_endpoint *ep, uint32 rights)
{
  if(rights == 0 || (rights & ~CAP_ALL) != 0)
    panic("ep_hold_caps_locked: invalid rights");
  if(ep->refcnt < 0)
    panic("ep_hold_caps_locked: refcnt underflow");
  if(ep->refcnt == 0){
    for(int b = 0; b < NCAP_RIGHTS; b++){
      if(ep->cap_refs[b] != 0)
        panic("ep_hold_caps_locked: stale cap_refs");
    }
  }

  ep->refcnt++;
  for(int b = 0; b < NCAP_RIGHTS; b++){
    if(rights & (1U << b)){
      if(ep->cap_refs[b] < 0)
        panic("ep_hold_caps_locked: cap_refs underflow");
      ep->cap_refs[b]++;
    }
  }

  if(ep->cap_refs[CAP_BIT_R] < 0 || ep->cap_refs[CAP_BIT_R] > 1 ||
     (ep->cap_refs[CAP_BIT_R] == 1) != (ep->receiver != 0))
    panic("ep_hold_caps_locked: CAP_R invariant");
}

// Account for closing one capability slot holding `rights` on `ep`.
// Caller must hold ep->lock and, when `rights & CAP_R`, must have already
// cleared `ep->receiver` and detached epoch-bound `ep->ksources_refs`.
static void
ep_drop_caps_locked(struct ipc_endpoint *ep, uint32 rights)
{
  if(rights == 0 || (rights & ~CAP_ALL) != 0)
    panic("ep_drop_caps_locked: invalid rights");

  for(int b = 0; b < NCAP_RIGHTS; b++){
    if(rights & (1U << b)){
      if(ep->cap_refs[b] <= 0)
        panic("ep_drop_caps_locked: cap_refs underflow");
      ep->cap_refs[b]--;
    }
  }

  if(ep->refcnt <= 0)
    panic("ep_drop_caps_locked: refcnt underflow");
  ep->refcnt--;

  if(ep->cap_refs[CAP_BIT_R] < 0 || ep->cap_refs[CAP_BIT_R] > 1 ||
     (ep->cap_refs[CAP_BIT_R] == 1) != (ep->receiver != 0))
    panic("ep_drop_caps_locked: CAP_R invariant");

  if(ep->refcnt == 0){
    for(int b = 0; b < NCAP_RIGHTS; b++){
      if(ep->cap_refs[b] != 0)
        panic("ep_drop_caps_locked: refcnt invariant");
    }
    if(ep->receiver != 0 || ep->ksources_refs != 0 ||
       ep->async_inflight_refs != 0 || ep->compq_head != 0)
      panic("ep_drop_caps_locked: refcnt invariant");
  }
}

// Allocate a free capability slot in p (caller is p itself or holds lock_two_procs).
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

#define IPC_RCVID_ASYNC_BIT 1ULL
#define IPC_RCVID_IDX_SHIFT 1
#define IPC_RCVID_IDX_BITS  7
#define IPC_RCVID_IDX_MASK  ((1ULL << IPC_RCVID_IDX_BITS) - 1)
#define IPC_RCVID_GEN_SHIFT (IPC_RCVID_IDX_SHIFT + IPC_RCVID_IDX_BITS)
#define IPC_RCVID_GEN_MASK  ((1ULL << (64 - IPC_RCVID_GEN_SHIFT)) - 1)

_Static_assert(NPROC <= (1 << IPC_RCVID_IDX_BITS), "NPROC exceeds IPC_RCVID_IDX_BITS");
_Static_assert(NIPC_ASYNC <= (1 << IPC_RCVID_IDX_BITS), "NIPC_ASYNC exceeds IPC_RCVID_IDX_BITS");

static int
decode_rcvid(uint64 rcvid, int *is_async_out, struct proc **caller_out,
             struct ipc_async_slot **slot_out, uint64 *gen_out)
{
  if(rcvid == 0)
    return EIPC_INVAL;
  int is_async = (int)(rcvid & IPC_RCVID_ASYNC_BIT);
  int idx = (int)((rcvid >> IPC_RCVID_IDX_SHIFT) & IPC_RCVID_IDX_MASK);
  uint64 gen = rcvid >> IPC_RCVID_GEN_SHIFT;
  if(gen == 0)
    return EIPC_INVAL;

  if(is_async){
    if(idx < 0 || idx >= NIPC_ASYNC)
      return EIPC_INVAL;
    if(slot_out)
      *slot_out = &async_pool[idx];
    if(caller_out)
      *caller_out = 0;
  } else {
    if(idx < 0 || idx >= NPROC)
      return EIPC_INVAL;
    if(caller_out)
      *caller_out = &proc[idx];
    if(slot_out)
      *slot_out = 0;
  }
  if(is_async_out)
    *is_async_out = is_async;
  if(gen_out)
    *gen_out = gen;
  return EIPC_OK;
}

// Bind sync caller to server srv for a pending reply and mint an ABA-safe rcvid.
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
  return (gen << IPC_RCVID_GEN_SHIFT) | ((uint64)cidx << IPC_RCVID_IDX_SHIFT);
}

// Bind an AsyncCall slot to server srv and mint an ABA-safe async rcvid.
// Caller must hold async_lock and srv->lock.
static uint64
bind_reply_async_locked(struct proc *srv, struct ipc_async_slot *slot)
{
  uint64 gen = (++srv->ipc_reply_gen) & IPC_RCVID_GEN_MASK;
  if(gen == 0)
    gen = (++srv->ipc_reply_gen) & IPC_RCVID_GEN_MASK;

  int aidx = (int)(slot - async_pool);
  slot->state = ASYNC_IN_SERVICE;
  slot->replier = srv;
  slot->caller_gen = gen;
  return (gen << IPC_RCVID_GEN_SHIFT) | ((uint64)aidx << IPC_RCVID_IDX_SHIFT) | IPC_RCVID_ASYNC_BIT;
}

// Free an AsyncCall slot and decrement its caller's quota.
// Caller must hold async_lock.
static void
async_free_slot_locked(struct ipc_async_slot *s)
{
  struct proc *caller = s->caller;
  if(caller != 0){
    if(proc_async_cnt[caller->slot] <= 0)
      panic("async_free_slot_locked: quota underflow");
    proc_async_cnt[caller->slot]--;
  }
  memset(s, 0, sizeof(*s));
  s->state = ASYNC_FREE;
}

// Wake caller if sleeping in cancel_caller_async_slots() waiting for drain.
// Caller must hold async_lock (preserves async_lock -> p->lock order).
static int
async_wake_drain_locked(struct proc *caller)
{
  if(caller == 0)
    return 0;
  int woke = 0;
  acquire(&caller->lock);
  if(caller->state == SLEEPING && caller->chan == &caller->ipc_grant_in_use){
    caller->state = RUNNABLE;
    woke = 1;
  }
  release(&caller->lock);
  return woke;
}

static struct proc *ep_notify_locked(struct ipc_endpoint *ep, uint64 bits, int defer_wakeup);
static void ep_wake_dead_queues(struct ipc_endpoint *ep, struct ipc_async_slot **dead_async_out);

// Finalize delivery of an ASYNC_COMPLETING slot onto its reply_ep->compq
// (or discard & free it if caller cancelled or reply_ep epoch ended).
// Caller must hold NO locks (except push_off() when handoff_out != 0).
static int
async_finish_complete(struct ipc_async_slot *s, struct proc **handoff_out)
{
  struct ipc_endpoint *rep_ep = s->reply_ep;
  uint64 rep_epoch = s->reply_ep_epoch;
  struct proc *woken_recv = 0;
  int woke_drain = 0;
  int delivered = 0;

  acquire(&rep_ep->lock);
  acquire(&async_lock);

  int ep_live = (rep_ep->receiver != 0 && rep_ep->receiver_epoch == rep_epoch);
  if(ep_live){
    if(rep_ep->async_inflight_refs <= 0)
      panic("async_finish_complete: inflight underflow");
    rep_ep->async_inflight_refs--;
  }

  if(ep_live && !s->cancelled){
    s->state = ASYNC_COMPLETED;
    compq_push_locked(rep_ep, s);
    release(&async_lock);
    woken_recv = ep_notify_locked(rep_ep, IPC_NOTIFY_ASYNC, handoff_out != 0);
    release(&rep_ep->lock);
    delivered = 1;
  } else {
    struct proc *caller = s->caller;
    if(s->cancelled)
      woke_drain = async_wake_drain_locked(caller);
    async_free_slot_locked(s);
    release(&async_lock);
    if(ep_live)
      ep_wake_dead_queues(rep_ep, 0);
    release(&rep_ep->lock);
  }

  if(handoff_out){
    if(woken_recv != 0)
      *handoff_out = woken_recv;
    else
      pop_off();
  }
  if(woke_drain)
    wakeup_one_idle_cpu();

  return delivered ? EIPC_OK : EIPC_DEAD;
}

static void
async_finish_dead_list(struct ipc_async_slot *head)
{
  while(head != 0){
    struct ipc_async_slot *next = head->comp_next;
    head->comp_next = 0;
    async_finish_complete(head, 0);
    head = next;
  }
}

// Drain and free all completed AsyncCall items sitting on ep->compq.
// Caller must hold ep->lock.
static void
ep_drain_compq_locked(struct ipc_endpoint *ep)
{
  int woke = 0;
  acquire(&async_lock);
  struct ipc_async_slot *s;
  while((s = compq_pop_locked(ep)) != 0){
    if(s->cancelled && async_wake_drain_locked(s->caller))
      woke++;
    async_free_slot_locked(s);
  }
  release(&async_lock);
  if(woke > 0)
    wakeup_n_idle_cpus(woke);
}

// Clear an inverted BLOCKED_REPLY tracking mark when caller leaves BLOCKED_REPLY.
// Caller must hold caller->lock.
static void
clear_inverted_wait_locked(struct proc *caller)
{
  if(caller->ipc_inverted_wait){
    struct proc *replier = caller->ipc_replier;
    caller->ipc_inverted_wait = 0;
    if(replier != 0)
      __atomic_fetch_sub(&replier->ipc_inverted_waiters, 1, __ATOMIC_ACQ_REL);
  }
}

// Cancel one specific pending caller identified by rcvid on server srv.
static void
cancel_reply_rcvid(struct proc *srv, uint64 rcvid, int err)
{
  int is_async = 0;
  struct proc *caller = 0;
  struct ipc_async_slot *slot = 0;
  uint64 gen = 0;
  if(decode_rcvid(rcvid, &is_async, &caller, &slot, &gen) != EIPC_OK)
    return;

  if(is_async){
    int matched = 0;
    acquire(&async_lock);
    if(slot->state == ASYNC_IN_SERVICE &&
       slot->replier == srv &&
       slot->caller_gen == gen){
      slot->state = ASYNC_COMPLETING;
      slot->replier = 0;
      slot->caller_gen = 0;
      slot->ipc_ret = err;
      memset(&slot->reply_buf, 0, sizeof(slot->reply_buf));
      matched = 1;
    }
    release(&async_lock);
    if(matched)
      async_finish_complete(slot, 0);
    return;
  }

  if(caller == srv)
    return;

  int woke = 0;
  lock_two_procs(srv, caller);
  if(caller->state == BLOCKED_REPLY &&
     caller->ipc_replier == srv &&
     caller->ipc_caller_gen == gen){
    clear_inverted_wait_locked(caller);
    caller->ipc_replier = 0;
    caller->ipc_caller_gen = 0;
    caller->ipc_ret = err;
    caller->state = RUNNABLE;
    woke = 1;
  }
  unlock_two_procs(srv, caller);
  if(woke)
    wakeup_one_idle_cpu();
}

// Cancel all unanswered sync & async callers attached to server srv with error err.
static void
cancel_all_pending_callers(struct proc *srv, int err)
{
  int woke = 0;
  for(int i = 0; i < NPROC; i++){
    struct proc *caller = &proc[i];
    if(caller == srv)
      continue;
    if(READ_ONCE(caller->state) != BLOCKED_REPLY)
      continue;
    lock_two_procs(srv, caller);
    if(caller->state == BLOCKED_REPLY && caller->ipc_replier == srv){
      clear_inverted_wait_locked(caller);
      caller->ipc_replier = 0;
      caller->ipc_caller_gen = 0;
      caller->ipc_ret = err;
      caller->state = RUNNABLE;
      woke++;
    }
    unlock_two_procs(srv, caller);
  }
  if(woke > 0)
    wakeup_n_idle_cpus(woke);

  struct ipc_async_slot *dead_async = 0;
  acquire(&async_lock);
  for(int i = 0; i < NIPC_ASYNC; i++){
    struct ipc_async_slot *s = &async_pool[i];
    if(s->state == ASYNC_IN_SERVICE && s->replier == srv){
      s->state = ASYNC_COMPLETING;
      s->replier = 0;
      s->caller_gen = 0;
      s->ipc_ret = err;
      memset(&s->reply_buf, 0, sizeof(s->reply_buf));
      s->comp_next = dead_async;
      dead_async = s;
    }
  }
  release(&async_lock);

  if(dead_async != 0)
    async_finish_dead_list(dead_async);
}

// Wake queued senders or waiting receiver when an endpoint loses its receiver
// or all current and potential producers (CAP_W, CAP_N, CAP_GRANT_W, ksources_refs,
// async_inflight_refs, compq). Caller must hold ep->lock.
// Any queued AsyncCall slots popped on receiver death are returned via dead_async_out
// so the caller can complete them AFTER releasing ep->lock.
static void
ep_wake_dead_queues(struct ipc_endpoint *ep, struct ipc_async_slot **dead_async_out)
{
  int woke = 0;
  if(ep->receiver == 0){
    struct ipc_sq_node *node;
    while((node = sendq_pop(ep)) != 0){
      if(node->is_async){
        struct ipc_async_slot *slot = (struct ipc_async_slot *)node->obj;
        acquire(&async_lock);
        if(slot->state == ASYNC_QUEUED){
          slot->state = ASYNC_COMPLETING;
          slot->ipc_ret = EIPC_DEAD;
          memset(&slot->reply_buf, 0, sizeof(slot->reply_buf));
          if(dead_async_out){
            slot->comp_next = *dead_async_out;
            *dead_async_out = slot;
          }
        }
        release(&async_lock);
      } else {
        struct proc *s = (struct proc *)node->obj;
        acquire(&s->lock);
        s->ipc_wait_ep = 0;
        s->ipc_wait_gen = 0;
        s->ipc_ret = EIPC_DEAD;
        s->state = RUNNABLE;
        release(&s->lock);
        woke++;
      }
    }
  }
  if(!ep_has_potential_producers_locked(ep) && ep->notify_pending == 0){
    struct proc *r = take_recv_waiter_locked(ep);
    if(r != 0){
      acquire(&r->lock);
      r->ipc_wait_ep = 0;
      r->ipc_wait_gen = 0;
      r->ipc_ret = EIPC_DEAD;
      r->state = RUNNABLE;
      release(&r->lock);
      woke++;
    }
  }
  if(woke > 0)
    wakeup_n_idle_cpus(woke);
}

// Cancel queued kernel RPCs targeted at a pre-exec receiver incarnation while
// keeping anonymous user-space requests (sync & async) queued across exec().
// Caller holds ep->lock.
static void
ep_cancel_targeted_senders_locked(struct ipc_endpoint *ep)
{
  int woke = 0;
  struct ipc_sq_node *prev = 0;
  struct ipc_sq_node *cur = ep->sendq_head;
  while(cur != 0){
    struct ipc_sq_node *next = cur->next;
    if(!cur->is_async){
      struct proc *p = (struct proc *)cur->obj;
      if(p->ipc_wait_gen != 0){
        if(prev)
          prev->next = next;
        else
          ep->sendq_head = next;
        if(ep->sendq_tail == cur)
          ep->sendq_tail = prev;
        cur->next = 0;

        acquire(&p->lock);
        p->ipc_wait_ep = 0;
        p->ipc_wait_gen = 0;
        p->ipc_ret = EIPC_DEAD;
        p->state = RUNNABLE;
        release(&p->lock);
        woke++;
        cur = next;
        continue;
      }
    }
    prev = cur;
    cur = next;
  }
  if(woke > 0)
    wakeup_n_idle_cpus(woke);
}

// Deliver an asynchronous notification bitmask to ep (non-blocking, ISR-safe).
// Caller must hold ep->lock. Returns woken receiver proc if a waiter was woken.
static struct proc *
ep_notify_locked(struct ipc_endpoint *ep, uint64 bits, int defer_wakeup)
{
  if(bits == 0)
    return 0;

  struct proc *r = take_recv_waiter_locked(ep);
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
    r->ipc_wait_gen = 0;
    r->ipc_ret = EIPC_OK;
    r->state = RUNNABLE;
    release(&r->lock);
    if(!defer_wakeup)
      wakeup_one_idle_cpu();
    return r;
  } else {
    ep->notify_pending |= bits;
    return 0;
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
    if(ep->receiver == 0 || ep->receiver_epoch == 0){
      release(&ep->lock);
      return EIPC_DEAD;
    }
    *ep_gen_out = ep->receiver_epoch;
    release(&ep->lock);
  }
  if(ep_out)
    *ep_out = ep;
  if(badge_out)
    *badge_out = badge;
  return EIPC_OK;
}

int
ipc_ep_epoch_alive(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0 || ep_gen == 0)
    return 0;
  acquire(&ep->lock);
  int alive = (ep->receiver != 0 && ep->receiver_epoch == ep_gen);
  release(&ep->lock);
  return alive;
}

int
ipc_ep_attach_ksource(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0)
    return EIPC_INVAL;
  acquire(&ep->lock);
  if(ep_gen == 0 || ep->receiver == 0 || ep->receiver_epoch != ep_gen){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  ep->ksources_refs++;
  release(&ep->lock);
  return EIPC_OK;
}

void
ipc_ep_detach_ksource(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0 || ep_gen == 0)
    return;
  acquire(&ep->lock);
  if(ep->receiver != 0 && ep->receiver_epoch == ep_gen && ep->ksources_refs > 0){
    ep->ksources_refs--;
    ep_wake_dead_queues(ep, 0);
  }
  release(&ep->lock);
}

void
ipc_ep_notify(struct ipc_endpoint *ep, uint64 ep_gen, uint64 bits)
{
  if(ep == 0 || ep_gen == 0)
    return;
  acquire(&ep->lock);
  if(ep->receiver != 0 && ep->receiver_epoch == ep_gen)
    (void)ep_notify_locked(ep, bits, 0);
  release(&ep->lock);
}

// Enforce strict process-bound DAG dependency topology order on blocking IPC:
// - A parent holding a newly tiered child in BLOCKED_REPLY (inverted edge) has
//   out-degree 0 until it replies, preventing N-hop cycles.
// - Untiered processes (topo_tier == PROC_TIER_FREE) may freely communicate among
//   themselves and call down into tiered services.
// - Tiered processes (topo_tier > PROC_TIER_FREE) may ONLY block on strictly
//   higher-numbered downstream receiver processes (caller_tier < recv_tier),
//   truncating lateral same-tier, upward service, and upward user callbacks.
// Caller must hold ep->lock and have verified ep->receiver != 0.
static int
ipc_check_topo_locked(struct proc *self, struct ipc_endpoint *ep)
{
  if(__atomic_load_n(&self->ipc_inverted_waiters, __ATOMIC_ACQUIRE) > 0)
    return EIPC_TOPO;
  int caller_tier = __atomic_load_n(&self->topo_tier, __ATOMIC_RELAXED);
  if(caller_tier == PROC_TIER_FREE)
    return EIPC_OK;
  int recv_tier = __atomic_load_n(&ep->receiver->topo_tier, __ATOMIC_ACQUIRE);
  if(caller_tier >= recv_tier)
    return EIPC_TOPO;
  return EIPC_OK;
}
// Non-interruptible synchronous kernel-originated RPC (sender_pid = 0).
static void drain_and_clear_grants_locked(struct proc *self);

// Synchronous kernel-originated RPC with an optional single memory grant.
// When is_kgrant != 0, buf_va is a kernel buffer copied via uvm_copy_kbuf();
// when is_kgrant == 0, buf_va is a user virtual address in myproc() copied via
// uvm_copy_between(). When check_topo != 0, enforces myproc()->topo_tier DAG order.
// Non-interruptible by user kill().
static int
ipc_kcall_grant_common(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
                       const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                       uint64 buf_va, uint32 len, uint16 flags, int is_kgrant,
                       int check_topo)
{
  if(ep == 0 || req == 0 || resp == 0)
    return EIPC_INVAL;
  if(len > 0){
    if((flags & ~IPC_GRANT_ALL) != 0 || flags == 0)
      return EIPC_INVAL;
    if(is_kgrant){
      if(buf_va == 0)
        return EIPC_INVAL;
    } else if(buf_va >= MAXVA || (uint64)len > MAXVA - buf_va){
      return EIPC_INVAL;
    }
  }

  if(req->tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;

  struct proc *self_proc = myproc();
  memset(&self_proc->ipc_buf, 0, sizeof(self_proc->ipc_buf));
  self_proc->ipc_buf.tag = req->tag;
  self_proc->ipc_buf.badge = badge;
  memmove(self_proc->ipc_buf.data, req->data, sizeof(self_proc->ipc_buf.data));
  if(len > 0){
    self_proc->ipc_buf.grant_len[0] = len;
    self_proc->ipc_buf.grant_flags[0] = flags;
  }

  acquire(&ep->lock);
  if(ep_gen == 0 || ep->receiver == 0 || ep->receiver_epoch != ep_gen){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  if(ep->receiver == self_proc){
    release(&ep->lock);
    return EIPC_BUSY;
  }
  if(check_topo && ipc_check_topo_locked(self_proc, ep) != EIPC_OK){
    release(&ep->lock);
    return EIPC_TOPO;
  }

  struct proc *srv_proc = take_recv_waiter_locked(ep);
  if(srv_proc != 0){
    lock_two_procs(self_proc, srv_proc);
    uint64 rcvid = bind_reply_caller_locked(srv_proc, self_proc);

    if(len > 0){
      self_proc->ipc_grants[0].va = buf_va;
      self_proc->ipc_grants[0].len = len;
      self_proc->ipc_grants[0].flags = flags;
      self_proc->ipc_ngrants = 1;
      self_proc->ipc_kgrant = is_kgrant ? 1 : 0;
    } else {
      self_proc->ipc_ngrants = 0;
      self_proc->ipc_kgrant = 0;
    }
    self_proc->ipc_nonintr = 1;
    self_proc->ipc_cap_grant_rem = 0;

    srv_proc->ipc_buf = self_proc->ipc_buf;
    srv_proc->ipc_buf.rcvid = rcvid;
    srv_proc->ipc_wait_ep = 0;
    srv_proc->ipc_wait_gen = 0;
    srv_proc->ipc_ret = EIPC_OK;
    srv_proc->state = RUNNABLE;

    self_proc->ipc_wait_ep = 0;
    self_proc->ipc_wait_gen = 0;
    self_proc->ipc_ret = EIPC_OK;
    self_proc->state = BLOCKED_REPLY;

    release(&srv_proc->lock);
    release(&ep->lock);
    sched_set_next(srv_proc);

    sched();
    drain_and_clear_grants_locked(self_proc);
    self_proc->ipc_nonintr = 0;
    int ret = self_proc->ipc_ret;
    if(ret == EIPC_OK)
      *resp = self_proc->ipc_reply_buf;
    release(&self_proc->lock);
    return ret;
  }

  acquire(&self_proc->lock);
  if(len > 0){
    self_proc->ipc_grants[0].va = buf_va;
    self_proc->ipc_grants[0].len = len;
    self_proc->ipc_grants[0].flags = flags;
    self_proc->ipc_ngrants = 1;
    self_proc->ipc_kgrant = is_kgrant ? 1 : 0;
  } else {
    self_proc->ipc_ngrants = 0;
    self_proc->ipc_kgrant = 0;
  }
  self_proc->ipc_nonintr = 1;
  self_proc->ipc_cap_grant_rem = 0;
  self_proc->ipc_need_reply = 1;
  self_proc->ipc_wait_ep = ep;
  self_proc->ipc_wait_gen = ep_gen;
  self_proc->ipc_ret = EIPC_OK;
  self_proc->state = BLOCKED_SEND;
  sendq_push(ep, self_proc);

  release(&ep->lock);
  sched();
  drain_and_clear_grants_locked(self_proc);
  self_proc->ipc_nonintr = 0;
  int ret = self_proc->ipc_ret;
  if(ret == EIPC_OK)
    *resp = self_proc->ipc_reply_buf;
  release(&self_proc->lock);
  return ret;
}

int
ipc_kcall_grant(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
                const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                void *kbuf, uint32 klen, uint16 kflags)
{
  return ipc_kcall_grant_common(ep, ep_gen, badge, req, resp,
                                (uint64)kbuf, klen, kflags, 1, 1);
}

int
ipc_kcall(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
          const struct ipc_request_msg *req, struct ipc_reply_msg *resp)
{
  return ipc_kcall_grant_common(ep, ep_gen, badge, req, resp, 0, 0, 0, 1, 1);
}

// Post-capability-teardown kernel RPC used exclusively by kexit() -> proc_notify_exit()
// AFTER ipc_proc_clear_image() and ipc_proc_close_caps() have closed all capabilities
// and cancelled all pending callers (proving myproc() has zero incoming wait edges).
int
ipc_kcall_teardown(struct ipc_endpoint *ep, uint64 ep_gen, uint64 badge,
                   const struct ipc_request_msg *req, struct ipc_reply_msg *resp)
{
  struct proc *self = myproc();
  for(int i = 0; i < NOIPC; i++){
    if(self->ipc_caps[i].used)
      panic("ipc_kcall_teardown: live cap");
  }
  return ipc_kcall_grant_common(ep, ep_gen, badge, req, resp, 0, 0, 0, 1, 0);
}

static void cancel_caller_async_slots(struct proc *p, struct ipc_endpoint *filter_ep, uint64 filter_epoch);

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
  memset(p->ipc_caps[cap].name, 0, sizeof(p->ipc_caps[cap].name));

  int detach_irq = 0;
  uint64 dead_epoch = 0;
  struct ipc_async_slot *dead_async = 0;
  acquire(&ep->lock);
  if(rights & CAP_R){
    if(ep->receiver != p)
      panic("ipc_close_slot: CAP_R owner mismatch");
    if(ep->recv_waiter == p)
      ep->recv_waiter = 0;
    dead_epoch = ep->receiver_epoch;
    ep->receiver = 0;
    ep->receiver_epoch = 0;
    ep->notify_pending = 0;
    ep->async_inflight_refs = 0;
    ep_drain_compq_locked(ep);
    if(ep->ksources_refs > 0){
      detach_irq = 1;
      ep->ksources_refs = 0;
    }
  }
  ep_drop_caps_locked(ep, rights);
  ep_wake_dead_queues(ep, &dead_async);
  if(ep->refcnt == 0)
    ep->notify_pending = 0;
  release(&ep->lock);

  if(dead_async != 0)
    async_finish_dead_list(dead_async);
  if((rights & CAP_R) && dead_epoch != 0)
    cancel_caller_async_slots(p, ep, dead_epoch);
  if(detach_irq)
    irq_unbind_ep(ep, dead_epoch);

  return EIPC_OK;
}

// Lifecycle hooks called from proc.c and exec.c
void
ipc_proc_init(struct proc *p)
{
  __atomic_store_n(&p->topo_tier, PROC_TIER_FREE, __ATOMIC_RELEASE);
  memset(p->ipc_caps, 0, sizeof(p->ipc_caps));
  memset(&p->ipc_buf, 0, sizeof(p->ipc_buf));
  memset(&p->ipc_reply_buf, 0, sizeof(p->ipc_reply_buf));
  p->ipc_ret = 0;
  p->ipc_need_reply = 0;
  p->ipc_wait_ep = 0;
  p->ipc_wait_gen = 0;
  p->ipc_replier = 0;
  p->ipc_caller_gen = 0;
  p->ipc_nonintr = 0;
  memset(p->ipc_grants, 0, sizeof(p->ipc_grants));
  p->ipc_ngrants = 0;
  p->ipc_kgrant = 0;
  p->ipc_grant_in_use = 0;
  p->ipc_cap_grant_rem = 0;
  p->ipc_inverted_wait = 0;
  __atomic_store_n(&p->ipc_inverted_waiters, 0, __ATOMIC_RELEASE);
  proc_sq_nodes[p->slot].next = 0;
  proc_sq_nodes[p->slot].is_async = 0;
  proc_sq_nodes[p->slot].obj = p;
  acquire(&async_lock);
  proc_async_cnt[p->slot] = 0;
  release(&async_lock);
}

void
ipc_proc_fork(struct proc *parent, struct proc *child)
{
  int ptier = __atomic_load_n(&parent->topo_tier, __ATOMIC_ACQUIRE);
  __atomic_store_n(&child->topo_tier, ptier, __ATOMIC_RELEASE);

  for(int i = 0; i < NOIPC; i++){
    if(!parent->ipc_caps[i].used)
      continue;
    uint32 rights = parent->ipc_caps[i].rights;
    // Only pure data-plane producer capabilities (CAP_W / CAP_N) inherit across
    // fork(). CAP_R (unique receiver identity) and CAP_GRANT_* (control-plane
    // authorities) are non-inheritable and must be delegated via ipc_grant_cap().
    if((rights & (CAP_R | CAP_GRANT_R | CAP_GRANT_W)) != 0)
      continue;

    struct ipc_endpoint *ep = parent->ipc_caps[i].ep;
    acquire(&ep->lock);
    ep_hold_caps_locked(ep, rights);
    release(&ep->lock);
    child->ipc_caps[i] = parent->ipc_caps[i];
  }
}

static void
ep_reset_receiver_image(struct proc *p, struct ipc_endpoint *ep)
{
  int detach_irq = 0;
  uint64 old_epoch = 0;

  acquire(&ep->lock);
  if(ep->receiver != p)
    panic("ep_reset_receiver_image: CAP_R owner mismatch");
  if(ep->recv_waiter == p)
    ep->recv_waiter = 0;
  old_epoch = ep->receiver_epoch;
  ep->receiver_epoch = alloc_receiver_epoch();
  ep->async_inflight_refs = 0;
  ep_drain_compq_locked(ep);
  ep->notify_pending &= ~IPC_NOTIFY_ASYNC;
  ep_cancel_targeted_senders_locked(ep);
  if(ep->ksources_refs > 0){
    detach_irq = 1;
    ep->ksources_refs = 0;
    ep->notify_pending = 0;
  }
  release(&ep->lock);

  if(!detach_irq)
    return;

  // Old-epoch IRQ deliveries are already rejected by ep_gen in ipc_ep_notify(),
  // so do not clear notify_pending a second time and drop valid new-epoch CAP_N bits.
  irq_unbind_ep(ep, old_epoch);
}

// Cancel and drain AsyncCall slots initiated by p (either all slots when
// filter_ep == 0, or slots bound to (filter_ep, filter_epoch) on reply_cap close).
// Preserves strict ep->lock -> async_lock -> p->lock order.
static void
cancel_caller_async_slots(struct proc *p, struct ipc_endpoint *filter_ep,
                          uint64 filter_epoch)
{
  for(;;){
    struct ipc_endpoint *queued_ep = 0;
    struct ipc_endpoint *detach_ep = 0;
    struct ipc_endpoint *comp_ep = 0;
    int need_wait = 0;

    acquire(&async_lock);
    if(proc_async_cnt[p->slot] == 0){
      release(&async_lock);
      return;
    }

    for(int i = 0; i < NIPC_ASYNC; i++){
      struct ipc_async_slot *s = &async_pool[i];
      if(s->state == ASYNC_FREE || s->caller != p)
        continue;
      if(filter_ep != 0 &&
         (s->reply_ep != filter_ep || s->reply_ep_epoch != filter_epoch))
        continue;
      s->cancelled = 1;
      if(s->state == ASYNC_QUEUED){
        if(queued_ep == 0)
          queued_ep = s->target_ep;
      } else if(s->state == ASYNC_DETACHING){
        if(detach_ep == 0)
          detach_ep = s->reply_ep;
      } else if(s->state == ASYNC_COMPLETED){
        if(comp_ep == 0)
          comp_ep = s->reply_ep;
      } else if(s->state == ASYNC_IN_SERVICE){
        if(s->grant_in_use > 0){
          need_wait = 1;
        } else {
          s->replier = 0;
          s->caller_gen = 0;
          s->state = ASYNC_DETACHING;
          if(detach_ep == 0)
            detach_ep = s->reply_ep;
        }
      } else if(s->state == ASYNC_COMPLETING){
        need_wait = 1;
      }
    }

    if(queued_ep == 0 && detach_ep == 0 && comp_ep == 0){
      if(!need_wait){
        if(filter_ep == 0 && proc_async_cnt[p->slot] != 0)
          panic("cancel_caller_async_slots: quota leak");
        release(&async_lock);
        return;
      }
      acquire(&p->lock);
      release(&async_lock);
      p->chan = &p->ipc_grant_in_use;
      p->state = SLEEPING;
      sched();
      p->chan = 0;
      release(&p->lock);
      continue;
    }
    release(&async_lock);

    if(queued_ep != 0){
      acquire(&queued_ep->lock);
      acquire(&async_lock);
      for(int i = 0; i < NIPC_ASYNC; i++){
        struct ipc_async_slot *s = &async_pool[i];
        if(s->caller == p && s->state == ASYNC_QUEUED &&
           s->target_ep == queued_ep &&
           (filter_ep == 0 ||
            (s->reply_ep == filter_ep && s->reply_ep_epoch == filter_epoch))){
          sendq_remove_node(queued_ep, &s->sq_node);
          s->cancelled = 1;
          s->state = ASYNC_DETACHING;
        }
      }
      release(&async_lock);
      release(&queued_ep->lock);
    }

    if(detach_ep != 0){
      acquire(&detach_ep->lock);
      acquire(&async_lock);
      for(int i = 0; i < NIPC_ASYNC; i++){
        struct ipc_async_slot *s = &async_pool[i];
        if(s->caller == p && s->state == ASYNC_DETACHING &&
           s->reply_ep == detach_ep &&
           (filter_ep == 0 ||
            (s->reply_ep == filter_ep && s->reply_ep_epoch == filter_epoch))){
          if(detach_ep->receiver != 0 &&
             detach_ep->receiver_epoch == s->reply_ep_epoch &&
             detach_ep->async_inflight_refs > 0)
            detach_ep->async_inflight_refs--;
          async_free_slot_locked(s);
        }
      }
      release(&async_lock);
      release(&detach_ep->lock);
    }

    if(comp_ep != 0){
      acquire(&comp_ep->lock);
      acquire(&async_lock);
      for(int i = 0; i < NIPC_ASYNC; i++){
        struct ipc_async_slot *s = &async_pool[i];
        if(s->caller == p && s->state == ASYNC_COMPLETED &&
           s->reply_ep == comp_ep &&
           (filter_ep == 0 ||
            (s->reply_ep == filter_ep && s->reply_ep_epoch == filter_epoch))){
          compq_remove_locked(comp_ep, s);
          async_free_slot_locked(s);
        }
      }
      release(&async_lock);
      release(&comp_ep->lock);
    }
  }
}

// Clear IPC state bound to p's current user image (caller-owned AsyncCall slots,
// in-flight BLOCKED_REPLY / async callers, targeted kernel sessions, and active
// IRQ routes), advancing receiver_epoch on retained CAP_R slots while leaving
// p->ipc_caps[] intact.
void
ipc_proc_clear_image(struct proc *p)
{
  if(p->ipc_grant_in_use != 0)
    panic("ipc_proc_clear_image: grant in use");

  cancel_caller_async_slots(p, 0, 0);
  cancel_all_pending_callers(p, EIPC_DEAD);

  for(int i = 0; i < NOIPC; i++){
    if(p->ipc_caps[i].used && (p->ipc_caps[i].rights & CAP_R))
      ep_reset_receiver_image(p, p->ipc_caps[i].ep);
  }
}

// Close all capabilities held by p on process destruction or fork rollback.
void
ipc_proc_close_caps(struct proc *p)
{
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
        else if(ep->recv_waiter == p)
          ep->recv_waiter = 0;
        p->ipc_wait_ep = 0;
        p->ipc_wait_gen = 0;
        p->ipc_ret = EIPC_INTR;
        p->state = RUNNABLE;
        release(&p->lock);
        release(&ep->lock);
        wakeup_one_idle_cpu();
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
        clear_inverted_wait_locked(p);
        p->ipc_replier = 0;
        p->ipc_caller_gen = 0;
        p->ipc_ret = EIPC_INTR;
        p->state = RUNNABLE;
        unlock_two_procs(p, srv);
        wakeup_one_idle_cpu();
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
  self->ipc_kgrant = 0;
  self->ipc_cap_grant_rem = 0;
  memset(self->ipc_grants, 0, sizeof(self->ipc_grants));
}

// Core send / call / call_caps / call_grant implementation.
static int
do_ipc_send(struct proc *self, struct ipc_endpoint *ep, uint64 badge,
            uint64 ureq_addr, int is_call, uint64 uresp_addr,
            uint64 ugrants_addr, int ngrants, int max_caps)
{
  if(ngrants < 0 || ngrants > NIPC_GRANTS)
    return EIPC_INVAL;
  if(max_caps < 0 || max_caps > NOIPC)
    return EIPC_INVAL;
  if(!is_call && (ngrants > 0 || max_caps > 0))
    return EIPC_INVAL;
  if(ngrants > 0 && ugrants_addr == 0)
    return EIPC_INVAL;

  if(ngrants > 0){
    if(copyin(self->pagetable, (char *)self->ipc_grants, ugrants_addr,
              (uint64)ngrants * sizeof(struct ipc_grant)) < 0)
      return EIPC_INVAL;
    for(int i = 0; i < ngrants; i++){
      if((self->ipc_grants[i].flags & ~IPC_GRANT_ALL) != 0)
        return EIPC_INVAL;
      if(self->ipc_grants[i].flags == IPC_GRANT_NONE){
        if(self->ipc_grants[i].len != 0)
          return EIPC_INVAL;
        self->ipc_grants[i].va = 0;
      } else if(self->ipc_grants[i].len > 0){
        if(self->ipc_grants[i].va >= MAXVA ||
           (uint64)self->ipc_grants[i].len > MAXVA - self->ipc_grants[i].va)
          return EIPC_INVAL;
      }
    }
  }

  if(copyin(self->pagetable, (char *)&self->ipc_buf, ureq_addr,
            sizeof(self->ipc_buf)) < 0)
    return EIPC_INVAL;
  if(self->ipc_buf.tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;
  self->ipc_buf.badge = badge;
  self->ipc_buf.notify = 0;
  self->ipc_buf.rcvid = 0;
  self->ipc_buf.sender_pid = self->pid;
  for(int i = 0; i < NIPC_GRANTS; i++){
    if(i < ngrants){
      self->ipc_buf.grant_len[i] = self->ipc_grants[i].len;
      self->ipc_buf.grant_flags[i] = self->ipc_grants[i].flags;
    } else {
      self->ipc_buf.grant_len[i] = 0;
      self->ipc_buf.grant_flags[i] = 0;
    }
  }

  acquire(&ep->lock);
  // Fail fast whenever no active CAP_R receiver exists, even if CAP_GRANT_R
  // remains held by a supervisor, preserving crash isolation for stateful services.
  if(ep->receiver == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  if(ipc_check_topo_locked(self, ep) != EIPC_OK){
    release(&ep->lock);
    return EIPC_TOPO;
  }
  // Reject self-call: the sole receiver cannot block in send/call on itself.
  if(ep->receiver == self){
    release(&ep->lock);
    return EIPC_BUSY;
  }

  // Fast path for one-way ipc_send (does not consume a server reply slot).
  if(!is_call){
    struct proc *srv = take_recv_waiter_locked(ep);
    if(srv != 0){
      srv->ipc_buf = self->ipc_buf;
      acquire(&srv->lock);
      srv->ipc_wait_ep = 0;
      srv->ipc_wait_gen = 0;
      srv->ipc_ret = EIPC_OK;
      srv->state = RUNNABLE;
      release(&srv->lock);
      release(&ep->lock);
      wakeup_one_idle_cpu();
      return EIPC_OK;
    }
  } else if(ep->recv_waiter != 0){
    // Fast path for ipc_call / ipc_call_grant: hand off directly to waiting receiver.
    struct proc *srv = ep->recv_waiter;
    lock_two_procs(self, srv);
    if(self->killed){
      unlock_two_procs(self, srv);
      release(&ep->lock);
      return EIPC_INTR;
    }
    ep->recv_waiter = 0;

    uint64 rcvid = bind_reply_caller_locked(srv, self);
    self->ipc_ngrants = ngrants;
    self->ipc_kgrant = 0;
    self->ipc_cap_grant_rem = max_caps;

    srv->ipc_buf = self->ipc_buf;
    srv->ipc_buf.rcvid = rcvid;
    srv->ipc_wait_ep = 0;
    srv->ipc_wait_gen = 0;
    srv->ipc_ret = EIPC_OK;
    srv->state = RUNNABLE;

    self->ipc_wait_ep = 0;
    self->ipc_wait_gen = 0;
    self->ipc_ret = EIPC_OK;
    self->state = BLOCKED_REPLY;

    release(&srv->lock);
    release(&ep->lock);
    sched_set_next(srv);
    // Only self->lock is held here (noff == 1), satisfying sched().
    sched();
    drain_and_clear_grants_locked(self);
    int ret = self->ipc_ret;
    release(&self->lock);

    if(ret == EIPC_OK && uresp_addr != 0){
      if(copyout(self->pagetable, uresp_addr,
                 (char *)&self->ipc_reply_buf,
                 sizeof(self->ipc_reply_buf)) < 0)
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
    self->ipc_ngrants = ngrants;
    self->ipc_kgrant = 0;
    self->ipc_cap_grant_rem = max_caps;
  }
  self->ipc_need_reply = is_call;
  self->ipc_wait_ep = ep;
  self->ipc_wait_gen = 0;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_SEND;
  sendq_push(ep, self);

  release(&ep->lock);
  // Hold only self->lock across sched().
  sched();
  if(is_call)
    drain_and_clear_grants_locked(self);
  int ret = self->ipc_ret;
  release(&self->lock);

  if(is_call && ret == EIPC_OK && uresp_addr != 0){
    if(copyout(self->pagetable, uresp_addr,
               (char *)&self->ipc_reply_buf,
               sizeof(self->ipc_reply_buf)) < 0)
      return EIPC_INVAL;
  }
  return ret;
}

// Core receive implementation.
// When handoff_peer != 0, caller enters with push_off() held (noff == 1) from
// do_ipc_reply_inner(); if self immediately blocks in BLOCKED_RECV, handoff_peer
// is handed directly to the local hart via sched_set_next() without sending an
// IPI, and otherwise wakeup_one_idle_cpu() wakes an idle hart for handoff_peer.
static int
do_ipc_recv_inner(struct proc *self, struct ipc_endpoint *ep,
                  uint64 umsg_addr, struct proc *handoff_peer)
{
  if(umsg_addr == 0){
    if(handoff_peer != 0){
      pop_off();
      wakeup_one_idle_cpu();
    }
    return EIPC_INVAL;
  }

  acquire(&ep->lock);
  if(handoff_peer != 0)
    pop_off();

  if(ep->receiver != self){
    release(&ep->lock);
    if(handoff_peer != 0)
      wakeup_one_idle_cpu();
    return EIPC_DEAD;
  }

  // Priority 1: Consume pending asynchronous notifications without blocking.
  if(ep->notify_pending != 0){
    memset(&self->ipc_buf, 0, sizeof(self->ipc_buf));
    self->ipc_buf.tag = IPC_TAG_NOTIFY;
    self->ipc_buf.notify = ep->notify_pending;
    ep->notify_pending = 0;
    release(&ep->lock);
    if(handoff_peer != 0)
      wakeup_one_idle_cpu();

    if(copyout(self->pagetable, umsg_addr,
               (char *)&self->ipc_buf, sizeof(self->ipc_buf)) < 0)
      return EIPC_INVAL;
    return EIPC_OK;
  }

  // Priority 2: Dequeue the next live FIFO sender (sync proc or AsyncCall slot) from ep->sendq.
  struct ipc_sq_node *node;
  while((node = sendq_pop(ep)) != 0){
    if(node->is_async){
      struct ipc_async_slot *slot = (struct ipc_async_slot *)node->obj;
      acquire(&async_lock);
      if(slot->state != ASYNC_QUEUED || slot->cancelled){
        release(&async_lock);
        continue;
      }
      acquire(&self->lock);
      uint64 rcvid = bind_reply_async_locked(self, slot);
      self->ipc_buf = slot->req_buf;
      self->ipc_buf.rcvid = rcvid;
      release(&self->lock);
      release(&async_lock);
      release(&ep->lock);
      if(handoff_peer != 0)
        wakeup_one_idle_cpu();

      if(copyout(self->pagetable, umsg_addr,
                 (char *)&self->ipc_buf, sizeof(self->ipc_buf)) < 0){
        cancel_reply_rcvid(self, rcvid, EIPC_DEAD);
        return EIPC_INVAL;
      }
      return EIPC_OK;
    }

    struct proc *cli = (struct proc *)node->obj;
    if(cli->ipc_wait_gen != 0 && cli->ipc_wait_gen != ep->receiver_epoch){
      acquire(&cli->lock);
      cli->ipc_wait_ep = 0;
      cli->ipc_wait_gen = 0;
      cli->ipc_ret = EIPC_DEAD;
      cli->state = RUNNABLE;
      release(&cli->lock);
      wakeup_one_idle_cpu();
      continue;
    }

    if(!cli->ipc_need_reply){
      self->ipc_buf = cli->ipc_buf;
      self->ipc_buf.rcvid = 0;

      acquire(&cli->lock);
      cli->ipc_wait_ep = 0;
      cli->ipc_wait_gen = 0;
      cli->ipc_ret = EIPC_OK;
      cli->state = RUNNABLE;
      release(&cli->lock);
      release(&ep->lock);
      wakeup_n_idle_cpus(handoff_peer != 0 ? 2 : 1);

      if(copyout(self->pagetable, umsg_addr,
                 (char *)&self->ipc_buf, sizeof(self->ipc_buf)) < 0)
        return EIPC_INVAL;
      return EIPC_OK;
    }

    // Sender used ipc_call(): bind pending reply and transition BLOCKED_SEND -> BLOCKED_REPLY.
    lock_two_procs(self, cli);
    uint64 rcvid = bind_reply_caller_locked(self, cli);
    self->ipc_buf = cli->ipc_buf;
    self->ipc_buf.rcvid = rcvid;
    cli->ipc_wait_ep = 0;
    cli->ipc_wait_gen = 0;
    cli->state = BLOCKED_REPLY;
    unlock_two_procs(self, cli);
    release(&ep->lock);
    if(handoff_peer != 0)
      wakeup_one_idle_cpu();

    if(copyout(self->pagetable, umsg_addr,
               (char *)&self->ipc_buf, sizeof(self->ipc_buf)) < 0){
      cancel_reply_rcvid(self, rcvid, EIPC_DEAD);
      return EIPC_INVAL;
    }
    return EIPC_OK;
  }

  // Priority 3: If no active senders/notifiers, CAP_GRANT_W producer
  // authorities, or kernel sources exist at all, return EOF/DEAD immediately.
  if(!ep_has_potential_producers_locked(ep)){
    release(&ep->lock);
    if(handoff_peer != 0)
      wakeup_one_idle_cpu();
    return EIPC_DEAD;
  }

  // Slow path: park the sole receiver on ep->recv_waiter.
  acquire(&self->lock);
  if(self->killed){
    release(&self->lock);
    release(&ep->lock);
    if(handoff_peer != 0)
      wakeup_one_idle_cpu();
    return EIPC_INTR;
  }

  self->ipc_wait_ep = ep;
  self->ipc_wait_gen = 0;
  self->ipc_ret = EIPC_OK;
  self->state = BLOCKED_RECV;
  ep->recv_waiter = self;

  release(&ep->lock);
  if(handoff_peer != 0)
    sched_set_next(handoff_peer);
  sched();
  int ret = self->ipc_ret;
  release(&self->lock);

  if(ret == EIPC_OK){
    uint64 rcvid = self->ipc_buf.rcvid;
    if(copyout(self->pagetable, umsg_addr,
               (char *)&self->ipc_buf, sizeof(self->ipc_buf)) < 0){
      if(rcvid != 0)
        cancel_reply_rcvid(self, rcvid, EIPC_DEAD);
      return EIPC_INVAL;
    }
  }
  return ret;
}

static int
do_ipc_recv(struct proc *self, struct ipc_endpoint *ep, uint64 umsg_addr)
{
  return do_ipc_recv_inner(self, ep, umsg_addr, 0);
}

// Core reply implementation.
// When handoff_out != 0 and a waiting caller is transitioned to RUNNABLE,
// returns with push_off() held (noff == 1) and *handoff_out = caller so the
// caller can be handed off directly on the local hart without an IPI window.
static int
do_ipc_reply_inner(struct proc *self, uint64 rcvid, uint64 ureply_addr,
                   struct proc **handoff_out)
{
  if(handoff_out)
    *handoff_out = 0;
  if(ureply_addr == 0)
    return EIPC_INVAL;

  int is_async = 0;
  struct proc *caller = 0;
  struct ipc_async_slot *slot = 0;
  uint64 gen = 0;
  int rc = decode_rcvid(rcvid, &is_async, &caller, &slot, &gen);
  if(rc != EIPC_OK)
    return rc;

  struct ipc_reply_msg kreply;
  if(copyin(self->pagetable, (char *)&kreply, ureply_addr, sizeof(kreply)) < 0)
    return EIPC_INVAL;

  if(is_async){
    int matched = 0;
    acquire(&async_lock);
    if(slot->state == ASYNC_IN_SERVICE &&
       !slot->cancelled &&
       slot->replier == self &&
       slot->caller_gen == gen){
      slot->state = ASYNC_COMPLETING;
      slot->replier = 0;
      slot->caller_gen = 0;
      slot->ipc_ret = EIPC_OK;
      slot->reply_buf = kreply;
      matched = 1;
    }
    release(&async_lock);
    if(!matched)
      return EIPC_DEAD;

    if(handoff_out)
      push_off();
    return async_finish_complete(slot, handoff_out);
  }

  if(caller == self)
    return EIPC_DEAD;

  if(handoff_out)
    push_off();

  int delivered = 0;
  lock_two_procs(self, caller);
  if(caller->state == BLOCKED_REPLY &&
     caller->ipc_replier == self &&
     caller->ipc_caller_gen == gen){
    clear_inverted_wait_locked(caller);
    caller->ipc_reply_buf = kreply;
    caller->ipc_ret = EIPC_OK;
    caller->ipc_replier = 0;
    caller->ipc_caller_gen = 0;
    caller->state = RUNNABLE;
    delivered = 1;
  }
  unlock_two_procs(self, caller);

  if(handoff_out){
    if(delivered)
      *handoff_out = caller;
    else
      pop_off();
  } else if(delivered){
    wakeup_one_idle_cpu();
  }

  return delivered ? EIPC_OK : EIPC_DEAD;
}

static int
do_ipc_reply(struct proc *self, uint64 rcvid, uint64 ureply_addr)
{
  return do_ipc_reply_inner(self, rcvid, ureply_addr, 0);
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

  const uint32 init_rights = CAP_GRANT_R | CAP_GRANT_W;
  struct ipc_endpoint *ep = 0;
  for(int i = 0; i < NIPC_EP; i++){
    acquire(&endpoints[i].lock);
    if(endpoints[i].refcnt == 0){
      ep = &endpoints[i];
      ep->receiver_epoch = 0;
      ep->receiver = 0;
      ep->recv_waiter = 0;
      ep->ksources_refs = 0;
      ep->async_inflight_refs = 0;
      ep->sendq_head = 0;
      ep->sendq_tail = 0;
      ep->compq_head = 0;
      ep->compq_tail = 0;
      ep->notify_pending = 0;
      ep_hold_caps_locked(ep, init_rights);
      release(&endpoints[i].lock);
      break;
    }
    release(&endpoints[i].lock);
  }

  if(ep == 0)
    return EIPC_NOSPACE;

  // Return a pure control-plane factory capability (zero active receiver or
  // data-plane CAP_W/CAP_N refs, cap_refs[CAP_BIT_GRANT_R/W] == 1); data-plane
  // CAP_R / CAP_W / CAP_N are derived explicitly.
  p->ipc_caps[slot].used = 1;
  p->ipc_caps[slot].rights = init_rights;
  p->ipc_caps[slot].badge = 0;
  p->ipc_caps[slot].ep = ep;
  memset(p->ipc_caps[slot].name, 0, sizeof(p->ipc_caps[slot].name));
  return slot;
}

static int
check_cap_derive(uint32 src_rights, uint64 src_badge,
                 uint32 new_rights, uint64 new_badge)
{
  if(new_rights == 0 || (new_rights & ~CAP_ALL) != 0)
    return EIPC_INVAL;

  uint32 mintable = 0;
  if(src_rights & CAP_GRANT_R)
    mintable |= (CAP_R | CAP_GRANT_R);
  if(src_rights & CAP_GRANT_W)
    mintable |= (CAP_W | CAP_N | CAP_GRANT_W);
  if((new_rights & ~mintable) != 0)
    return EIPC_PERM;

  // Receive and R-grant authorities never carry a sender identity badge.
  if((new_rights & (CAP_R | CAP_GRANT_R)) != 0 && new_badge != 0)
    return EIPC_INVAL;

  // Badge monotonicity: only an unbadged (src_badge == 0) capability may
  // stamp a new badge; already-badged capabilities cannot alter their badge.
  if(src_badge != 0 && new_badge != src_badge)
    return EIPC_PERM;

  return EIPC_OK;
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
  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 src_badge = 0;
  int rc = lookup_cap(p, src_cap, 0, &ep, &src_badge);
  if(rc < 0)
    return rc;

  rc = check_cap_derive(p->ipc_caps[src_cap].rights, src_badge, new_rights, badge);
  if(rc < 0)
    return rc;

  int dst_slot = alloc_cap_slot(p);
  if(dst_slot < 0)
    return EIPC_NOSPACE;

  acquire(&ep->lock);
  if(new_rights & CAP_R){
    if(ep->receiver != 0){
      release(&ep->lock);
      return EIPC_BUSY;
    }
    ep->receiver = p;
    ep->receiver_epoch = alloc_receiver_epoch();
  }
  ep_hold_caps_locked(ep, new_rights);
  release(&ep->lock);

  p->ipc_caps[dst_slot].used = 1;
  p->ipc_caps[dst_slot].rights = new_rights;
  p->ipc_caps[dst_slot].badge = badge;
  p->ipc_caps[dst_slot].ep = ep;
  memset(p->ipc_caps[dst_slot].name, 0, sizeof(p->ipc_caps[dst_slot].name));
  return dst_slot;
}

uint64
sys_ipc_close(void)
{
  int cap;
  argint(0, &cap);
  return ipc_close_slot(myproc(), cap);
}

// Assign, rename, or clear (when name == 0 or "") a process-local label on
// an active capability slot. Non-empty names are unique within p->ipc_caps[].
uint64
sys_ipc_cap_set_name(void)
{
  int cap;
  uint64 uname;
  argint(0, &cap);
  argaddr(1, &uname);

  struct proc *p = myproc();
  if(cap < 0 || cap >= NOIPC || !p->ipc_caps[cap].used)
    return EIPC_INVAL;

  if(uname == 0){
    memset(p->ipc_caps[cap].name, 0, sizeof(p->ipc_caps[cap].name));
    return EIPC_OK;
  }

  char kname[NCAPNAME];
  memset(kname, 0, sizeof(kname));
  if(copyinstr(p->pagetable, kname, uname, sizeof(kname)) < 0)
    return EIPC_INVAL;

  if(kname[0] == '\0'){
    memset(p->ipc_caps[cap].name, 0, sizeof(p->ipc_caps[cap].name));
    return EIPC_OK;
  }

  for(int i = 0; i < NOIPC; i++){
    if(i != cap && p->ipc_caps[i].used &&
       strncmp(p->ipc_caps[i].name, kname, NCAPNAME) == 0)
      return EIPC_BUSY;
  }

  memmove(p->ipc_caps[cap].name, kname, sizeof(p->ipc_caps[cap].name));
  return EIPC_OK;
}

uint64
sys_ipc_cap_get_name(void)
{
  int cap, len;
  uint64 ubuf;
  argint(0, &cap);
  argaddr(1, &ubuf);
  argint(2, &len);

  struct proc *p = myproc();
  if(cap < 0 || cap >= NOIPC || !p->ipc_caps[cap].used)
    return EIPC_INVAL;
  if(ubuf == 0 || len <= 0)
    return EIPC_INVAL;

  int n = strlen(p->ipc_caps[cap].name);
  if(len <= n)
    return EIPC_NOSPACE;
  if(copyout(p->pagetable, ubuf, p->ipc_caps[cap].name, (uint64)(n + 1)) < 0)
    return EIPC_INVAL;
  return (uint64)n;
}

uint64
sys_ipc_cap_find(void)
{
  uint64 uname;
  argaddr(0, &uname);

  // Reject NULL explicitly because user .text is mapped readable at VA 0x0.
  if(uname == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  char kname[NCAPNAME];
  if(copyinstr(p->pagetable, kname, uname, sizeof(kname)) < 0)
    return EIPC_INVAL;
  if(kname[0] == '\0')
    return EIPC_INVAL;

  for(int i = 0; i < NOIPC; i++){
    if(p->ipc_caps[i].used &&
       strncmp(p->ipc_caps[i].name, kname, NCAPNAME) == 0)
      return (uint64)i;
  }
  return EIPC_NOENT;
}

uint64
sys_ipc_send(void)
{
  int cap;
  uint64 umsg;
  argint(0, &cap);
  argaddr(1, &umsg);

  if(umsg == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  return do_ipc_send(p, ep, badge, umsg, 0, 0, 0, 0, 0);
}

uint64
sys_ipc_recv(void)
{
  int cap;
  uint64 umsg;
  argint(0, &cap);
  argaddr(1, &umsg);

  if(umsg == 0)
    return EIPC_INVAL;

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

  return do_ipc_send(p, ep, badge, ureq, 1, uresp, 0, 0, 0);
}

uint64
sys_ipc_call_caps(void)
{
  int cap, max_caps;
  uint64 ureq, uresp;
  argint(0, &cap);
  argaddr(1, &ureq);
  argaddr(2, &uresp);
  argint(3, &max_caps);

  if(ureq == 0 || uresp == 0)
    return EIPC_INVAL;
  if(max_caps < 0 || max_caps > NOIPC)
    return EIPC_INVAL;

  struct proc *p = myproc();
  struct ipc_endpoint *ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(p, cap, CAP_W, &ep, &badge);
  if(rc < 0)
    return rc;

  return do_ipc_send(p, ep, badge, ureq, 1, uresp, 0, 0, max_caps);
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

  return do_ipc_send(p, ep, badge, ureq, 1, uresp, ugrants, ngrants, 0);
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

  int is_async = 0;
  struct proc *caller = 0;
  struct ipc_async_slot *slot = 0;
  uint64 gen = 0;
  int rc = decode_rcvid(rcvid, &is_async, &caller, &slot, &gen);
  if(rc != EIPC_OK)
    return rc;

  if(is_async){
    acquire(&async_lock);
    if(slot->state != ASYNC_IN_SERVICE ||
       slot->cancelled ||
       slot->replier != self ||
       slot->caller_gen != gen ||
       slot->caller == 0 ||
       slot->caller == self ||
       READ_ONCE(slot->caller->killed)){
      release(&async_lock);
      return EIPC_DEAD;
    }
    if(gslot >= slot->ngrants){
      release(&async_lock);
      return EIPC_PERM;
    }
    struct ipc_grant *g = &slot->grants[gslot];
    uint16 req_flag = (dir == IPC_GRANT_TO_CALLER) ? IPC_GRANT_W : IPC_GRANT_R;
    if((g->flags & req_flag) == 0){
      release(&async_lock);
      return EIPC_PERM;
    }
    if(offset > (uint64)g->len || len > (uint64)g->len - offset){
      release(&async_lock);
      return EIPC_INVAL;
    }
    if(len == 0){
      release(&async_lock);
      return EIPC_OK;
    }
    caller = slot->caller;
    uint64 cli_va = g->va + offset;
    slot->grant_in_use++;
    release(&async_lock);

    int copy_rc;
    if(dir == IPC_GRANT_TO_CALLER)
      copy_rc = uvm_copy_between(caller, cli_va, self, srv_va, len);
    else
      copy_rc = uvm_copy_between(self, srv_va, caller, cli_va, len);

    acquire(&async_lock);
    slot->grant_in_use--;
    int need_wake = (slot->grant_in_use == 0 && slot->cancelled)
      ? async_wake_drain_locked(caller) : 0;
    release(&async_lock);

    if(need_wake)
      wakeup_one_idle_cpu();

    if(copy_rc == 0)
      return EIPC_OK;
    if(copy_rc == -2)
      return EIPC_DEAD;
    return EIPC_INVAL;
  }

  if(caller == self)
    return EIPC_DEAD;

  lock_two_procs(self, caller);
  if(caller->state != BLOCKED_REPLY ||
     caller->ipc_replier != self ||
     caller->ipc_caller_gen != gen ||
     (!caller->ipc_nonintr && caller->killed)){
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
  int is_kgrant = caller->ipc_kgrant;
  caller->ipc_grant_in_use++;
  unlock_two_procs(self, caller);

  int copy_rc;
  if(is_kgrant){
    copy_rc = uvm_copy_kbuf(self, srv_va, (char *)cli_va, len,
                            dir == IPC_GRANT_FROM_CALLER);
  } else if(dir == IPC_GRANT_TO_CALLER){
    copy_rc = uvm_copy_between(caller, cli_va, self, srv_va, len);
  } else {
    copy_rc = uvm_copy_between(self, srv_va, caller, cli_va, len);
  }

  acquire(&caller->lock);
  caller->ipc_grant_in_use--;
  int need_wake = (caller->ipc_grant_in_use == 0 &&
                   caller->state == SLEEPING &&
                   caller->chan == &caller->ipc_grant_in_use);
  if(need_wake)
    caller->state = RUNNABLE;
  release(&caller->lock);

  if(need_wake)
    wakeup_one_idle_cpu();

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

// Mint a derived capability directly into a BLOCKED_REPLY caller identified by rcvid.
// Returns the installed capability slot index in caller, or a negative EIPC_* error.
// Because caller is proven BLOCKED_REPLY under lock_two_procs(self, caller), caller
// cannot run or mutate its capability table concurrently, and self never needs to hold
// the minted rights (e.g., CAP_R) in its own capability table.
static int
do_ipc_grant_cap(struct proc *self, uint64 rcvid, int src_cap,
                 uint32 new_rights, uint64 badge)
{
  if(rcvid == 0)
    return EIPC_INVAL;

  struct ipc_endpoint *ep = 0;
  uint64 src_badge = 0;
  int rc = lookup_cap(self, src_cap, 0, &ep, &src_badge);
  if(rc < 0)
    return rc;

  rc = check_cap_derive(self->ipc_caps[src_cap].rights, src_badge, new_rights, badge);
  if(rc < 0)
    return rc;

  int is_async = 0;
  struct proc *caller = 0;
  uint64 gen = 0;
  rc = decode_rcvid(rcvid, &is_async, &caller, 0, &gen);
  if(rc != EIPC_OK)
    return rc;
  if(is_async)
    return EIPC_INVAL;
  if(caller == self)
    return EIPC_DEAD;

  // Preserve IPC lock ordering: ep->lock -> lock_two_procs(self, caller).
  acquire(&ep->lock);
  lock_two_procs(self, caller);
  if(caller->state != BLOCKED_REPLY ||
     caller->ipc_replier != self ||
     caller->ipc_caller_gen != gen ||
     (!caller->ipc_nonintr && caller->killed)){
    unlock_two_procs(self, caller);
    release(&ep->lock);
    return EIPC_DEAD;
  }
  if(caller->ipc_nonintr || caller->ipc_cap_grant_rem <= 0){
    unlock_two_procs(self, caller);
    release(&ep->lock);
    return EIPC_PERM;
  }

  int dst_slot = alloc_cap_slot(caller);
  if(dst_slot < 0){
    unlock_two_procs(self, caller);
    release(&ep->lock);
    return EIPC_NOSPACE;
  }

  if(new_rights & CAP_R){
    if(ep->receiver != 0){
      unlock_two_procs(self, caller);
      release(&ep->lock);
      return EIPC_BUSY;
    }
    ep->receiver = caller;
    ep->receiver_epoch = alloc_receiver_epoch();
  }

  caller->ipc_cap_grant_rem--;
  ep_hold_caps_locked(ep, new_rights);

  caller->ipc_caps[dst_slot].used = 1;
  caller->ipc_caps[dst_slot].rights = new_rights;
  caller->ipc_caps[dst_slot].badge = badge;
  caller->ipc_caps[dst_slot].ep = ep;
  memset(caller->ipc_caps[dst_slot].name, 0, sizeof(caller->ipc_caps[dst_slot].name));

  unlock_two_procs(self, caller);
  release(&ep->lock);
  return dst_slot;
}

uint64
sys_ipc_grant_cap(void)
{
  uint64 rcvid, badge;
  int src_cap, rights_int;
  argaddr(0, &rcvid);
  argint(1, &src_cap);
  argint(2, &rights_int);
  argaddr(3, &badge);
  return do_ipc_grant_cap(myproc(), rcvid, src_cap, (uint32)rights_int, badge);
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

  if(unext_req == 0)
    return EIPC_INVAL;

  struct proc *self = myproc();
  struct ipc_endpoint *ep = 0;
  int rc = lookup_cap(self, recv_cap, CAP_R, &ep, 0);
  if(rc < 0)
    return rc;

  struct proc *handoff_peer = 0;
  // Step 1: Reply to caller identified by rcvid if ureply != 0.
  // If that caller already exited/was killed (EIPC_DEAD), keep serving.
  if(ureply != 0){
    rc = do_ipc_reply_inner(self, rcvid, ureply, &handoff_peer);
    if(rc < 0 && rc != EIPC_DEAD)
      return rc;
  } else if(rcvid != 0){
    return EIPC_INVAL;
  }

  // Step 2: Immediately block/receive next incoming message on recv_cap.
  return do_ipc_recv_inner(self, ep, unext_req, handoff_peer);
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
  int rc = lookup_cap(p, cap, CAP_N, &ep, 0);
  if(rc < 0)
    return rc;

  acquire(&ep->lock);
  // Fail fast whenever no active CAP_R receiver exists, even if CAP_GRANT_R
  // remains held by a supervisor, preserving crash isolation for stateful services.
  if(ep->receiver == 0){
    release(&ep->lock);
    return EIPC_DEAD;
  }
  (void)ep_notify_locked(ep, bits, 0);
  release(&ep->lock);
  return EIPC_OK;
}

uint64
sys_ipc_acall(void)
{
  int target_cap, reply_cap, ngrants;
  uint64 cookie, ureq, ugrants;
  argint(0, &target_cap);
  argint(1, &reply_cap);
  argaddr(2, &cookie);
  argaddr(3, &ureq);
  argaddr(4, &ugrants);
  argint(5, &ngrants);

  if(ureq == 0 || ngrants < 0 || ngrants > NIPC_GRANTS)
    return EIPC_INVAL;
  if(ngrants > 0 && ugrants == 0)
    return EIPC_INVAL;

  struct proc *self = myproc();
  struct ipc_endpoint *target_ep = 0;
  struct ipc_endpoint *reply_ep = 0;
  uint64 badge = 0;
  int rc = lookup_cap(self, target_cap, CAP_W, &target_ep, &badge);
  if(rc < 0)
    return rc;
  rc = lookup_cap(self, reply_cap, CAP_R, &reply_ep, 0);
  if(rc < 0)
    return rc;
  if(target_ep == reply_ep)
    return EIPC_BUSY;

  struct ipc_grant kgrants[NIPC_GRANTS];
  memset(kgrants, 0, sizeof(kgrants));
  if(ngrants > 0){
    if(copyin(self->pagetable, (char *)kgrants, ugrants,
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
        if(kgrants[i].va >= MAXVA ||
           (uint64)kgrants[i].len > MAXVA - kgrants[i].va)
          return EIPC_INVAL;
      }
    }
  }

  struct ipc_request_msg kreq;
  if(copyin(self->pagetable, (char *)&kreq, ureq, sizeof(kreq)) < 0)
    return EIPC_INVAL;
  if(kreq.tag == IPC_TAG_NOTIFY)
    return EIPC_INVAL;

  kreq.badge = badge;
  kreq.notify = 0;
  kreq.rcvid = 0;
  kreq.sender_pid = self->pid;
  for(int i = 0; i < NIPC_GRANTS; i++){
    if(i < ngrants){
      kreq.grant_len[i] = kgrants[i].len;
      kreq.grant_flags[i] = kgrants[i].flags;
    } else {
      kreq.grant_len[i] = 0;
      kreq.grant_flags[i] = 0;
    }
  }

  if(READ_ONCE(self->killed))
    return EIPC_INTR;

  // Step 1: Pin current reply_ep epoch and count this in-flight AsyncCall.
  uint64 rep_epoch = 0;
  acquire(&reply_ep->lock);
  if(reply_ep->receiver != self || reply_ep->receiver_epoch == 0){
    release(&reply_ep->lock);
    return EIPC_DEAD;
  }
  rep_epoch = reply_ep->receiver_epoch;
  reply_ep->async_inflight_refs++;
  release(&reply_ep->lock);

  // Step 2: Allocate a static AsyncCall slot within per-proc quota.
  struct ipc_async_slot *slot = 0;
  acquire(&async_lock);
  if(proc_async_cnt[self->slot] < NIPC_ASYNC_PER_PROC){
    for(int i = 0; i < NIPC_ASYNC; i++){
      if(async_pool[i].state == ASYNC_FREE){
        slot = &async_pool[i];
        memset(slot, 0, sizeof(*slot));
        slot->state = ASYNC_PREPARING;
        slot->caller = self;
        slot->target_ep = target_ep;
        slot->reply_ep = reply_ep;
        slot->reply_ep_epoch = rep_epoch;
        slot->cookie = cookie;
        memmove(slot->grants, kgrants, sizeof(kgrants));
        slot->ngrants = ngrants;
        slot->req_buf = kreq;
        slot->sq_node.is_async = 1;
        slot->sq_node.obj = slot;
        proc_async_cnt[self->slot]++;
        break;
      }
    }
  }
  release(&async_lock);

  if(slot == 0){
    acquire(&reply_ep->lock);
    if(reply_ep->receiver == self &&
       reply_ep->receiver_epoch == rep_epoch &&
       reply_ep->async_inflight_refs > 0){
      reply_ep->async_inflight_refs--;
      ep_wake_dead_queues(reply_ep, 0);
    }
    release(&reply_ep->lock);
    return EIPC_BUSY;
  }

  // Step 3: Deliver to target_ep (fast handoff to recv_waiter or enqueue on sendq).
  acquire(&target_ep->lock);
  int err = EIPC_OK;
  if(target_ep->receiver == 0)
    err = EIPC_DEAD;
  else if(target_ep->receiver == self)
    err = EIPC_BUSY;
  else if(ipc_check_topo_locked(self, target_ep) != EIPC_OK)
    err = EIPC_TOPO;

  if(err != EIPC_OK){
    release(&target_ep->lock);
    acquire(&reply_ep->lock);
    acquire(&async_lock);
    if(reply_ep->receiver == self &&
       reply_ep->receiver_epoch == rep_epoch &&
       reply_ep->async_inflight_refs > 0)
      reply_ep->async_inflight_refs--;
    async_free_slot_locked(slot);
    release(&async_lock);
    ep_wake_dead_queues(reply_ep, 0);
    release(&reply_ep->lock);
    return err;
  }

  struct proc *srv = take_recv_waiter_locked(target_ep);
  if(srv != 0){
    acquire(&async_lock);
    acquire(&srv->lock);
    uint64 rcvid = bind_reply_async_locked(srv, slot);
    srv->ipc_buf = slot->req_buf;
    srv->ipc_buf.rcvid = rcvid;
    srv->ipc_wait_ep = 0;
    srv->ipc_wait_gen = 0;
    srv->ipc_ret = EIPC_OK;
    srv->state = RUNNABLE;
    release(&srv->lock);
    release(&async_lock);
    release(&target_ep->lock);
    wakeup_one_idle_cpu();
    return EIPC_OK;
  }

  acquire(&async_lock);
  slot->state = ASYNC_QUEUED;
  release(&async_lock);
  sendq_push_async(target_ep, slot);
  release(&target_ep->lock);
  return EIPC_OK;
}

uint64
sys_ipc_areap(void)
{
  int reply_cap, max_n;
  uint64 uout;
  argint(0, &reply_cap);
  argaddr(1, &uout);
  argint(2, &max_n);

  if(uout == 0 || max_n <= 0)
    return EIPC_INVAL;

  struct proc *self = myproc();
  struct ipc_endpoint *reply_ep = 0;
  int rc = lookup_cap(self, reply_cap, CAP_R, &reply_ep, 0);
  if(rc < 0)
    return rc;

  int reaped = 0;
  while(reaped < max_n){
    struct ipc_async_done kdone;
    acquire(&reply_ep->lock);
    if(reply_ep->receiver != self){
      release(&reply_ep->lock);
      return (reaped > 0) ? (uint64)reaped : (uint64)EIPC_DEAD;
    }
    struct ipc_async_slot *s = reply_ep->compq_head;
    if(s == 0){
      release(&reply_ep->lock);
      break;
    }
    kdone.cookie = s->cookie;
    kdone.ipc_ret = s->ipc_ret;
    kdone.reserved = 0;
    kdone.reply = s->reply_buf;
    release(&reply_ep->lock);

    if(copyout(self->pagetable, uout + (uint64)reaped * sizeof(kdone),
               (char *)&kdone, sizeof(kdone)) < 0){
      if(reaped == 0)
        return EIPC_INVAL;
      break;
    }

    acquire(&reply_ep->lock);
    if(reply_ep->receiver == self && reply_ep->compq_head == s){
      acquire(&async_lock);
      (void)compq_pop_locked(reply_ep);
      async_free_slot_locked(s);
      release(&async_lock);
    }
    release(&reply_ep->lock);
    reaped++;
  }

  // Level-triggered re-arm / cleanup of IPC_NOTIFY_ASYNC so partial reaps
  // never lose wakeups and full drains avoid spurious empty notifications.
  acquire(&reply_ep->lock);
  if(reply_ep->receiver == self){
    if(reply_ep->compq_head != 0)
      reply_ep->notify_pending |= IPC_NOTIFY_ASYNC;
    else
      reply_ep->notify_pending &= ~IPC_NOTIFY_ASYNC;
  }
  release(&reply_ep->lock);

  return (uint64)reaped;
}

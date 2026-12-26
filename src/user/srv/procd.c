// SPDX-License-Identifier: BSD-2-Clause
//
// User-space Process Manager daemon (procd, topology tier 105):
// Owns the user-space process table, parent-child tree, orphan reparenting,
// wait()/kill()/findpid(), atomic FROZEN task assembly (fork / proc_fork_cfg),
// and Linux point_of_no_return streaming ELF64 execution, driving vfsd (tier 110)
// strictly downward via non-blocking ipc_acall / ipc_areap.
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "kernel/include/riscv.h"
#include "kernel/include/memlayout.h"
#include "kernel/include/elf.h"
#include "kernel/include/ipc.h"
#include "abi/pm_abi.h"
#include "abi/vfs_abi.h"
#include "user/lib/user.h"
#include "user/lib/ipc_loop.h"

#define STAGE_SZ        8192U
#define PM_DEFERRED     (-0x40000000)
#define PM_MAX_ASYNC    NIPC_ASYNC_PER_PROC
#define PM_MAX_EXEC     4
#define PM_MAX_PHDR     32
#define PM_PENDING_MAX  NPROC

_Static_assert(PM_MAX_PHDR * sizeof(struct proghdr) <= STAGE_SZ,
               "ELF proghdr table must fit in STAGE_SZ");

_Static_assert(PM_CAP_NAME_MAX == NCAPNAME, "PM_CAP_NAME_MAX must match NCAPNAME");

enum pm_pstate {
  PM_P_UNUSED = 0,
  PM_P_FORKING,
  PM_P_LIVE,
  PM_P_EXITING_VFS,
  PM_P_ZOMBIE,
};

struct pm_proc {
  enum pm_pstate state;
  int            pid;
  int            ppid;
  int            tier;
  int            is_svc;
  int            aborted_frozen;
  int            exit_vfs_sent;
  int            exit_pending;
  int            pending_xstate;
  int            xstate;
  uint64         wait_rcvid;
  int            wait_has_grant;
  char           name[PM_PROC_NAME_MAX];
};

enum pm_async_kind {
  PM_ASYNC_NONE = 0,
  PM_ASYNC_FORK,
  PM_ASYNC_EXIT,
  PM_ASYNC_EXEC,
};

struct pm_async_slot {
  enum pm_async_kind kind;
  uint64             cookie;
  uint64             rcvid;
  int                ppid;
  int                cpid;
  int                exec_idx;
};

enum exec_phase {
  EX_NONE = 0,
  EX_OPEN,
  EX_READ_INIT,
  EX_READ_PHDR,
  EX_STREAM_SEG,
  EX_CLOSE_DONE,
  EX_CLOSE_FAIL,
};

struct pm_exec_sess {
  int                     used;
  int                     aborted;
  int                     past_ponr;
  enum exec_phase         phase;
  int                     pid;
  uint64                  rcvid;
  int                     vfs_open;
  int                     vfs_slot;
  uint64                  vfs_gen;
  uint64                  file_size;
  uint32                  init_target;
  uint32                  init_len;
  uint32                  ph_got;
  uint32                  cur_ask;
  int                     cur_ph;
  uint64                  seg_off;
  uint64                  end_sz;
  struct elfhdr           elf;
  struct proghdr          phs[PM_MAX_PHDR];
  struct proc_exec_commit commit;
  char                    exec_name[PM_PROC_NAME_MAX];
  char                    path[MAXPATH];
  uchar                   arg_buf[PM_EXEC_ARGS_MAX];
  uchar                   stage[STAGE_SZ];
};

static int                   pm_recv_cap = -1;
static int                   pm_vfs_cap = -1;
static int                   pm_self_pid;
static struct ipc_loop       pm_loop;

static struct pm_proc        procs[NPROC];
static struct pm_async_slot  async_slots[PM_MAX_ASYNC];
static int                   async_active_cnt;
static uint64                async_seq;

static struct pm_exec_sess   exec_pool[PM_MAX_EXEC];
static struct pm_cap_spec    fork_specs_scratch[NOIPC];
static struct pm_proc_info   proclist_scratch[NPROC];
static uchar                 pm_stack_scratch[USERSTACK * PGSIZE];

static struct ipc_request_msg pending_q[PM_PENDING_MAX];
static uint                   pending_head;
static uint                   pending_cnt;

static void pm_dispatch_request(const struct ipc_request_msg *req);
static void pm_pump_pending(void);
static void pm_begin_exit(struct pm_proc *pp, int xstate);
static void pm_try_wake_waiter(int ppid);

static void
pm_strcopy(char *dst, const char *src, uint max)
{
  if(max == 0)
    return;
  uint i = 0;
  while(i + 1 < max && src[i] != '\0'){
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static int
pm_strncmp(const char *a, const char *b, uint n)
{
  while(n > 0 && *a && *a == *b){
    a++;
    b++;
    n--;
  }
  if(n == 0)
    return 0;
  return (uchar)*a - (uchar)*b;
}

static const char *
pm_basename(const char *path)
{
  const char *last = path;
  for(const char *s = path; *s != '\0'; s++){
    if(*s == '/')
      last = s + 1;
  }
  return last;
}

static void
pm_reply_status(uint64 rcvid, int status, uint64 d0)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  rep.data[0] = d0;
  ipc_loop_reply(&pm_loop, rcvid, &rep);
}

static int
pm_reply_direct(uint64 rcvid, int status, uint64 d0)
{
  if(rcvid == 0)
    return EIPC_INVAL;
  ipc_loop_flush(&pm_loop);
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  rep.data[0] = d0;
  return ipc_reply(rcvid, &rep);
}

static int
read_grant_cstr_slot(uint64 rcvid, int gslot, char *dst, uint32 max_len)
{
  if(max_len == 0)
    return -1;

  uint32 off = 0;
  uint32 step = 64;
  while(off < max_len){
    uint32 ask = max_len - off;
    if(ask > step)
      ask = step;

    if(ipc_grant_read(rcvid, gslot, dst + off, off, ask) == EIPC_OK){
      for(uint32 i = 0; i < ask; i++){
        if(dst[off + i] == '\0')
          return 0;
      }
      off += ask;
    } else {
      if(ask == 1)
        return -1;
      step = ask >> 1;
    }
  }
  return -1;
}

static int
extract_cstr_grant(const struct ipc_request_msg *req, int gslot,
                   char *dst, uint32 cap_len)
{
  if((req->grant_flags[gslot] & IPC_GRANT_R) == 0 || req->grant_len[gslot] == 0)
    return -1;
  uint32 lim = (req->grant_len[gslot] < cap_len) ? req->grant_len[gslot] : cap_len;
  return read_grant_cstr_slot(req->rcvid, gslot, dst, lim);
}

// ---- Process table helpers ----

static struct pm_proc *
find_pm_proc(int pid)
{
  if(pid <= 0)
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].state != PM_P_UNUSED && procs[i].pid == pid)
      return &procs[i];
  }
  return 0;
}

static struct pm_proc *
alloc_pm_proc(enum pm_pstate init_state)
{
  for(int i = 0; i < NPROC; i++){
    if(procs[i].state == PM_P_UNUSED){
      memset(&procs[i], 0, sizeof(procs[i]));
      procs[i].state = init_state;
      return &procs[i];
    }
  }
  return 0;
}

static int
pm_proc_has_inflight_ops(int pid)
{
  if(pid <= 0)
    return 0;
  for(int i = 0; i < PM_MAX_ASYNC; i++){
    if(async_slots[i].kind == PM_ASYNC_FORK && async_slots[i].ppid == pid)
      return 1;
  }
  for(int i = 0; i < PM_MAX_EXEC; i++){
    if(exec_pool[i].used && exec_pool[i].pid == pid)
      return 1;
  }
  return 0;
}

// ---- Pending queue & AsyncCall helpers ----

static int
pm_park_req(const struct ipc_request_msg *req)
{
  if(pending_cnt >= PM_PENDING_MAX)
    return -1;
  pending_q[(pending_head + pending_cnt) % PM_PENDING_MAX] = *req;
  pending_cnt++;
  return 0;
}

static void
pm_purge_pending_for(int pid)
{
  if(pid <= 0 || pending_cnt == 0)
    return;
  uint n = pending_cnt;
  for(uint i = 0; i < n; i++){
    struct ipc_request_msg saved = pending_q[pending_head];
    pending_head = (pending_head + 1) % PM_PENDING_MAX;
    pending_cnt--;
    if(saved.sender_pid != pid)
      (void)pm_park_req(&saved);
  }
}

static struct pm_async_slot *
pm_async_alloc(enum pm_async_kind kind)
{
  for(int i = 0; i < PM_MAX_ASYNC; i++){
    if(async_slots[i].kind == PM_ASYNC_NONE){
      memset(&async_slots[i], 0, sizeof(async_slots[i]));
      async_slots[i].kind = kind;
      uint64 seq = ++async_seq;
      if(seq == 0)
        seq = ++async_seq;
      async_slots[i].cookie = (seq << 8) | (uint64)(i & 0xff);
      async_active_cnt++;
      return &async_slots[i];
    }
  }
  return 0;
}

static void
pm_async_free(struct pm_async_slot *a)
{
  if(a == 0 || a->kind == PM_ASYNC_NONE)
    return;
  memset(a, 0, sizeof(*a));
  if(async_active_cnt > 0)
    async_active_cnt--;
}

static int
pm_submit_vfs_exit_proc(struct pm_proc *pp)
{
  if(pp == 0 || pp->state != PM_P_EXITING_VFS || pp->exit_vfs_sent)
    return 0;

  struct pm_async_slot *a = pm_async_alloc(PM_ASYNC_EXIT);
  if(a == 0)
    return -1;

  a->cpid = pp->pid;
  struct ipc_request_msg vreq;
  memset(&vreq, 0, sizeof(vreq));
  vreq.tag = VFS_OP_PM_EXIT;
  vreq.data[0] = (uint64)pp->pid;

  int rc = ipc_acall(pm_vfs_cap, pm_recv_cap, a->cookie, &vreq, 0, 0);
  if(rc == EIPC_OK){
    pp->exit_vfs_sent = 1;
    return 0;
  }

  pm_async_free(a);
  if(rc == EIPC_DEAD){
    // vfsd is down (its old FD tables are already gone); finalize slot release.
    if(pp->aborted_frozen){
      (void)proc_abort(pp->pid);
      memset(pp, 0, sizeof(*pp));
    } else {
      (void)proc_free(pp->pid);
      pp->state = PM_P_ZOMBIE;
      pm_try_wake_waiter(pp->ppid);
    }
    return 0;
  }
  return -1;
}

// ---- Kernel exit reaping & zombie / waiter coordination ----

static void
pm_try_wake_waiter(int ppid)
{
  struct pm_proc *parent = find_pm_proc(ppid);
  if(parent == 0 || parent->state != PM_P_LIVE || parent->wait_rcvid == 0)
    return;

  struct pm_proc *z = 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].state == PM_P_ZOMBIE && procs[i].ppid == ppid){
      z = &procs[i];
      break;
    }
  }
  if(z == 0)
    return;

  uint64 rcvid = parent->wait_rcvid;
  int has_grant = parent->wait_has_grant;
  parent->wait_rcvid = 0;
  parent->wait_has_grant = 0;

  if(has_grant){
    int grc = ipc_grant_write(rcvid, 0, 0, &z->xstate, sizeof(int));
    if(grc == EIPC_DEAD)
      return; // Parent died before reap; keep zombie for reparenting to init.
    if(grc != EIPC_OK){
      (void)pm_reply_direct(rcvid, -1, 0);
      return;
    }
  }

  if(pm_reply_direct(rcvid, z->pid, (uint64)(uint32)z->xstate) == EIPC_DEAD)
    return; // Parent died concurrently; keep zombie for reparenting to init.

  memset(z, 0, sizeof(*z));
}

static void
pm_begin_exit(struct pm_proc *pp, int xstate)
{
  pp->exit_pending = 0;
  pp->xstate = xstate;
  pp->wait_rcvid = 0;
  pp->wait_has_grant = 0;

  int woke_init_zombie = 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].state != PM_P_UNUSED &&
       procs[i].state != PM_P_FORKING &&
       !procs[i].aborted_frozen &&
       procs[i].ppid == pp->pid){
      procs[i].ppid = 1;
      if(procs[i].state == PM_P_ZOMBIE)
        woke_init_zombie = 1;
    }
  }
  if(woke_init_zombie)
    pm_try_wake_waiter(1);

  if(pp->is_svc){
    (void)proc_free(pp->pid);
    pp->state = PM_P_ZOMBIE;
    pm_try_wake_waiter(pp->ppid);
    return;
  }

  pp->state = PM_P_EXITING_VFS;
  pp->exit_vfs_sent = 0;
  (void)pm_submit_vfs_exit_proc(pp);
}

static void
procd_drain_exits(void)
{
  struct proc_exit_event evs[16];
  int n;
  while((n = proc_reap(evs, 16)) > 0){
    for(int i = 0; i < n; i++){
      int pid = evs[i].pid;
      int xstate = evs[i].xstate;
      struct pm_proc *pp = find_pm_proc(pid);
      if(pp == 0){
        (void)proc_free(pid);
        continue;
      }

      int kt = proc_get_tier(pid);
      if(kt >= 0)
        pp->tier = kt;
      pp->wait_rcvid = 0;
      pp->wait_has_grant = 0;
      pm_purge_pending_for(pid);

      for(int e = 0; e < PM_MAX_EXEC; e++){
        if(exec_pool[e].used && exec_pool[e].pid == pid)
          exec_pool[e].aborted = 1;
      }

      if(pm_proc_has_inflight_ops(pid)){
        pp->exit_pending = 1;
        pp->pending_xstate = xstate;
      } else {
        pm_begin_exit(pp, xstate);
      }
    }
  }
}

static void
pm_check_deferred_exit(int pid)
{
  struct pm_proc *pp = find_pm_proc(pid);
  if(pp != 0 && pp->exit_pending && !pm_proc_has_inflight_ops(pid))
    pm_begin_exit(pp, pp->pending_xstate);
}

// ---- Streaming ELF64 point_of_no_return loader ----

static struct pm_exec_sess *
exec_alloc_sess(int *idx_out)
{
  for(int i = 0; i < PM_MAX_EXEC; i++){
    if(!exec_pool[i].used){
      memset(&exec_pool[i], 0, sizeof(exec_pool[i]));
      exec_pool[i].used = 1;
      if(idx_out)
        *idx_out = i;
      return &exec_pool[i];
    }
  }
  return 0;
}

static void
exec_finalize_sess(struct pm_exec_sess *s, int ok)
{
  int pid = s->pid;
  uint64 rcvid = s->rcvid;
  int aborted = s->aborted;
  int past_ponr = s->past_ponr;
  struct proc_exec_commit commit = s->commit;
  char exec_name[PM_PROC_NAME_MAX];
  pm_strcopy(exec_name, s->exec_name, PM_PROC_NAME_MAX);

  memset(s, 0, sizeof(*s));

  if(ok && !aborted){
    struct pm_proc *pp = find_pm_proc(pid);
    if(pp != 0)
      pm_strcopy(pp->name, exec_name, PM_PROC_NAME_MAX);
    if(proc_resume(pid, &commit) < 0)
      (void)proc_abort(pid);
  } else if(past_ponr){
    (void)proc_abort(pid);
  } else if(!aborted){
    pm_reply_status(rcvid, -1, 0);
  }

  pm_check_deferred_exit(pid);
}

static void
exec_begin_close(struct pm_exec_sess *s, int idx, int ok)
{
  if(!s->vfs_open){
    exec_finalize_sess(s, ok);
    return;
  }

  struct pm_async_slot *a = pm_async_alloc(PM_ASYNC_EXEC);
  if(a == 0){
    // Should not happen when called from an async completion (just freed 1 slot),
    // but fail safely if all slots were saturated.
    s->vfs_open = 0;
    exec_finalize_sess(s, 0);
    return;
  }

  s->phase = ok ? EX_CLOSE_DONE : EX_CLOSE_FAIL;
  a->exec_idx = idx;

  struct ipc_request_msg vreq;
  memset(&vreq, 0, sizeof(vreq));
  vreq.tag = VFS_OP_PM_EXEC_CLOSE;
  vreq.data[0] = (uint64)s->vfs_slot;
  vreq.data[1] = s->vfs_gen;

  if(ipc_acall(pm_vfs_cap, pm_recv_cap, a->cookie, &vreq, 0, 0) != EIPC_OK){
    pm_async_free(a);
    s->vfs_open = 0;
    exec_finalize_sess(s, ok);
  }
}

static int
exec_submit_read(struct pm_exec_sess *s, int idx, enum exec_phase phase,
                 uint64 file_off, uint32 stage_off, uint32 len)
{
  if(len == 0 || stage_off > STAGE_SZ || len > STAGE_SZ - stage_off)
    return -1;
  struct pm_async_slot *a = pm_async_alloc(PM_ASYNC_EXEC);
  if(a == 0)
    return -1;

  s->phase = phase;
  s->cur_ask = len;
  a->exec_idx = idx;

  struct ipc_request_msg vreq;
  struct ipc_grant g;
  memset(&vreq, 0, sizeof(vreq));
  vreq.tag = VFS_OP_PM_EXEC_READ;
  vreq.data[0] = (uint64)s->vfs_slot;
  vreq.data[1] = s->vfs_gen;
  vreq.data[2] = file_off;
  vreq.data[3] = len;

  g.va = (uint64)(s->stage + stage_off);
  g.len = len;
  g.flags = IPC_GRANT_W;

  if(ipc_acall(pm_vfs_cap, pm_recv_cap, a->cookie, &vreq, &g, 1) != EIPC_OK){
    pm_async_free(a);
    return -1;
  }
  return 0;
}

static int
exec_validate_arg_buf(const uchar *buf, uint32 total_bytes,
                      const char **argv_out, const char **envp_out)
{
  if(total_bytes < sizeof(struct pm_exec_hdr) || total_bytes > PM_EXEC_ARGS_MAX)
    return -1;

  struct pm_exec_hdr hdr;
  memmove(&hdr, buf, sizeof(hdr));
  if(hdr.reserved != 0 || hdr.argc > MAXARG || hdr.envc > MAXENV ||
     hdr.total_bytes != total_bytes)
    return -1;

  uint32 pos = sizeof(struct pm_exec_hdr);
  uint64 rel_sp = (uint64)USERSTACK * PGSIZE;

  for(uint32 i = 0; i < hdr.argc; i++){
    if(pos >= total_bytes)
      return -1;
    const char *start = (const char *)(buf + pos);
    uint32 len = 0;
    while(pos + len < total_bytes && start[len] != '\0')
      len++;
    if(pos + len >= total_bytes)
      return -1;
    len++; // include NUL
    if(rel_sp < len)
      return -1;
    rel_sp -= len;
    if(argv_out)
      argv_out[i] = start;
    pos += len;
  }

  for(uint32 i = 0; i < hdr.envc; i++){
    if(pos >= total_bytes)
      return -1;
    const char *start = (const char *)(buf + pos);
    uint32 len = 0;
    while(pos + len < total_bytes && start[len] != '\0')
      len++;
    if(pos + len >= total_bytes)
      return -1;
    len++;
    if(rel_sp < len)
      return -1;
    rel_sp -= len;
    if(envp_out)
      envp_out[i] = start;
    pos += len;
  }

  if(pos != total_bytes)
    return -1;

  uint64 env_vec = (uint64)(hdr.envc + 1) * sizeof(uint64);
  if(rel_sp < env_vec)
    return -1;
  rel_sp -= env_vec;
  rel_sp &= ~15ULL;

  uint64 arg_vec = (uint64)(hdr.argc + 1) * sizeof(uint64);
  if(rel_sp < arg_vec)
    return -1;

  return 0;
}

static int
exec_build_and_write_stack(struct pm_exec_sess *s)
{
  const char *argv_ptrs[MAXARG];
  const char *envp_ptrs[MAXENV];
  struct pm_exec_hdr hdr;
  memmove(&hdr, s->arg_buf, sizeof(hdr));

  if(exec_validate_arg_buf(s->arg_buf, hdr.total_bytes, argv_ptrs, envp_ptrs) < 0)
    return -1;

  uint64 stack_top = s->end_sz;
  uint64 stack_base = stack_top - (uint64)USERSTACK * PGSIZE;
  uint64 sp = stack_top;
  uint64 uenv[MAXENV + 1];
  uint64 ustack[MAXARG + 1];

  memset(pm_stack_scratch, 0, sizeof(pm_stack_scratch));

  for(uint32 i = 0; i < hdr.envc; i++){
    uint64 len = (uint64)strlen(envp_ptrs[i]) + 1;
    if(sp - stack_base < len)
      return -1;
    sp -= len;
    memmove(pm_stack_scratch + (sp - stack_base), envp_ptrs[i], (int)len);
    uenv[i] = sp;
  }
  uenv[hdr.envc] = 0;

  for(uint32 i = 0; i < hdr.argc; i++){
    uint64 len = (uint64)strlen(argv_ptrs[i]) + 1;
    if(sp - stack_base < len)
      return -1;
    sp -= len;
    memmove(pm_stack_scratch + (sp - stack_base), argv_ptrs[i], (int)len);
    ustack[i] = sp;
  }
  ustack[hdr.argc] = 0;

  uint64 env_bytes = (uint64)(hdr.envc + 1) * sizeof(uint64);
  if(sp - stack_base < env_bytes)
    return -1;
  sp -= env_bytes;
  sp &= ~15ULL;
  if(sp < stack_base)
    return -1;
  memmove(pm_stack_scratch + (sp - stack_base), uenv, (int)env_bytes);
  uint64 envp_sp = sp;

  uint64 arg_bytes = (uint64)(hdr.argc + 1) * sizeof(uint64);
  if(sp - stack_base < arg_bytes)
    return -1;
  sp -= arg_bytes;
  sp &= ~15ULL;
  if(sp < stack_base)
    return -1;
  memmove(pm_stack_scratch + (sp - stack_base), ustack, (int)arg_bytes);
  uint64 argv_sp = sp;

  if(proc_vm_write(s->pid, sp, pm_stack_scratch + (sp - stack_base),
                   stack_top - sp) < 0)
    return -1;

  memset(&s->commit, 0, sizeof(s->commit));
  s->commit.entry = s->elf.entry;
  s->commit.sp = sp;
  s->commit.argc = hdr.argc;
  s->commit.argv_sp = argv_sp;
  s->commit.envp_sp = envp_sp;
  pm_strcopy(s->exec_name, pm_basename(s->path), PM_PROC_NAME_MAX);
  return 0;
}

static void
exec_pump_segments(struct pm_exec_sess *s, int idx)
{
  if(s->aborted){
    exec_begin_close(s, idx, 0);
    return;
  }

  while(s->cur_ph < s->elf.phnum){
    struct proghdr *ph = &s->phs[s->cur_ph];
    if(ph->type != ELF_PROG_LOAD || s->seg_off >= ph->filesz){
      s->cur_ph++;
      s->seg_off = 0;
      continue;
    }

    // Consume any bytes of this segment already present in the initial 16 KiB read.
    if(ph->off + s->seg_off < (uint64)s->init_len){
      uint64 avail = (uint64)s->init_len - (ph->off + s->seg_off);
      uint64 rem = ph->filesz - s->seg_off;
      uint64 copy_n = (rem < avail) ? rem : avail;
      if(proc_vm_write(s->pid, ph->vaddr + s->seg_off,
                       s->stage + (ph->off + s->seg_off), copy_n) < 0){
        exec_begin_close(s, idx, 0);
        return;
      }
      s->seg_off += copy_n;
      continue;
    }

    // Stream remaining segment bytes from vfsd in STAGE_SZ chunks.
    s->init_len = 0;
    uint64 rem = ph->filesz - s->seg_off;
    uint32 ask = (rem > STAGE_SZ) ? STAGE_SZ : (uint32)rem;
    if(exec_submit_read(s, idx, EX_STREAM_SEG, ph->off + s->seg_off, 0, ask) < 0)
      exec_begin_close(s, idx, 0);
    return;
  }

  exec_begin_close(s, idx, 1);
}

static void
exec_enter_ponr(struct pm_exec_sess *s, int idx)
{
  if(s->aborted){
    exec_begin_close(s, idx, 0);
    return;
  }

  int has_load = 0, entry_ok = 0;
  uint64 sz = 0;

  // Validate all ELF program headers strictly BEFORE point_of_no_return.
  for(int i = 0; i < s->elf.phnum; i++){
    struct proghdr *ph = &s->phs[i];
    if(ph->type != ELF_PROG_LOAD)
      continue;
    if(ph->memsz < ph->filesz)
      goto bad_pre;
    if((ph->vaddr % PGSIZE) != 0 || ph->vaddr < PGROUNDUP(sz))
      goto bad_pre;
    if(ph->vaddr + ph->memsz < ph->vaddr || ph->vaddr + ph->memsz > DEV_DMA_BASE)
      goto bad_pre;
    if(ph->off > s->file_size || ph->filesz > s->file_size - ph->off)
      goto bad_pre;
    if(ph->memsz > 0)
      sz = ph->vaddr + ph->memsz;
    has_load = 1;
    if((ph->flags & ELF_PROG_FLAG_EXEC) &&
       s->elf.entry >= ph->vaddr &&
       s->elf.entry < ph->vaddr + ph->memsz)
      entry_ok = 1;
  }
  if(!has_load || !entry_ok)
    goto bad_pre;

  uint64 stack_guard_va = PGROUNDUP(sz);
  uint64 stack_bytes = (uint64)(USERSTACK + 1) * PGSIZE;
  if(stack_guard_va < sz ||
     stack_guard_va + stack_bytes < stack_guard_va ||
     stack_guard_va + stack_bytes > DEV_DMA_BASE)
    goto bad_pre;

  // ---- POINT OF NO RETURN ----
  // Reset target's existing user VM in-place (freeing old heap/stack/code RAM
  // before allocating the new image, with zero detached staging page tables).
  if(proc_vm_reset(s->rcvid) < 0)
    goto bad_pre;
  s->past_ponr = 1;

  for(int i = 0; i < s->elf.phnum; i++){
    struct proghdr *ph = &s->phs[i];
    if(ph->type != ELF_PROG_LOAD || ph->memsz == 0)
      continue;
    uint32 vmf = PROC_VM_PROT_READ;
    if(ph->flags & ELF_PROG_FLAG_WRITE)
      vmf |= PROC_VM_PROT_WRITE;
    if(ph->flags & ELF_PROG_FLAG_EXEC)
      vmf |= PROC_VM_PROT_EXEC;
    if(proc_vm_alloc(s->pid, ph->vaddr, ph->memsz, vmf) < 0){
      exec_begin_close(s, idx, 0);
      return;
    }
  }

  if(proc_vm_alloc(s->pid, stack_guard_va, stack_bytes,
                   PROC_VM_PROT_READ | PROC_VM_PROT_WRITE | PROC_VM_MAP_GUARD) < 0){
    exec_begin_close(s, idx, 0);
    return;
  }
  s->end_sz = stack_guard_va + stack_bytes;

  if(exec_build_and_write_stack(s) < 0){
    exec_begin_close(s, idx, 0);
    return;
  }

  s->cur_ph = 0;
  s->seg_off = 0;
  exec_pump_segments(s, idx);
  return;

bad_pre:
  exec_begin_close(s, idx, 0);
}

static void
on_exec_async_done(int idx, const struct ipc_async_done *done)
{
  if(idx < 0 || idx >= PM_MAX_EXEC || !exec_pool[idx].used)
    return;
  struct pm_exec_sess *s = &exec_pool[idx];

  switch(s->phase){
  case EX_OPEN: {
    if(done->ipc_ret != EIPC_OK || done->reply.status < 0){
      exec_finalize_sess(s, 0);
      return;
    }
    s->vfs_open = 1;
    s->vfs_slot = done->reply.status;
    s->vfs_gen = done->reply.data[0];
    s->file_size = done->reply.data[1];
    if(s->aborted || s->file_size < sizeof(struct elfhdr)){
      exec_begin_close(s, idx, 0);
      return;
    }
    s->init_len = 0;
    s->init_target = (s->file_size > STAGE_SZ) ? STAGE_SZ : (uint32)s->file_size;
    if(exec_submit_read(s, idx, EX_READ_INIT, 0, 0, s->init_target) < 0)
      exec_begin_close(s, idx, 0);
    return;
  }

  case EX_READ_INIT: {
    if(s->aborted || done->ipc_ret != EIPC_OK ||
       done->reply.status <= 0 || (uint32)done->reply.status > s->cur_ask){
      exec_begin_close(s, idx, 0);
      return;
    }
    s->init_len += (uint32)done->reply.status;
    if(s->init_len < sizeof(struct elfhdr)){
      uint32 rem = s->init_target - s->init_len;
      if(rem == 0 ||
         exec_submit_read(s, idx, EX_READ_INIT, s->init_len, s->init_len, rem) < 0)
        exec_begin_close(s, idx, 0);
      return;
    }
    memmove(&s->elf, s->stage, sizeof(s->elf));
    if(s->elf.magic != ELF_MAGIC ||
       s->elf.phentsize != sizeof(struct proghdr) ||
       s->elf.phnum == 0 || s->elf.phnum > PM_MAX_PHDR){
      exec_begin_close(s, idx, 0);
      return;
    }
    uint64 ph_bytes = (uint64)s->elf.phnum * sizeof(struct proghdr);
    if(s->elf.phoff > s->file_size || ph_bytes > s->file_size - s->elf.phoff){
      exec_begin_close(s, idx, 0);
      return;
    }
    if(s->elf.phoff + ph_bytes <= (uint64)s->init_len){
      memmove(s->phs, s->stage + s->elf.phoff, (int)ph_bytes);
      exec_enter_ponr(s, idx);
      return;
    }
    s->init_len = 0;
    s->ph_got = 0;
    if(exec_submit_read(s, idx, EX_READ_PHDR, s->elf.phoff, 0, (uint32)ph_bytes) < 0)
      exec_begin_close(s, idx, 0);
    return;
  }

  case EX_READ_PHDR: {
    if(s->aborted || done->ipc_ret != EIPC_OK ||
       done->reply.status <= 0 || (uint32)done->reply.status > s->cur_ask){
      exec_begin_close(s, idx, 0);
      return;
    }
    s->ph_got += (uint32)done->reply.status;
    uint32 ph_total = (uint32)s->elf.phnum * (uint32)sizeof(struct proghdr);
    if(s->ph_got < ph_total){
      if(exec_submit_read(s, idx, EX_READ_PHDR,
                          s->elf.phoff + s->ph_got, s->ph_got,
                          ph_total - s->ph_got) < 0)
        exec_begin_close(s, idx, 0);
      return;
    }
    memmove(s->phs, s->stage, (int)ph_total);
    exec_enter_ponr(s, idx);
    return;
  }

  case EX_STREAM_SEG: {
    if(s->aborted || done->ipc_ret != EIPC_OK ||
       done->reply.status <= 0 || (uint32)done->reply.status > s->cur_ask){
      exec_begin_close(s, idx, 0);
      return;
    }
    uint32 got = (uint32)done->reply.status;
    struct proghdr *ph = &s->phs[s->cur_ph];
    if(proc_vm_write(s->pid, ph->vaddr + s->seg_off,
                     s->stage, got) < 0){
      exec_begin_close(s, idx, 0);
      return;
    }
    s->seg_off += got;
    exec_pump_segments(s, idx);
    return;
  }

  case EX_CLOSE_DONE:
    s->vfs_open = 0;
    exec_finalize_sess(s, 1);
    return;

  case EX_CLOSE_FAIL:
    s->vfs_open = 0;
    exec_finalize_sess(s, 0);
    return;

  default:
    return;
  }
}

// ---- Async completion & pending queue pumps ----

static void
pm_pump_async_completions(void)
{
  struct ipc_async_done done[PM_MAX_ASYNC];
  int n;
  while((n = ipc_areap(pm_recv_cap, done, PM_MAX_ASYNC)) > 0){
    for(int i = 0; i < n; i++){
      uint slot = (uint)(done[i].cookie & 0xffULL);
      if(slot >= PM_MAX_ASYNC)
        continue;
      struct pm_async_slot *a = &async_slots[slot];
      if(a->kind == PM_ASYNC_NONE || a->cookie != done[i].cookie)
        continue;

      struct pm_async_slot cur = *a;
      pm_async_free(a);

      if(cur.kind == PM_ASYNC_FORK){
        struct pm_proc *parent = find_pm_proc(cur.ppid);
        struct pm_proc *child = find_pm_proc(cur.cpid);
        int vfs_ok = (done[i].ipc_ret == EIPC_DEAD) ||
                     (done[i].ipc_ret == EIPC_OK && done[i].reply.status == 0);
        int parent_ok = (parent != 0 && parent->state == PM_P_LIVE &&
                         !parent->exit_pending);

        if(child != 0 && parent_ok && vfs_ok && proc_resume(cur.cpid, 0) == 0){
          child->state = PM_P_LIVE;
          (void)pm_reply_direct(cur.rcvid, cur.cpid, 0);
        } else {
          if(child != 0){
            if(done[i].ipc_ret == EIPC_OK && done[i].reply.status == 0){
              // Clean cloned VFS FDs before releasing child's FROZEN kernel slot.
              child->aborted_frozen = 1;
              child->state = PM_P_EXITING_VFS;
              child->exit_vfs_sent = 0;
              (void)pm_submit_vfs_exit_proc(child);
            } else {
              (void)proc_abort(cur.cpid);
              memset(child, 0, sizeof(*child));
            }
          } else {
            (void)proc_abort(cur.cpid);
          }
          if(parent_ok)
            (void)pm_reply_direct(cur.rcvid, -1, 0);
        }
        pm_check_deferred_exit(cur.ppid);
      } else if(cur.kind == PM_ASYNC_EXIT){
        struct pm_proc *pp = find_pm_proc(cur.cpid);
        if(pp != 0 && pp->state == PM_P_EXITING_VFS){
          if(pp->aborted_frozen){
            (void)proc_abort(pp->pid);
            memset(pp, 0, sizeof(*pp));
          } else {
            (void)proc_free(pp->pid);
            pp->state = PM_P_ZOMBIE;
            pm_try_wake_waiter(pp->ppid);
          }
        }
      } else if(cur.kind == PM_ASYNC_EXEC){
        on_exec_async_done(cur.exec_idx, &done[i]);
      }
    }
  }
}

static void
pm_pump_pending(void)
{
  // Priority 1: Drain deferred VFS_OP_PM_EXIT submissions so process slots free
  // ahead of newly queued fork/exec bursts.
  for(int i = 0; i < NPROC && async_active_cnt < PM_MAX_ASYNC; i++){
    if(procs[i].state == PM_P_EXITING_VFS && !procs[i].exit_vfs_sent){
      if(pm_submit_vfs_exit_proc(&procs[i]) < 0)
        break;
    }
  }

  // Priority 2: Retry parked client requests.
  uint budget = pending_cnt;
  while(budget > 0 && pending_cnt > 0 && async_active_cnt < PM_MAX_ASYNC){
    budget--;
    struct ipc_request_msg saved = pending_q[pending_head];
    pending_head = (pending_head + 1) % PM_PENDING_MAX;
    pending_cnt--;
    pm_dispatch_request(&saved);
  }
}

// ---- Synchronous IPC request handlers ----

static int
handle_fork(const struct ipc_request_msg *req)
{
  procd_drain_exits();

  struct pm_proc *parent = find_pm_proc(req->sender_pid);
  if(parent == 0 || parent->state != PM_P_LIVE || parent->exit_pending)
    return -1;

  int flags = (int)req->data[0];
  int tier = (int)req->data[1];
  int ncaps = (int)req->data[2];
  if((flags & ~FORK_CLEAN_CAPS) != 0)
    return -1;
  if(tier < PROC_TIER_FREE || tier > PROC_TIER_USER_MAX)
    return -1;
  if(ncaps < 0 || ncaps > NOIPC)
    return -1;

  if(ncaps > 0){
    uint32 need = (uint32)ncaps * (uint32)sizeof(struct pm_cap_spec);
    if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < need)
      return -1;
    if(ipc_grant_read(req->rcvid, 0, fork_specs_scratch, 0, need) != EIPC_OK)
      return -1;
    for(int i = 0; i < ncaps; i++){
      int has_nul = 0;
      for(uint k = 0; k < PM_CAP_NAME_MAX; k++){
        if(fork_specs_scratch[i].name[k] == '\0'){
          has_nul = 1;
          break;
        }
      }
      if(!has_nul)
        return -1;
    }
  }

  struct pm_proc *child = alloc_pm_proc(PM_P_FORKING);
  if(child == 0)
    return -1;

  struct pm_async_slot *a = pm_async_alloc(PM_ASYNC_FORK);
  if(a == 0){
    memset(child, 0, sizeof(*child));
    return (pm_park_req(req) == 0) ? PM_DEFERRED : -1;
  }

  int cpid = fork_frozen(req->rcvid, flags);
  if(cpid <= 0){
    pm_async_free(a);
    memset(child, 0, sizeof(*child));
    return -1;
  }

  if(tier > PROC_TIER_FREE && proc_set_tier(cpid, tier) < 0){
    (void)proc_abort(cpid);
    pm_async_free(a);
    memset(child, 0, sizeof(*child));
    return -1;
  }

  for(int i = 0; i < ncaps; i++){
    const char *cname = (fork_specs_scratch[i].name[0] != '\0')
                        ? fork_specs_scratch[i].name : 0;
    if(ipc_cap_grant(req->rcvid, cpid, fork_specs_scratch[i].src_cap,
                     fork_specs_scratch[i].rights,
                     fork_specs_scratch[i].badge, cname) < 0){
      (void)proc_abort(cpid);
      pm_async_free(a);
      memset(child, 0, sizeof(*child));
      return -1;
    }
  }

  child->state = PM_P_FORKING;
  child->pid = cpid;
  child->ppid = parent->pid;
  child->tier = (tier > PROC_TIER_FREE) ? tier : parent->tier;
  child->is_svc = 0;
  pm_strcopy(child->name, parent->name, PM_PROC_NAME_MAX);

  a->rcvid = req->rcvid;
  a->ppid = parent->pid;
  a->cpid = cpid;

  struct ipc_request_msg vreq;
  memset(&vreq, 0, sizeof(vreq));
  vreq.tag = VFS_OP_PM_FORK;
  vreq.data[0] = (uint64)parent->pid;
  vreq.data[1] = (uint64)cpid;

  int rc = ipc_acall(pm_vfs_cap, pm_recv_cap, a->cookie, &vreq, 0, 0);
  if(rc == EIPC_OK)
    return PM_DEFERRED;

  pm_async_free(a);
  if(rc == EIPC_DEAD){
    if(proc_resume(cpid, 0) == 0){
      child->state = PM_P_LIVE;
      return cpid;
    }
  }
  (void)proc_abort(cpid);
  memset(child, 0, sizeof(*child));
  if(rc == EIPC_BUSY && pm_park_req(req) == 0)
    return PM_DEFERRED;
  return -1;
}

static int
handle_exec(const struct ipc_request_msg *req)
{
  procd_drain_exits();

  struct pm_proc *caller = find_pm_proc(req->sender_pid);
  if(caller == 0 || caller->state != PM_P_LIVE || caller->exit_pending)
    return -1;

  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] == 0 ||
     (req->grant_flags[1] & IPC_GRANT_R) == 0 ||
     req->grant_len[1] < sizeof(struct pm_exec_hdr))
    return -1;

  if(async_active_cnt >= PM_MAX_ASYNC)
    return (pm_park_req(req) == 0) ? PM_DEFERRED : -1;

  int eidx = -1;
  struct pm_exec_sess *s = exec_alloc_sess(&eidx);
  if(s == 0)
    return (pm_park_req(req) == 0) ? PM_DEFERRED : -1;

  if(extract_cstr_grant(req, 0, s->path, MAXPATH) < 0 ||
     s->path[0] == '\0' ||
     pm_strncmp(s->path, "/boot/", 6) == 0){
    memset(s, 0, sizeof(*s));
    return -1;
  }

  struct pm_exec_hdr hdr;
  if(ipc_grant_read(req->rcvid, 1, &hdr, 0, sizeof(hdr)) != EIPC_OK ||
     hdr.total_bytes < sizeof(hdr) ||
     hdr.total_bytes > PM_EXEC_ARGS_MAX ||
     hdr.total_bytes > req->grant_len[1] ||
     ipc_grant_read(req->rcvid, 1, s->arg_buf, 0, hdr.total_bytes) != EIPC_OK ||
     exec_validate_arg_buf(s->arg_buf, hdr.total_bytes, 0, 0) < 0){
    memset(s, 0, sizeof(*s));
    return -1;
  }

  struct pm_async_slot *a = pm_async_alloc(PM_ASYNC_EXEC);
  if(a == 0){
    memset(s, 0, sizeof(*s));
    return (pm_park_req(req) == 0) ? PM_DEFERRED : -1;
  }

  s->phase = EX_OPEN;
  s->pid = caller->pid;
  s->rcvid = req->rcvid;
  a->exec_idx = eidx;

  struct ipc_request_msg vreq;
  struct ipc_grant g;
  memset(&vreq, 0, sizeof(vreq));
  vreq.tag = VFS_OP_PM_EXEC_OPEN;
  vreq.data[0] = (uint64)caller->pid;

  g.va = (uint64)s->path;
  g.len = strlen(s->path) + 1;
  g.flags = IPC_GRANT_R;

  int rc = ipc_acall(pm_vfs_cap, pm_recv_cap, a->cookie, &vreq, &g, 1);
  if(rc == EIPC_OK)
    return PM_DEFERRED;

  pm_async_free(a);
  memset(s, 0, sizeof(*s));
  if(rc == EIPC_BUSY && pm_park_req(req) == 0)
    return PM_DEFERRED;
  return -1;
}

static int
handle_wait(const struct ipc_request_msg *req, uint64 *d0_out)
{
  procd_drain_exits();

  struct pm_proc *parent = find_pm_proc(req->sender_pid);
  if(parent == 0 || parent->state != PM_P_LIVE ||
     parent->exit_pending || parent->wait_rcvid != 0)
    return -1;

  int has_grant = 0;
  if(req->grant_len[0] > 0 || req->grant_flags[0] != 0){
    if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
       req->grant_len[0] < sizeof(int))
      return -1;
    has_grant = 1;
  }

  int havekids = 0;
  int upward_live = 0;
  int ptier = -1;

  for(int i = 0; i < NPROC; i++){
    struct pm_proc *c = &procs[i];
    if(c->state == PM_P_UNUSED || c->state == PM_P_FORKING ||
       c->aborted_frozen || c->ppid != parent->pid)
      continue;

    havekids = 1;
    if(c->state == PM_P_ZOMBIE){
      if(has_grant){
        int grc = ipc_grant_write(req->rcvid, 0, 0, &c->xstate, sizeof(int));
        if(grc == EIPC_DEAD)
          return PM_DEFERRED;
        if(grc != EIPC_OK)
          return -1;
      }
      int zpid = c->pid;
      uint64 zx = (uint64)(uint32)c->xstate;
      if(pm_reply_direct(req->rcvid, zpid, zx) == EIPC_DEAD)
        return PM_DEFERRED;
      memset(c, 0, sizeof(*c));
      (void)d0_out;
      return PM_DEFERRED;
    }

    if(c->state == PM_P_LIVE){
      if(ptier < 0)
        ptier = proc_get_tier(parent->pid);
      if(ptier > PROC_TIER_FREE){
        int ctier = proc_get_tier(c->pid);
        if(ctier >= 0 && ctier < ptier)
          upward_live = 1;
      }
    }
  }

  if(!havekids || upward_live)
    return -1;

  parent->wait_rcvid = req->rcvid;
  parent->wait_has_grant = has_grant;
  return PM_DEFERRED;
}

static int
handle_kill(const struct ipc_request_msg *req)
{
  procd_drain_exits();

  int target_pid = (int)req->data[0];
  if(target_pid <= 1 || target_pid == pm_self_pid)
    return -1;
  return proc_kill(target_pid);
}

static int
handle_findpid(const struct ipc_request_msg *req)
{
  procd_drain_exits();

  char name[PM_PROC_NAME_MAX];
  if(extract_cstr_grant(req, 0, name, sizeof(name)) < 0 || name[0] == '\0')
    return -1;

  for(int i = 0; i < NPROC; i++){
    if(procs[i].state == PM_P_LIVE &&
       !procs[i].exit_pending &&
       procs[i].name[0] != '\0' &&
       pm_strncmp(procs[i].name, name, PM_PROC_NAME_MAX) == 0)
      return procs[i].pid;
  }
  return -1;
}

static int
handle_register_svc(const struct ipc_request_msg *req)
{
  if(req->badge != PM_BADGE_INIT)
    return -1;

  procd_drain_exits();

  int svc_pid = (int)req->data[0];
  int svc_tier = (int)req->data[1];
  if(svc_pid <= 1 || svc_pid == pm_self_pid ||
     svc_tier < PROC_TIER_FREE || svc_tier > PROC_TIER_MAX)
    return -1;

  struct pm_proc *pp = find_pm_proc(svc_pid);
  if(pp == 0){
    pp = alloc_pm_proc(PM_P_LIVE);
    if(pp == 0)
      return -1;
  } else {
    memset(pp, 0, sizeof(*pp));
    pp->state = PM_P_LIVE;
  }
  pp->pid = svc_pid;
  pp->ppid = 1;
  pp->tier = svc_tier;
  pp->is_svc = 1;
  pp->name[0] = '\0';
  return 0;
}

static int
handle_publish_svc(const struct ipc_request_msg *req)
{
  if(req->badge != PM_BADGE_INIT)
    return -1;

  procd_drain_exits();

  int svc_pid = (int)req->data[0];
  char name[PM_PROC_NAME_MAX];
  if(extract_cstr_grant(req, 0, name, sizeof(name)) < 0 || name[0] == '\0')
    return -1;

  struct pm_proc *pp = find_pm_proc(svc_pid);
  if(pp == 0 || pp->state != PM_P_LIVE || !pp->is_svc)
    return -1;
  pm_strcopy(pp->name, name, PM_PROC_NAME_MAX);
  return 0;
}

static int
handle_proclist(const struct ipc_request_msg *req, uint64 *d0_out)
{
  procd_drain_exits();

  int max_n = (int)req->data[0];
  if(max_n < 0)
    return -1;
  if(max_n > 0){
    uint64 need = (uint64)(uint32)max_n * sizeof(struct pm_proc_info);
    if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
       need > (uint64)req->grant_len[0])
      return -1;
  }

  int total = 0;
  for(int i = 0; i < NPROC; i++){
    struct pm_proc *c = &procs[i];
    if(c->state == PM_P_UNUSED || c->state == PM_P_FORKING ||
       c->aborted_frozen || (c->is_svc && c->name[0] == '\0'))
      continue;

    if(c->state == PM_P_LIVE && !c->exit_pending){
      int kt = proc_get_tier(c->pid);
      if(kt >= 0)
        c->tier = kt;
    }

    uint16 st = PM_STATE_LIVE;
    if(c->state == PM_P_ZOMBIE)
      st = PM_STATE_ZOMBIE;
    else if(c->state == PM_P_EXITING_VFS || c->exit_pending)
      st = PM_STATE_EXITING;
    else if(c->wait_rcvid != 0)
      st = PM_STATE_WAIT;

    struct pm_proc_info info;
    memset(&info, 0, sizeof(info));
    info.pid = c->pid;
    info.ppid = c->ppid;
    info.tier = c->tier;
    info.state = st;
    info.flags = c->is_svc ? PM_INFO_SVC : 0;
    pm_strcopy(info.name, c->name, PM_PROC_NAME_MAX);

    int pos = total++;
    while(pos > 0 && proclist_scratch[pos - 1].pid > info.pid){
      proclist_scratch[pos] = proclist_scratch[pos - 1];
      pos--;
    }
    proclist_scratch[pos] = info;
  }

  *d0_out = (uint64)total;
  if(max_n == 0)
    return total;

  int copy_n = (total < max_n) ? total : max_n;
  if(copy_n > 0){
    int grc = ipc_grant_write(req->rcvid, 0, 0, proclist_scratch,
                              (uint64)copy_n * sizeof(struct pm_proc_info));
    if(grc == EIPC_DEAD)
      return PM_DEFERRED;
    if(grc != EIPC_OK)
      return -1;
  }
  return copy_n;
}

static void
pm_dispatch_request(const struct ipc_request_msg *req)
{
  int status;
  uint64 d0 = 0;

  switch(req->tag){
  case PM_OP_PING:
    status = 0;
    break;
  case PM_OP_FORK:
    status = handle_fork(req);
    break;
  case PM_OP_EXEC:
    status = handle_exec(req);
    break;
  case PM_OP_WAIT:
    status = handle_wait(req, &d0);
    break;
  case PM_OP_KILL:
    status = handle_kill(req);
    break;
  case PM_OP_FINDPID:
    status = handle_findpid(req);
    break;
  case PM_OP_REGISTER_SVC:
    status = handle_register_svc(req);
    break;
  case PM_OP_PUBLISH_SVC:
    status = handle_publish_svc(req);
    break;
  case PM_OP_PROCLIST:
    status = handle_proclist(req, &d0);
    break;
  default:
    status = EIPC_INVAL;
    break;
  }

  if(status != PM_DEFERRED)
    pm_reply_status(req->rcvid, status, d0);
}

int
main(void)
{
  pm_recv_cap = ipc_cap_find(CAP_NAME_SELF);
  pm_vfs_cap = ipc_cap_find(CAP_NAME_VFSD);
  if(pm_recv_cap < 0 || pm_vfs_cap < 0)
    exit(1);

  if(pm_bind(pm_recv_cap, PM_NOTIFY_EXIT) != EIPC_OK)
    exit(1);

  pm_self_pid = getpid();

  // Seed PID 1 (init) and procd itself as non-killable system anchors.
  struct pm_proc *init_p = alloc_pm_proc(PM_P_LIVE);
  struct pm_proc *self_p = alloc_pm_proc(PM_P_LIVE);
  if(init_p == 0 || self_p == 0)
    exit(1);

  init_p->pid = 1;
  init_p->ppid = 0;
  init_p->tier = PROC_TIER_FREE;
  init_p->is_svc = 1;
  pm_strcopy(init_p->name, "init", PM_PROC_NAME_MAX);

  int self_tier = proc_get_tier(0);
  self_p->pid = pm_self_pid;
  self_p->ppid = 1;
  self_p->tier = (self_tier >= 0) ? self_tier : PROC_TIER_FREE;
  self_p->is_svc = 1;
  pm_strcopy(self_p->name, "procd", PM_PROC_NAME_MAX);

  procd_drain_exits();

  ipc_loop_init(&pm_loop, pm_recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&pm_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & PM_NOTIFY_EXIT)
        procd_drain_exits();
      if((req.notify & IPC_NOTIFY_ASYNC) || async_active_cnt > 0)
        pm_pump_async_completions();
      pm_pump_pending();
      continue;
    }

    if(req.rcvid == 0)
      continue;

    pm_dispatch_request(&req);
    pm_pump_pending();
  }

  exit(1);
}

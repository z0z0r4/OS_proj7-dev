// SPDX-License-Identifier: BSD-2-Clause
//
// Centralized user-space Virtual File System / FD table manager (vfsd).
//
// Route 2 architecture:
//   - Kernel IPC stays pure (zero per-object refcnts or gate stubs; only
//     stamps unforgeable sender_pid and fires synchronous HOOK_FORK/HOOK_EXIT).
//   - vfsd owns proc_table[pid].ofile[NOFILE], vfs_file[NFILE] refcounts and
//     shared offsets, in-memory pipes, non-blocking console delegation to
//     consoled, and temporary raw-inode bridging via kfs_cmd().
//

#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "kernel/ipc.h"
#include "kernel/console_abi.h"
#include "kernel/proc_hook_abi.h"
#include "kernel/vfs_abi.h"
#include "kernel/kfs_tmp.h"
#include "user/user.h"

#define T_DIR     1
#define T_FILE    2
#define T_DEVICE  3
#define CONSOLE   1

#define NPIPE     64
#define PIPESIZE  512
#define STAGE_SZ  4096

enum vf_type {
  VF_NONE = 0,
  VF_INODE,
  VF_CONSOLE,
  VF_PIPE
};

struct vfs_file {
  enum vf_type type;
  int   refcnt;
  char  readable;
  char  writable;
  short pipe_id;
  int   kslot;
  uint  off;
};

struct vfs_proc {
  int   used;
  int   pid;
  short ofile[NOFILE];
};

struct vfs_pipe {
  int  used;
  int  readopen;
  int  writeopen;
  uint nread;
  uint nwrite;
  char data[PIPESIZE];
};

enum wait_kind {
  WAIT_NONE = 0,
  WAIT_CONSOLE_READ,
  WAIT_PIPE_READ,
  WAIT_PIPE_WRITE
};

struct io_waiter {
  enum wait_kind kind;
  int    pid;
  int    pipe_id;
  uint64 rcvid;
  uint32 len;
  uint32 off;
  uint64 seq;
};

static int recv_cap;
static int console_cap;

static struct vfs_proc procs[NPROC];
static struct vfs_file vfiles[NFILE];
static struct vfs_pipe pipes[NPIPE];
static struct io_waiter waiters[NPROC];
static uint64 wait_seq_gen;
static uchar fs_stage[STAGE_SZ];

static void pump_pipe(int pipe_id);

static void
reply_status(uint64 rcvid, int status, uint64 d0)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  rep.data[0] = d0;
  ipc_reply(rcvid, &rep);
}

static struct vfs_proc *
find_proc(int pid)
{
  if(pid <= 0)
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(procs[i].used && procs[i].pid == pid)
      return &procs[i];
  }
  return 0;
}

static struct vfs_proc *
find_or_alloc_proc(int pid)
{
  struct vfs_proc *vp = find_proc(pid);
  if(vp != 0)
    return vp;
  if(pid <= 0)
    return 0;
  for(int i = 0; i < NPROC; i++){
    if(!procs[i].used){
      procs[i].used = 1;
      procs[i].pid = pid;
      for(int fd = 0; fd < NOFILE; fd++)
        procs[i].ofile[fd] = -1;
      return &procs[i];
    }
  }
  return 0;
}

static int
alloc_fd(struct vfs_proc *vp, int vf_idx)
{
  for(int fd = 0; fd < NOFILE; fd++){
    if(vp->ofile[fd] < 0){
      vp->ofile[fd] = (short)vf_idx;
      return fd;
    }
  }
  return -1;
}

static int
alloc_vfile(void)
{
  for(int i = 0; i < NFILE; i++){
    if(vfiles[i].refcnt == 0 && vfiles[i].type == VF_NONE){
      memset(&vfiles[i], 0, sizeof(vfiles[i]));
      vfiles[i].refcnt = 1;
      vfiles[i].kslot = -1;
      vfiles[i].pipe_id = -1;
      return i;
    }
  }
  return -1;
}

static int
alloc_pipe_slot(void)
{
  for(int i = 0; i < NPIPE; i++){
    if(!pipes[i].used){
      memset(&pipes[i], 0, sizeof(pipes[i]));
      pipes[i].used = 1;
      pipes[i].readopen = 1;
      pipes[i].writeopen = 1;
      return i;
    }
  }
  return -1;
}

static int
park_waiter(enum wait_kind kind, int pid, int pipe_id,
            uint64 rcvid, uint32 len, uint32 off)
{
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind == WAIT_NONE){
      waiters[i].kind = kind;
      waiters[i].pid = pid;
      waiters[i].pipe_id = pipe_id;
      waiters[i].rcvid = rcvid;
      waiters[i].len = len;
      waiters[i].off = off;
      waiters[i].seq = ++wait_seq_gen;
      return 0;
    }
  }
  return -1;
}

static int
has_console_waiters(void)
{
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind == WAIT_CONSOLE_READ)
      return 1;
  }
  return 0;
}

static struct io_waiter *
oldest_waiter(enum wait_kind kind, int pipe_id)
{
  struct io_waiter *best = 0;
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind != kind)
      continue;
    if(kind != WAIT_CONSOLE_READ && waiters[i].pipe_id != pipe_id)
      continue;
    if(best == 0 || waiters[i].seq < best->seq)
      best = &waiters[i];
  }
  return best;
}

static void
pipe_close_end(int pipe_id, int writable)
{
  if(pipe_id < 0 || pipe_id >= NPIPE || !pipes[pipe_id].used)
    return;

  struct vfs_pipe *pi = &pipes[pipe_id];
  if(writable)
    pi->writeopen = 0;
  else
    pi->readopen = 0;

  pump_pipe(pipe_id);

  if(!pi->readopen && !pi->writeopen){
    memset(pi, 0, sizeof(*pi));
  }
}

static void
vfile_close(int vf_idx)
{
  if(vf_idx < 0 || vf_idx >= NFILE)
    return;
  struct vfs_file *vf = &vfiles[vf_idx];
  if(vf->refcnt <= 0)
    return;
  if(--vf->refcnt > 0)
    return;

  struct vfs_file copy = *vf;
  memset(vf, 0, sizeof(*vf));
  vf->kslot = -1;
  vf->pipe_id = -1;

  if(copy.type == VF_PIPE){
    pipe_close_end(copy.pipe_id, copy.writable);
  } else if(copy.type == VF_INODE || copy.type == VF_CONSOLE){
    if(copy.kslot >= 0)
      kfs_cmd(KFS_IPUT, (uint64)copy.kslot, 0, 0, 0);
  }
}

// Execute one non-blocking attempt to read from pipe into caller grant[0].
// Returns 1 if completed (replied or caller dead), 0 if must block (empty & writeopen).
static int
pipe_step_read(struct vfs_pipe *pi, uint64 rcvid, uint32 n)
{
  if(n == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }
  if(pi->nread == pi->nwrite){
    if(!pi->writeopen){
      reply_status(rcvid, 0, 0);
      return 1;
    }
    return 0;
  }

  uint32 avail = pi->nwrite - pi->nread;
  uint32 m = (n < avail) ? n : avail;
  char stage[PIPESIZE];
  for(uint32 i = 0; i < m; i++)
    stage[i] = pi->data[(pi->nread + i) % PIPESIZE];

  int rc = ipc_grant_write(rcvid, 0, 0, stage, m);
  if(rc == EIPC_DEAD){
    // Caller was killed before receiving these bytes; keep them in the pipe.
    return 1;
  }
  if(rc != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }

  pi->nread += m;
  reply_status(rcvid, (int)m, 0);
  return 1;
}

// Execute non-blocking write progress from caller grant[0] + *io_off into pipe.
// Returns 1 if completed (replied or caller dead), 0 if buffer full & readopen.
static int
pipe_step_write(struct vfs_pipe *pi, uint64 rcvid, uint32 n, uint32 *io_off)
{
  if(!pi->readopen){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  if(n == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }

  char stage[PIPESIZE];
  uint32 off = *io_off;

  while(off < n && (pi->nwrite - pi->nread) < PIPESIZE){
    if(!pi->readopen){
      *io_off = off;
      reply_status(rcvid, -1, 0);
      return 1;
    }
    uint32 space = PIPESIZE - (pi->nwrite - pi->nread);
    uint32 chunk = n - off;
    if(chunk > space)
      chunk = space;

    int rc = ipc_grant_read(rcvid, 0, stage, off, chunk);
    if(rc == EIPC_DEAD){
      *io_off = off;
      return 1;
    }
    if(rc != EIPC_OK){
      *io_off = off;
      reply_status(rcvid, (off > 0) ? (int)off : -1, 0);
      return 1;
    }

    for(uint32 i = 0; i < chunk; i++)
      pi->data[(pi->nwrite + i) % PIPESIZE] = stage[i];
    pi->nwrite += chunk;
    off += chunk;
  }

  *io_off = off;
  if(off >= n){
    reply_status(rcvid, (int)n, 0);
    return 1;
  }
  if(!pi->readopen){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  return 0;
}

static void
pump_pipe(int pipe_id)
{
  if(pipe_id < 0 || pipe_id >= NPIPE || !pipes[pipe_id].used)
    return;
  struct vfs_pipe *pi = &pipes[pipe_id];

  for(;;){
    int progressed = 0;

    // 1. Satisfy parked readers while data is buffered or write end closed.
    while(pi->nread != pi->nwrite || !pi->writeopen){
      struct io_waiter *w = oldest_waiter(WAIT_PIPE_READ, pipe_id);
      if(w == 0)
        break;
      struct io_waiter cur = *w;
      memset(w, 0, sizeof(*w));
      if(pipe_step_read(pi, cur.rcvid, cur.len))
        progressed = 1;
    }

    // 2. Advance parked writers while space is available or read end closed.
    while((pi->nwrite - pi->nread) < PIPESIZE || !pi->readopen){
      struct io_waiter *w = oldest_waiter(WAIT_PIPE_WRITE, pipe_id);
      if(w == 0)
        break;
      uint32 off = w->off;
      if(pipe_step_write(pi, w->rcvid, w->len, &off)){
        memset(w, 0, sizeof(*w));
        progressed = 1;
      } else {
        if(off != w->off)
          progressed = 1;
        w->off = off;
        break;
      }
    }

    if(!progressed)
      break;
  }
}

// Non-blocking attempt to satisfy one console read from consoled.
// Returns 1 if completed (replied or caller dead), 0 if CONSOLE_AGAIN.
static int
console_step_read(uint64 rcvid, uint32 len)
{
  if(len == 0){
    reply_status(rcvid, 0, 0);
    return 1;
  }

  uint32 ask = len < STAGE_SZ ? len : STAGE_SZ;
  struct ipc_request_msg creq;
  struct ipc_reply_msg cresp;
  struct ipc_grant cgrant;

  memset(&creq, 0, sizeof(creq));
  memset(&cresp, 0, sizeof(cresp));
  creq.tag = CONSOLE_OP_READ_POLL;
  cgrant.va = (uint64)fs_stage;
  cgrant.len = ask;
  cgrant.flags = IPC_GRANT_W;

  if(ipc_call_grant(console_cap, &creq, &cresp, &cgrant, 1) != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  if(cresp.status == CONSOLE_AGAIN)
    return 0;
  if(cresp.status < 0){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  if(cresp.status == 0){
    // Ctrl-D EOF
    reply_status(rcvid, 0, 0);
    return 1;
  }

  uint32 got = (uint32)cresp.status;
  int rc = ipc_grant_write(rcvid, 0, 0, fs_stage, got);
  if(rc == EIPC_DEAD)
    return 1;
  if(rc != EIPC_OK){
    reply_status(rcvid, -1, 0);
    return 1;
  }
  reply_status(rcvid, (int)got, 0);
  return 1;
}

static void
pump_console_waiters(void)
{
  for(;;){
    struct io_waiter *w = oldest_waiter(WAIT_CONSOLE_READ, -1);
    if(w == 0)
      break;
    if(console_step_read(w->rcvid, w->len)){
      memset(w, 0, sizeof(*w));
    } else {
      break;
    }
  }
}

static int
read_grant_cstr(uint64 rcvid, char *dst, uint32 max_len)
{
  // Fast path: try copying full MAXPATH window if entirely mapped.
  if(ipc_grant_read(rcvid, 0, dst, 0, max_len) == EIPC_OK){
    for(uint32 i = 0; i < max_len; i++){
      if(dst[i] == '\0')
        return 0;
    }
    return -1;
  }

  // Fallback for short strings near an unmapped page boundary: copy byte-by-byte.
  for(uint32 i = 0; i < max_len; i++){
    if(ipc_grant_read(rcvid, 0, &dst[i], i, 1) != EIPC_OK)
      return -1;
    if(dst[i] == '\0')
      return 0;
  }
  return -1;
}

static void
handle_open(const struct ipc_request_msg *req)
{
  int pid = req->sender_pid;
  int omode = (int)req->data[0];

  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] == 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  char path[MAXPATH];
  uint32 lim = req->grant_len[0] < MAXPATH ? req->grant_len[0] : MAXPATH;
  if(read_grant_cstr(req->rcvid, path, lim) < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_or_alloc_proc(pid);
  if(vp == 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int vf_idx = alloc_vfile();
  if(vf_idx < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int fd = alloc_fd(vp, vf_idx);
  if(fd < 0){
    vfiles[vf_idx].refcnt = 0;
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct kfs_open_info info;
  if(kfs_cmd(KFS_OPEN, (uint64)pid, (uint64)path, (uint64)omode, (uint64)&info) < 0){
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    reply_status(req->rcvid, -1, 0);
    return;
  }

  if(info.type == T_DEVICE && info.major != CONSOLE){
    kfs_cmd(KFS_IPUT, (uint64)info.kslot, 0, 0, 0);
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_file *vf = &vfiles[vf_idx];
  vf->type = (info.type == T_DEVICE) ? VF_CONSOLE : VF_INODE;
  vf->kslot = info.kslot;
  vf->off = 0;
  vf->readable = !(omode & O_WRONLY);
  vf->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  reply_status(req->rcvid, fd, 0);
}

static void
handle_read(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->readable){
    reply_status(req->rcvid, -1, 0);
    return;
  }
  if(n == 0){
    reply_status(req->rcvid, 0, 0);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  if(vf->type == VF_PIPE){
    struct vfs_pipe *pi = &pipes[vf->pipe_id];
    if(oldest_waiter(WAIT_PIPE_READ, vf->pipe_id) == 0 &&
       pipe_step_read(pi, req->rcvid, (uint32)n)){
      pump_pipe(vf->pipe_id);
      return;
    }
    if(park_waiter(WAIT_PIPE_READ, req->sender_pid, vf->pipe_id,
                   req->rcvid, (uint32)n, 0) < 0)
      reply_status(req->rcvid, -1, 0);
    return;
  }

  if(vf->type == VF_CONSOLE){
    if(!has_console_waiters() && console_step_read(req->rcvid, (uint32)n))
      return;
    if(park_waiter(WAIT_CONSOLE_READ, req->sender_pid, -1,
                   req->rcvid, (uint32)n, 0) < 0)
      reply_status(req->rcvid, -1, 0);
    return;
  }

  if(vf->type == VF_INODE){
    uint32 total = 0;
    while(total < (uint32)n){
      uint32 chunk = (uint32)n - total;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;

      uint saved_off = vf->off;
      int r = kfs_cmd(KFS_READI, (uint64)vf->kslot, (uint64)fs_stage,
                      (uint64)&vf->off, (uint64)chunk);
      if(r < 0){
        reply_status(req->rcvid, (total > 0) ? (int)total : -1, 0);
        return;
      }
      if(r == 0)
        break;

      if(ipc_grant_write(req->rcvid, 0, total, fs_stage, (uint32)r) != EIPC_OK){
        vf->off = saved_off;
        reply_status(req->rcvid, (total > 0) ? (int)total : -1, 0);
        return;
      }
      total += (uint32)r;
      if((uint32)r < chunk)
        break;
    }
    reply_status(req->rcvid, (int)total, 0);
    return;
  }

  reply_status(req->rcvid, -1, 0);
}

static void
handle_write(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->writable){
    reply_status(req->rcvid, -1, 0);
    return;
  }
  if(n == 0){
    reply_status(req->rcvid, 0, 0);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < (uint32)n){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  if(vf->type == VF_PIPE){
    int pid_slot = vf->pipe_id;
    struct vfs_pipe *pi = &pipes[pid_slot];
    uint32 off = 0;
    if(oldest_waiter(WAIT_PIPE_WRITE, pid_slot) == 0){
      int done = pipe_step_write(pi, req->rcvid, (uint32)n, &off);
      pump_pipe(pid_slot);
      if(done)
        return;
      // Re-try after pumping readers in case space just opened up!
      done = pipe_step_write(pi, req->rcvid, (uint32)n, &off);
      pump_pipe(pid_slot);
      if(done)
        return;
    }
    if(park_waiter(WAIT_PIPE_WRITE, req->sender_pid, pid_slot,
                   req->rcvid, (uint32)n, off) < 0)
      reply_status(req->rcvid, -1, 0);
    return;
  }

  if(vf->type == VF_CONSOLE){
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, fs_stage, done, chunk) != EIPC_OK){
        reply_status(req->rcvid, (done > 0) ? (int)done : -1, 0);
        return;
      }

      struct ipc_request_msg creq;
      struct ipc_reply_msg cresp;
      struct ipc_grant cgrant;
      memset(&creq, 0, sizeof(creq));
      memset(&cresp, 0, sizeof(cresp));
      creq.tag = CONSOLE_OP_WRITE;
      cgrant.va = (uint64)fs_stage;
      cgrant.len = chunk;
      cgrant.flags = IPC_GRANT_R;

      if(ipc_call_grant(console_cap, &creq, &cresp, &cgrant, 1) != EIPC_OK ||
         cresp.status < 0){
        reply_status(req->rcvid, (done > 0) ? (int)done : -1, 0);
        return;
      }
      done += (uint32)cresp.status;
      if((uint32)cresp.status < chunk)
        break;
    }
    reply_status(req->rcvid, (int)done, 0);
    return;
  }

  if(vf->type == VF_INODE){
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, fs_stage, done, chunk) != EIPC_OK){
        reply_status(req->rcvid, -1, 0);
        return;
      }
      int w = kfs_cmd(KFS_WRITEI, (uint64)vf->kslot, (uint64)fs_stage,
                      (uint64)&vf->off, (uint64)chunk);
      if(w != (int)chunk){
        reply_status(req->rcvid, -1, 0);
        return;
      }
      done += chunk;
    }
    reply_status(req->rcvid, (int)done, 0);
    return;
  }

  reply_status(req->rcvid, -1, 0);
}

static void
handle_close(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int vf_idx = vp->ofile[fd];
  vp->ofile[fd] = -1;
  vfile_close(vf_idx);
  reply_status(req->rcvid, 0, 0);
}

static void
handle_dup(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int vf_idx = vp->ofile[fd];
  int new_fd = alloc_fd(vp, vf_idx);
  if(new_fd < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  vfiles[vf_idx].refcnt++;
  reply_status(req->rcvid, new_fd, 0);
}

static void
handle_fstat(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE){
    reply_status(req->rcvid, -1, 0);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < sizeof(struct stat)){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(vf->type != VF_INODE && vf->type != VF_CONSOLE){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct stat st;
  if(kfs_cmd(KFS_STATI, (uint64)vf->kslot, (uint64)&st, 0, 0) < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }
  if(ipc_grant_write(req->rcvid, 0, 0, &st, sizeof(st)) != EIPC_OK){
    reply_status(req->rcvid, -1, 0);
    return;
  }
  reply_status(req->rcvid, 0, 0);
}

static void
handle_pipe(const struct ipc_request_msg *req)
{
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < 2 * sizeof(int)){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *vp = find_or_alloc_proc(req->sender_pid);
  if(vp == 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int pid_slot = alloc_pipe_slot();
  if(pid_slot < 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int rf_idx = alloc_vfile();
  int wf_idx = (rf_idx >= 0) ? alloc_vfile() : -1;
  if(rf_idx < 0 || wf_idx < 0){
    if(rf_idx >= 0) vfiles[rf_idx].refcnt = 0;
    pipes[pid_slot].used = 0;
    reply_status(req->rcvid, -1, 0);
    return;
  }

  vfiles[rf_idx].type = VF_PIPE;
  vfiles[rf_idx].readable = 1;
  vfiles[rf_idx].writable = 0;
  vfiles[rf_idx].pipe_id = (short)pid_slot;

  vfiles[wf_idx].type = VF_PIPE;
  vfiles[wf_idx].readable = 0;
  vfiles[wf_idx].writable = 1;
  vfiles[wf_idx].pipe_id = (short)pid_slot;

  int fd0 = alloc_fd(vp, rf_idx);
  int fd1 = (fd0 >= 0) ? alloc_fd(vp, wf_idx) : -1;
  if(fd0 < 0 || fd1 < 0){
    if(fd0 >= 0) vp->ofile[fd0] = -1;
    vfile_close(rf_idx);
    vfile_close(wf_idx);
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int fds[2] = { fd0, fd1 };
  if(ipc_grant_write(req->rcvid, 0, 0, fds, sizeof(fds)) != EIPC_OK){
    vp->ofile[fd0] = -1;
    vp->ofile[fd1] = -1;
    vfile_close(rf_idx);
    vfile_close(wf_idx);
    reply_status(req->rcvid, -1, 0);
    return;
  }

  reply_status(req->rcvid, 0, 0);
}

static void
handle_hook_fork(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int ppid = (int)req->data[0];
  int cpid = (int)req->data[1];

  struct vfs_proc *child = find_or_alloc_proc(cpid);
  if(child == 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  struct vfs_proc *parent = find_proc(ppid);
  if(parent != 0){
    for(int fd = 0; fd < NOFILE; fd++){
      short vf_idx = parent->ofile[fd];
      child->ofile[fd] = vf_idx;
      if(vf_idx >= 0)
        vfiles[vf_idx].refcnt++;
    }
  } else {
    for(int fd = 0; fd < NOFILE; fd++)
      child->ofile[fd] = -1;
  }

  reply_status(req->rcvid, 0, 0);
}

static void
handle_hook_exit(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0){
    reply_status(req->rcvid, -1, 0);
    return;
  }

  int pid = (int)req->data[0];

  // Drop any parked waiter belonging to exiting pid.
  for(int i = 0; i < NPROC; i++){
    if(waiters[i].kind != WAIT_NONE && waiters[i].pid == pid)
      memset(&waiters[i], 0, sizeof(waiters[i]));
  }

  struct vfs_proc *vp = find_proc(pid);
  if(vp != 0){
    for(int fd = 0; fd < NOFILE; fd++){
      if(vp->ofile[fd] >= 0){
        int vf_idx = vp->ofile[fd];
        vp->ofile[fd] = -1;
        vfile_close(vf_idx);
      }
    }
    vp->used = 0;
    vp->pid = 0;
  }

  reply_status(req->rcvid, 0, 0);
}

int
main(int argc, char *argv[])
{
  if(argc < 4)
    exit(1);

  recv_cap = atoi(argv[1]);
  int hook_cap = atoi(argv[2]);
  console_cap = atoi(argv[3]);

  if(kfs_cmd(KFS_BIND, 0, 0, 0, 0) < 0)
    exit(1);
  if(proc_hook_register(hook_cap) < 0)
    exit(1);
  ipc_close(hook_cap);

  struct ipc_request_msg req;
  while(ipc_recv(recv_cap, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & VFS_NOTIFY_CONSOLE_RX)
        pump_console_waiters();
      continue;
    }

    switch(req.tag){
    case VFS_OP_PING:
      reply_status(req.rcvid, 0, 0);
      break;
    case VFS_OP_OPEN:
      handle_open(&req);
      break;
    case VFS_OP_READ:
      handle_read(&req);
      break;
    case VFS_OP_WRITE:
      handle_write(&req);
      break;
    case VFS_OP_CLOSE:
      handle_close(&req);
      break;
    case VFS_OP_DUP:
      handle_dup(&req);
      break;
    case VFS_OP_FSTAT:
      handle_fstat(&req);
      break;
    case VFS_OP_PIPE:
      handle_pipe(&req);
      break;
    case PROC_HOOK_FORK:
      handle_hook_fork(&req);
      break;
    case PROC_HOOK_EXIT:
      handle_hook_exit(&req);
      break;
    default:
      reply_status(req.rcvid, EIPC_INVAL, 0);
      break;
    }
  }

  proc_hook_unregister();
  exit(0);
}

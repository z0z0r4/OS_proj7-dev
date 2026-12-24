// SPDX-License-Identifier: BSD-2-Clause
//
// Single-threaded AsyncCall state machine for vfsd -> *fsd backend I/O,
// mount/umount, offline fsck, fstat, and kernel ELF streaming (EXEC_OP_READ).
//
// Keeps vfsd's main event loop non-blocking across slow storage backends and
// long-running operations (such as full-disk fsck or cold multi-block reads)
// while preserving exact POSIX shared-FD offset ordering, per-vnode write
// atomicity, mount lifecycle exclusion, and clean exit abort draining.
//

#include "user/srv/vfs_internal.h"

#define VFS_MAX_ASYNC    16
#define VFS_PENDING_MAX  64

enum vfs_async_kind {
  VFS_ASYNC_NONE = 0,
  VFS_ASYNC_READ,
  VFS_ASYNC_WRITE,
  VFS_ASYNC_GETDENTS,
  VFS_ASYNC_EXEC_READ,
  VFS_ASYNC_FSTAT,
  VFS_ASYNC_MOUNT,
  VFS_ASYNC_UMOUNT,
  VFS_ASYNC_FSCK,
};

struct vfs_async_req {
  enum vfs_async_kind kind;
  uint64              cookie;
  uint64              rcvid;
  int                 pid;
  int                 aborted;
  int                 vf_idx;
  struct vnode       *vp;
  struct mount       *mnt;
  enum fs_type        fstype;
  uint32              total;
  uint32              done;
  uint32              cur_chunk;
  uint                file_off;
  int                 retried_shrink;
};

static struct vfs_async_req    async_reqs[VFS_MAX_ASYNC];
static uchar                   async_bufs[VFS_MAX_ASYNC][STAGE_SZ];
static uint64                  async_seq;
static int                     async_active_cnt;
static int                     fsck_busy[FS_MAX];

static struct ipc_request_msg  pending_q[VFS_PENDING_MAX];
static uint                    pending_head;
static uint                    pending_cnt;

static int
vfs_file_inode_ok(const struct vfs_file *vf)
{
  return vf != 0 && vf->vp != 0 &&
         vp_is_live(vf->vp) &&
         vf->mnt_gen == vf->vp->mnt_gen;
}

int
vfs_async_active_count(void)
{
  return async_active_cnt;
}

int
vfs_async_fsck_busy(enum fs_type fstype)
{
  return (fstype > FS_NONE && fstype < FS_MAX) ? fsck_busy[fstype] : 0;
}

int
vfs_async_aborted_vf_refs(int vf_idx)
{
  int cnt = 0;
  for(int i = 0; i < VFS_MAX_ASYNC; i++){
    if(async_reqs[i].kind != VFS_ASYNC_NONE &&
       async_reqs[i].aborted &&
       async_reqs[i].vf_idx == vf_idx)
      cnt++;
  }
  return cnt;
}

static int
vfs_async_mount_has(const struct mount *mnt, int aborted)
{
  if(mnt == 0)
    return 0;
  for(int i = 0; i < VFS_MAX_ASYNC; i++){
    if(async_reqs[i].kind != VFS_ASYNC_NONE &&
       async_reqs[i].mnt == mnt &&
       (async_reqs[i].aborted != 0) == (aborted != 0))
      return 1;
  }
  return 0;
}

int
vfs_async_mount_busy_live(const struct mount *mnt)
{
  return vfs_async_mount_has(mnt, 0);
}

int
vfs_async_mount_has_aborted(const struct mount *mnt)
{
  return vfs_async_mount_has(mnt, 1);
}

int
vfs_async_park_req(const struct ipc_request_msg *req)
{
  if(pending_cnt >= VFS_PENDING_MAX)
    return -1;
  pending_q[(pending_head + pending_cnt) % VFS_PENDING_MAX] = *req;
  pending_cnt++;
  return 0;
}

static int
async_park_or_fail(const struct ipc_request_msg *req)
{
  return (vfs_async_park_req(req) == 0) ? VFS_DEFERRED : -1;
}

static struct vfs_async_req *
async_alloc(enum vfs_async_kind kind, int *slot_out)
{
  for(int i = 0; i < VFS_MAX_ASYNC; i++){
    if(async_reqs[i].kind == VFS_ASYNC_NONE){
      memset(&async_reqs[i], 0, sizeof(async_reqs[i]));
      async_reqs[i].kind = kind;
      async_reqs[i].vf_idx = -1;
      uint64 seq = ++async_seq;
      if(seq == 0)
        seq = ++async_seq;
      async_reqs[i].cookie = (seq << 8) | (uint64)(i & 0xff);
      async_active_cnt++;
      if(slot_out)
        *slot_out = i;
      return &async_reqs[i];
    }
  }
  return 0;
}

static void
async_release(struct vfs_async_req *r, int reply_needed, int status)
{
  if(r == 0 || r->kind == VFS_ASYNC_NONE)
    return;

  enum vfs_async_kind kind = r->kind;
  int aborted = r->aborted;
  uint64 rcvid = r->rcvid;
  int vf_idx = r->vf_idx;
  struct vnode *vp = r->vp;

  if(kind == VFS_ASYNC_READ || kind == VFS_ASYNC_WRITE || kind == VFS_ASYNC_GETDENTS){
    if(vf_idx >= 0 && vf_idx < NFILE)
      vfiles[vf_idx].io_busy = 0;
  }
  if(vp != 0){
    if(kind == VFS_ASYNC_WRITE && vp->write_busy > 0)
      vp->write_busy--;
    if(vp->io_inflight > 0)
      vp->io_inflight--;
  }

  memset(r, 0, sizeof(*r));
  r->vf_idx = -1;
  if(async_active_cnt > 0)
    async_active_cnt--;

  if(reply_needed && !aborted && rcvid != 0)
    vfs_reply_status(rcvid, status, 0);

  if(vp != 0)
    vput(vp);
  if(vf_idx >= 0)
    vfile_close(vf_idx);
}

static int
async_acall_simple(int cap, uint64 cookie, uint64 tag, uint64 d0)
{
  struct ipc_request_msg freq;
  memset(&freq, 0, sizeof(freq));
  freq.tag = tag;
  freq.data[0] = d0;
  return ipc_acall(cap, vfs_recv_cap, cookie, &freq, 0, 0);
}

static int
async_submit_chunk(struct vfs_async_req *r, int slot, int reload_write)
{
  uint32 chunk = r->total - r->done;
  if(chunk > STAGE_SZ)
    chunk = STAGE_SZ;
  if(r->kind == VFS_ASYNC_GETDENTS && chunk <= FS_DIRENT_HDR_SIZE)
    return -1;
  r->cur_chunk = chunk;

  if(r->kind == VFS_ASYNC_WRITE && reload_write){
    if(ipc_grant_read(r->rcvid, 0, async_bufs[slot], r->done, chunk) != EIPC_OK)
      return -1;
  }

  int cap = fs_cap_for(r->fstype);
  if(cap < 0 || !vp_is_live(r->vp))
    return -1;

  struct ipc_request_msg freq;
  struct ipc_grant g;
  memset(&freq, 0, sizeof(freq));
  if(r->kind == VFS_ASYNC_WRITE){
    freq.tag = FS_OP_WRITE;
    g.flags = IPC_GRANT_R;
  } else {
    freq.tag = (r->kind == VFS_ASYNC_GETDENTS) ? FS_OP_READDIR : FS_OP_READ;
    g.flags = IPC_GRANT_W;
  }
  freq.data[0] = r->vp->inum;
  freq.data[1] = (r->kind == VFS_ASYNC_EXEC_READ)
                 ? (uint64)r->file_off
                 : (uint64)vfiles[r->vf_idx].off;
  freq.data[2] = (uint64)chunk;
  g.va = (uint64)async_bufs[slot];
  g.len = chunk;

  int rc = ipc_acall(cap, vfs_recv_cap, r->cookie, &freq, &g, 1);
  if(rc == EIPC_DEAD)
    vfs_mark_mount_dead(r->mnt);
  return (rc == EIPC_OK) ? 0 : -1;
}

// ---- Async entry points invoked from vfsd.c handlers ----

static int
async_start_vfile_op(const struct ipc_request_msg *req, enum vfs_async_kind kind,
                     int vf_idx, uint32 n)
{
  struct vfs_file *vf = &vfiles[vf_idx];
  int busy = (vf->vp->write_busy > 0) ||
             (kind != VFS_ASYNC_FSTAT && vf->io_busy) ||
             (kind == VFS_ASYNC_WRITE && vf->vp->io_inflight > 0);
  if(busy)
    return async_park_or_fail(req);
  if(kind == VFS_ASYNC_GETDENTS && n <= FS_DIRENT_HDR_SIZE)
    return -1;

  int cap = fs_cap_for(vf->vp->mnt->fstype);
  if(cap < 0)
    return -1;

  int slot = -1;
  struct vfs_async_req *r = async_alloc(kind, &slot);
  if(r == 0)
    return async_park_or_fail(req);

  vf->refcnt++;
  if(kind != VFS_ASYNC_FSTAT)
    vf->io_busy = 1;
  r->rcvid = req->rcvid;
  r->pid = req->sender_pid;
  r->vf_idx = vf_idx;
  r->vp = vdup(vf->vp);
  r->vp->io_inflight++;
  if(kind == VFS_ASYNC_WRITE)
    r->vp->write_busy++;
  r->mnt = r->vp->mnt;
  r->fstype = r->vp->mnt->fstype;
  r->total = n;

  int ok;
  if(kind == VFS_ASYNC_FSTAT){
    int rc = async_acall_simple(cap, r->cookie, FS_OP_STAT, r->vp->inum);
    if(rc == EIPC_DEAD)
      vfs_mark_mount_dead(r->mnt);
    ok = (rc == EIPC_OK);
  } else {
    ok = (async_submit_chunk(r, slot, 1) == 0);
  }
  if(!ok){
    async_release(r, 0, -1);
    return -1;
  }
  return VFS_DEFERRED;
}

int
vfs_async_start_read(const struct ipc_request_msg *req, int vf_idx, uint32 n)
{
  return async_start_vfile_op(req, VFS_ASYNC_READ, vf_idx, n);
}

int
vfs_async_start_write(const struct ipc_request_msg *req, int vf_idx, uint32 n)
{
  return async_start_vfile_op(req, VFS_ASYNC_WRITE, vf_idx, n);
}

int
vfs_async_start_getdents(const struct ipc_request_msg *req, int vf_idx, uint32 n)
{
  return async_start_vfile_op(req, VFS_ASYNC_GETDENTS, vf_idx, n);
}

int
vfs_async_start_fstat(const struct ipc_request_msg *req, int vf_idx)
{
  return async_start_vfile_op(req, VFS_ASYNC_FSTAT, vf_idx, 0);
}

int
vfs_async_start_exec_read(const struct ipc_request_msg *req,
                          struct vnode *vp, uint off, uint32 n)
{
  if(!vp_is_live(vp))
    return -1;
  if(vp->write_busy > 0)
    return async_park_or_fail(req);

  int slot = -1;
  struct vfs_async_req *r = async_alloc(VFS_ASYNC_EXEC_READ, &slot);
  if(r == 0)
    return async_park_or_fail(req);

  r->rcvid = req->rcvid;
  r->vp = vdup(vp);
  r->vp->io_inflight++;
  r->mnt = r->vp->mnt;
  r->fstype = r->vp->mnt->fstype;
  r->file_off = off;
  r->total = n;

  if(async_submit_chunk(r, slot, 0) < 0){
    async_release(r, 0, -1);
    return -1;
  }
  return VFS_DEFERRED;
}

int
vfs_async_start_mount(const struct ipc_request_msg *req,
                      char *fstype_str, char *path, int dev)
{
  int slot = -1;
  struct vfs_async_req *r = async_alloc(VFS_ASYNC_MOUNT, &slot);
  if(r == 0)
    return async_park_or_fail(req);

  struct mount *mnt = 0;
  if(vfs_mount_begin(req->sender_pid, fstype_str, path, dev, &mnt) < 0){
    async_release(r, 0, -1);
    return -1;
  }

  int cap = fs_cap_for(mnt->fstype);
  r->rcvid = req->rcvid;
  r->pid = req->sender_pid;
  r->mnt = mnt;
  r->fstype = mnt->fstype;

  if(cap < 0 || async_acall_simple(cap, r->cookie, FS_OP_MOUNT, (uint64)mnt->dev) != EIPC_OK){
    vfs_mount_abort(mnt);
    async_release(r, 0, -1);
    return -1;
  }
  return VFS_DEFERRED;
}

int
vfs_async_start_umount(const struct ipc_request_msg *req, char *path)
{
  struct mount *mnt = 0;
  int prc = vfs_umount_prepare(req->sender_pid, path, &mnt);
  if(prc == 1)
    return 0; // dead mount already detached synchronously
  if(prc == -2)
    return async_park_or_fail(req);
  if(prc < 0 || mnt == 0)
    return -1;

  int cap = fs_cap_for(mnt->fstype);
  if(cap < 0)
    return -1;

  int slot = -1;
  struct vfs_async_req *r = async_alloc(VFS_ASYNC_UMOUNT, &slot);
  if(r == 0)
    return async_park_or_fail(req);

  vfs_umount_detach(mnt);
  r->rcvid = req->rcvid;
  r->pid = req->sender_pid;
  r->mnt = mnt;
  r->fstype = mnt->fstype;

  int rc = async_acall_simple(cap, r->cookie, FS_OP_UNMOUNT, 0);
  if(rc != EIPC_OK){
    memset(mnt, 0, sizeof(*mnt));
    async_release(r, 0, -1);
    return (rc == EIPC_DEAD) ? 0 : -1;
  }
  return VFS_DEFERRED;
}

int
vfs_async_start_fsck(const struct ipc_request_msg *req,
                     char *fstype_str, int dev)
{
  enum fs_type type = FS_NONE;
  if(vfs_fsck_validate(fstype_str, dev, &type) < 0 || fsck_busy[type])
    return -1;

  int cap = fs_cap_for(type);
  if(cap < 0)
    return -1;

  int slot = -1;
  struct vfs_async_req *r = async_alloc(VFS_ASYNC_FSCK, &slot);
  if(r == 0)
    return async_park_or_fail(req);

  fsck_busy[type] = 1;
  r->rcvid = req->rcvid;
  r->pid = req->sender_pid;
  r->fstype = type;

  if(async_acall_simple(cap, r->cookie, FS_OP_FSCK, (uint64)(uint)dev) != EIPC_OK){
    fsck_busy[type] = 0;
    async_release(r, 0, -1);
    return -1;
  }
  return VFS_DEFERRED;
}

// ---- Completion handlers ----

// Common IPC / mount-death / abort check for vnode I/O completions.
// Returns 0 to continue processing done->reply, or -1 if already finalized.
static int
async_check_io_reply(struct vfs_async_req *r, const struct ipc_async_done *done,
                     int partial_ok, int abort_early)
{
  if(done->ipc_ret == EIPC_DEAD ||
     (done->ipc_ret == EIPC_OK && done->reply.status == FS_ERR_UNMOUNTED))
    vfs_mark_mount_dead(r->mnt);

  if(r->aborted && abort_early){
    async_release(r, 0, -1);
    return -1;
  }
  if(done->ipc_ret != EIPC_OK || done->reply.status == FS_ERR_UNMOUNTED){
    async_release(r, 1, (partial_ok && r->done > 0) ? (int)r->done : -1);
    return -1;
  }
  return 0;
}

static void
on_read_done(struct vfs_async_req *r, int slot, const struct ipc_async_done *done)
{
  if(async_check_io_reply(r, done, 1, 1) < 0)
    return;

  int is_dir = (r->kind == VFS_ASYNC_GETDENTS);
  if(!is_dir && done->reply.status == FS_ERR_NOSPC &&
     !r->retried_shrink && d_shrink_mount(r->mnt, 1) > 0){
    r->retried_shrink = 1;
    if(async_submit_chunk(r, slot, 0) == 0)
      return;
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }

  int got = done->reply.status;
  if(r->kind == VFS_ASYNC_EXEC_READ){
    int ok = (got >= 0 && (uint32)got <= r->cur_chunk && vp_is_live(r->vp)) &&
             (got == 0 || ipc_grant_write(r->rcvid, 0, 0, async_bufs[slot], (uint32)got) == EIPC_OK);
    async_release(r, 1, ok ? got : -1);
    return;
  }

  struct vfs_file *vf = &vfiles[r->vf_idx];
  if(got < 0 || (uint32)got > r->cur_chunk || !vfs_file_inode_ok(vf)){
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }
  if(got == 0){
    if(is_dir)
      vf->off = (uint)done->reply.data[0];
    async_release(r, 1, (int)r->done);
    return;
  }
  if(ipc_grant_write(r->rcvid, 0, r->done, async_bufs[slot], (uint32)got) != EIPC_OK){
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }

  vf->off = is_dir ? (uint)done->reply.data[0] : (vf->off + (uint)got);
  r->done += (uint32)got;
  r->retried_shrink = 0;

  if(r->done >= r->total || (!is_dir && (uint32)got < r->cur_chunk)){
    async_release(r, 1, (int)r->done);
    return;
  }
  if(async_submit_chunk(r, slot, 0) < 0)
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
}

static void
on_write_done(struct vfs_async_req *r, int slot, const struct ipc_async_done *done)
{
  if(async_check_io_reply(r, done, 1, 0) < 0)
    return;

  if(!r->aborted && done->reply.status == FS_ERR_NOSPC &&
     !r->retried_shrink && d_shrink_mount(r->mnt, 1) > 0){
    r->retried_shrink = 1;
    if(async_submit_chunk(r, slot, 0) == 0)
      return;
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }

  struct vfs_file *vf = &vfiles[r->vf_idx];
  int w = done->reply.status;
  if(w < 0 || (uint32)w > r->cur_chunk){
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }
  if(w > 0){
    vf->off += (uint)w;
    r->done += (uint32)w;
  }
  r->retried_shrink = 0;

  if(r->aborted){
    async_release(r, 0, -1);
    return;
  }
  if((uint32)w < r->cur_chunk){
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
    return;
  }
  if(r->done >= r->total){
    async_release(r, 1, (int)r->done);
    return;
  }
  if(!vfs_file_inode_ok(vf) || async_submit_chunk(r, slot, 1) < 0)
    async_release(r, 1, (r->done > 0) ? (int)r->done : -1);
}

static void
on_fstat_done(struct vfs_async_req *r, const struct ipc_async_done *done)
{
  if(async_check_io_reply(r, done, 0, 1) < 0)
    return;

  struct vfs_file *vf = &vfiles[r->vf_idx];
  if(done->reply.status != 0 || !vfs_file_inode_ok(vf)){
    async_release(r, 1, -1);
    return;
  }

  struct stat st;
  memset(&st, 0, sizeof(st));
  st.dev = r->vp->dev;
  st.ino = r->vp->inum;
  st.type = (short)done->reply.data[0];
  st.nlink = (short)done->reply.data[1];
  st.size = done->reply.data[2];
  int rc = (ipc_grant_write(r->rcvid, 0, 0, &st, sizeof(st)) == EIPC_OK) ? 0 : -1;
  async_release(r, 1, rc);
}

void
vfs_async_pump_completions(void)
{
  struct ipc_async_done done[VFS_MAX_ASYNC];
  int n;
  while((n = ipc_areap(vfs_recv_cap, done, VFS_MAX_ASYNC)) > 0){
    for(int i = 0; i < n; i++){
      uint slot = (uint)(done[i].cookie & 0xffULL);
      if(slot >= VFS_MAX_ASYNC)
        continue;
      struct vfs_async_req *r = &async_reqs[slot];
      if(r->kind == VFS_ASYNC_NONE || r->cookie != done[i].cookie)
        continue;

      switch(r->kind){
      case VFS_ASYNC_READ:
      case VFS_ASYNC_EXEC_READ:
      case VFS_ASYNC_GETDENTS:
        on_read_done(r, (int)slot, &done[i]);
        break;
      case VFS_ASYNC_WRITE:
        on_write_done(r, (int)slot, &done[i]);
        break;
      case VFS_ASYNC_FSTAT:
        on_fstat_done(r, &done[i]);
        break;
      case VFS_ASYNC_MOUNT: {
        int rc = vfs_mount_finish(r->mnt, done[i].ipc_ret, &done[i].reply, r->aborted);
        async_release(r, 1, rc);
        break;
      }
      case VFS_ASYNC_UMOUNT: {
        int ok = (done[i].ipc_ret == EIPC_DEAD) ||
                 (done[i].ipc_ret == EIPC_OK &&
                  (done[i].reply.status == 0 || done[i].reply.status == FS_ERR_UNMOUNTED));
        memset(r->mnt, 0, sizeof(*r->mnt));
        async_release(r, 1, ok ? 0 : -1);
        break;
      }
      case VFS_ASYNC_FSCK: {
        if(r->fstype > FS_NONE && r->fstype < FS_MAX)
          fsck_busy[r->fstype] = 0;
        int st = (done[i].ipc_ret == EIPC_OK && done[i].reply.status >= 0)
                 ? done[i].reply.status : -1;
        async_release(r, 1, st);
        break;
      }
      default:
        break;
      }
    }
  }
}

void
vfs_async_pump_pending(void)
{
  uint budget = pending_cnt;
  while(budget > 0 && pending_cnt > 0){
    budget--;
    struct ipc_request_msg saved = pending_q[pending_head];
    pending_head = (pending_head + 1) % VFS_PENDING_MAX;
    pending_cnt--;
    vfs_dispatch_request(&saved);
  }
}

void
vfs_async_on_proc_exit(int pid)
{
  if(pid <= 0)
    return;

  uint n = pending_cnt;
  for(uint i = 0; i < n; i++){
    struct ipc_request_msg saved = pending_q[pending_head];
    pending_head = (pending_head + 1) % VFS_PENDING_MAX;
    pending_cnt--;
    if(saved.sender_pid != pid)
      (void)vfs_async_park_req(&saved);
  }

  for(int i = 0; i < VFS_MAX_ASYNC; i++){
    if(async_reqs[i].kind != VFS_ASYNC_NONE && async_reqs[i].pid == pid)
      async_reqs[i].aborted = 1;
  }
}

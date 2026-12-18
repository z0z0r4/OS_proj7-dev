// SPDX-License-Identifier: BSD-2-Clause
//
// Centralized user-space Virtual File System daemon (vfsd):
// IPC event loop, VFS syscall request handlers, and kernel ELF loader service.
//

#include "user/vfs_internal.h"
#include "include/fs.h" // Confined strictly to legacy read(dirfd) struct dirent shim

int                vfs_recv_cap;
int                vfs_console_cap;
int                vfs_fs_caps[FS_MAX];
struct ipc_loop    vfs_srv_loop;
uchar              vfs_stage[STAGE_SZ];
struct exec_handle exec_slots[NEXEC_SLOT];

static uint64        exec_gen_seq;
static struct dirent legacy_dirent_stage[64];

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
extract_path_grant(const struct ipc_request_msg *req, int gslot,
                   char *dst, uint32 cap_len)
{
  if((req->grant_flags[gslot] & IPC_GRANT_R) == 0 || req->grant_len[gslot] == 0)
    return -1;
  uint32 lim = req->grant_len[gslot] < cap_len ? req->grant_len[gslot] : cap_len;
  return read_grant_cstr_slot(req->rcvid, gslot, dst, lim);
}

// ---- VFS request handlers ----

static int
vfile_inode_ok(struct vfs_file *vf)
{
  if(vf == 0 || vf->vp == 0)
    return 0;
  if(vf->mnt_gen != vf->vp->mnt_gen){
    if(vf->vp == mtable[0].root && vf->off == 0 && vp_is_live(vf->vp))
      vf->mnt_gen = vf->vp->mnt_gen;
    else
      return 0;
  }
  return 1;
}

static int
handle_open(const struct ipc_request_msg *req)
{
  int pid = req->sender_pid;
  int omode = (int)req->data[0];

  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vfs_proc *vp = find_or_alloc_proc(pid);
  if(vp == 0)
    return -1;

  int vf_idx = alloc_vfile();
  if(vf_idx < 0)
    return -1;

  int fd = alloc_fd(vp, vf_idx);
  if(fd < 0){
    vfiles[vf_idx].refcnt = 0;
    return -1;
  }

  struct vnode *vn = 0;
  int eagain = 0;
  if(omode & O_CREATE){
    vn = vfs_create_path_ext(pid, path, T_FILE, 0, 0, 1, 1, &eagain);
  } else {
    char lname[MAXPATH];
    vn = namex_ext(pid, path, 0, lname, 1, &eagain);
    if(vn != 0 && vn->type == T_DIR && omode != O_RDONLY){
      vput(vn);
      vn = 0;
    }
  }

  if(vn == 0){
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    return eagain ? VFS_EAGAIN : -1;
  }

  if(vn->type == T_DEVICE &&
     (vn->major < 0 || vn->major >= NDEV || vn->major != CONSOLE)){
    vput(vn);
    vp->ofile[fd] = -1;
    vfiles[vf_idx].refcnt = 0;
    return -1;
  }

  if((omode & O_TRUNC) && vn->type == T_FILE){
    if(fs_trunc(vn) < 0){
      vput(vn);
      vp->ofile[fd] = -1;
      vfiles[vf_idx].refcnt = 0;
      return -1;
    }
  }

  struct vfs_file *vf = &vfiles[vf_idx];
  vf->type = (vn->type == T_DEVICE) ? VF_CONSOLE : VF_INODE;
  vf->vp = vn;
  vf->mnt_gen = vn->mnt_gen;
  vf->off = 0;
  vf->readable = !(omode & O_WRONLY);
  vf->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  return fd;
}

// Legacy compatibility shim confined strictly to vfsd: adapts backend-neutral
// struct fs_dirent records from FS_OP_READDIR into 16-byte xv6 struct dirent
// entries for legacy callers (such as inherited usertests) calling read(dirfd).
static int
vfs_read_legacy_dirents(struct vfs_file *vf, uint64 rcvid, uint32 n)
{
  uint32 max_total = n / (uint32)sizeof(struct dirent);
  if(max_total == 0)
    return 0;

  uint32 emitted_total = 0;
  uint32 bytes_written = 0;
  const uint32 stage_cap = (uint32)(sizeof(legacy_dirent_stage) / sizeof(legacy_dirent_stage[0]));

  while(emitted_total < max_total){
    uint32 want = max_total - emitted_total;
    if(want > stage_cap)
      want = stage_cap;

    uint next_off = vf->off;
    int r = fs_readdir(vf->vp, vfs_stage, &next_off, STAGE_SZ, want);
    if(r < 0 || !vfile_inode_ok(vf))
      return (bytes_written > 0) ? (int)bytes_written : -1;
    if(r == 0){
      vf->off = next_off;
      break;
    }

    uint32 pos = 0;
    uint32 cnt = 0;
    while(pos + FS_DIRENT_HDR_SIZE <= (uint32)r && cnt < want){
      const struct fs_dirent *fde = (const struct fs_dirent *)(vfs_stage + pos);
      if(fde->reclen < FS_DIRENT_HDR_SIZE || pos + fde->reclen > (uint32)r)
        break;
      struct dirent *lde = &legacy_dirent_stage[cnt++];
      memset(lde, 0, sizeof(*lde));
      lde->inum = (ushort)fde->ino;
      if(lde->inum == 0)
        lde->inum = 1;
      uint32 copy_len = fde->namelen < DIRSIZ ? fde->namelen : DIRSIZ;
      if(FS_DIRENT_HDR_SIZE + copy_len > fde->reclen)
        copy_len = fde->reclen - FS_DIRENT_HDR_SIZE;
      memmove(lde->name, fde->name, copy_len);
      pos += fde->reclen;
    }
    if(cnt == 0)
      break;

    uint32 out_bytes = cnt * (uint32)sizeof(struct dirent);
    if(ipc_grant_write(rcvid, 0, bytes_written, legacy_dirent_stage, out_bytes) != EIPC_OK)
      return (bytes_written > 0) ? (int)bytes_written : -1;
    vf->off = next_off;
    emitted_total += cnt;
    bytes_written += out_bytes;
  }
  return (int)bytes_written;
}

static int
handle_getdents(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->readable || vf->type != VF_INODE || vf->vp == 0 || vf->vp->type != T_DIR)
    return -1;
  if(!vfile_inode_ok(vf))
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  uint32 total = 0;
  while(total < (uint32)n){
    uint32 chunk = (uint32)n - total;
    if(chunk > STAGE_SZ)
      chunk = STAGE_SZ;
    if(chunk <= FS_DIRENT_HDR_SIZE)
      break;

    uint next_off = vf->off;
    int r = fs_readdir(vf->vp, vfs_stage, &next_off, chunk, 0);
    if(r < 0 || !vfile_inode_ok(vf))
      return (total > 0) ? (int)total : -1;
    if(r == 0){
      vf->off = next_off;
      break;
    }

    if(ipc_grant_write(req->rcvid, 0, total, vfs_stage, (uint32)r) != EIPC_OK)
      return (total > 0) ? (int)total : -1;
    vf->off = next_off;
    total += (uint32)r;
  }
  return (int)total;
}

static int
handle_read(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->readable)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  if(vf->type == VF_PIPE){
    struct vfs_pipe *pi = &pipes[vf->pipe_id];
    if(oldest_waiter(WAIT_PIPE_READ, vf->pipe_id) == 0 &&
       pipe_step_read(pi, req->rcvid, (uint32)n)){
      pump_pipe(vf->pipe_id);
      return VFS_DEFERRED;
    }
    if(park_waiter(WAIT_PIPE_READ, req->sender_pid, vf->pipe_id,
                   req->rcvid, (uint32)n, 0) < 0)
      return -1;
    pump_pipe(vf->pipe_id);
    return VFS_DEFERRED;
  }

  if(vf->type == VF_CONSOLE){
    if(!has_console_waiters() && console_step_read(req->rcvid, (uint32)n))
      return VFS_DEFERRED;
    if(park_waiter(WAIT_CONSOLE_READ, req->sender_pid, -1,
                   req->rcvid, (uint32)n, 0) < 0)
      return -1;
    return VFS_DEFERRED;
  }

  if(vf->type == VF_INODE && vf->vp != 0){
    if(!vfile_inode_ok(vf))
      return -1;
    if(vf->vp->type == T_DIR)
      return vfs_read_legacy_dirents(vf, req->rcvid, (uint32)n);

    uint32 total = 0;
    while(total < (uint32)n){
      uint32 chunk = (uint32)n - total;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;

      int r = fs_read(vf->vp, vfs_stage, vf->off, chunk);
      if(r < 0 || !vfile_inode_ok(vf))
        return (total > 0) ? (int)total : -1;
      if(r == 0)
        break;

      if(ipc_grant_write(req->rcvid, 0, total, vfs_stage, (uint32)r) != EIPC_OK)
        return (total > 0) ? (int)total : -1;
      vf->off += (uint)r;
      total += (uint32)r;
      if((uint32)r < chunk)
        break;
    }
    return (int)total;
  }

  return -1;
}

static int
handle_write(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  int n = (int)req->data[1];
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if(!vf->writable)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  if(vf->type == VF_PIPE){
    int pid_slot = vf->pipe_id;
    struct vfs_pipe *pi = &pipes[pid_slot];
    uint32 off = 0;
    if(oldest_waiter(WAIT_PIPE_WRITE, pid_slot) == 0){
      for(;;){
        if(pipe_step_write(pi, req->rcvid, (uint32)n, &off)){
          pump_pipe(pid_slot);
          return VFS_DEFERRED;
        }
        uint32 used_before = pi->nwrite - pi->nread;
        int ropen_before = pi->readopen;
        pump_pipe(pid_slot);
        if((pi->nwrite - pi->nread) >= used_before &&
           pi->readopen == ropen_before)
          break;
      }
    }
    if(park_waiter(WAIT_PIPE_WRITE, req->sender_pid, pid_slot,
                   req->rcvid, (uint32)n, off) < 0)
      return (off > 0) ? (int)off : -1;
    pump_pipe(pid_slot);
    return VFS_DEFERRED;
  }

  if(vf->type == VF_CONSOLE){
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, vfs_stage, done, chunk) != EIPC_OK)
        return (done > 0) ? (int)done : -1;

      struct ipc_request_msg creq;
      struct ipc_reply_msg cresp;
      struct ipc_grant cgrant;
      memset(&creq, 0, sizeof(creq));
      memset(&cresp, 0, sizeof(cresp));
      creq.tag = CONSOLE_OP_WRITE;
      cgrant.va = (uint64)vfs_stage;
      cgrant.len = chunk;
      cgrant.flags = IPC_GRANT_R;

      if(ipc_call_grant(vfs_console_cap, &creq, &cresp, &cgrant, 1) != EIPC_OK ||
         cresp.status < 0)
        return (done > 0) ? (int)done : -1;
      done += (uint32)cresp.status;
      if((uint32)cresp.status < chunk)
        break;
    }
    return (int)done;
  }

  if(vf->type == VF_INODE && vf->vp != 0){
    if(!vfile_inode_ok(vf))
      return -1;
    uint32 done = 0;
    while(done < (uint32)n){
      uint32 chunk = (uint32)n - done;
      if(chunk > STAGE_SZ)
        chunk = STAGE_SZ;
      if(ipc_grant_read(req->rcvid, 0, vfs_stage, done, chunk) != EIPC_OK)
        return (done > 0) ? (int)done : -1;
      int w = fs_write(vf->vp, vfs_stage, vf->off, chunk);
      if(w > 0){
        vf->off += (uint)w;
        done += (uint32)w;
      }
      if(w != (int)chunk)
        return (done > 0) ? (int)done : -1;
    }
    return (int)done;
  }

  return -1;
}

static int
handle_close(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  int vf_idx = vp->ofile[fd];
  vp->ofile[fd] = -1;
  vfile_close(vf_idx);
  return 0;
}

static int
handle_dup(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  int vf_idx = vp->ofile[fd];
  int new_fd = alloc_fd(vp, vf_idx);
  if(new_fd < 0)
    return -1;

  vfiles[vf_idx].refcnt++;
  return new_fd;
}

static int
handle_stat(const struct ipc_request_msg *req)
{
  if((req->grant_flags[1] & IPC_GRANT_W) == 0 ||
     req->grant_len[1] < sizeof(struct stat))
    return -1;

  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  char lname[MAXPATH];
  int eagain = 0;
  struct vnode *vn = namex_ext(req->sender_pid, path, 0, lname, 1, &eagain);
  if(vn == 0)
    return eagain ? VFS_EAGAIN : -1;

  struct stat st;
  int rc = fs_stat(vn, &st);
  vput(vn);
  if(rc < 0)
    return -1;

  if(ipc_grant_write(req->rcvid, 1, 0, &st, sizeof(st)) != EIPC_OK)
    return -1;
  return 0;
}

static int
handle_fstat(const struct ipc_request_msg *req)
{
  int fd = (int)req->data[0];
  if(fd < 0 || fd >= NOFILE)
    return -1;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < sizeof(struct stat))
    return -1;

  struct vfs_proc *vp = find_proc(req->sender_pid);
  if(vp == 0 || vp->ofile[fd] < 0)
    return -1;

  struct vfs_file *vf = &vfiles[vp->ofile[fd]];
  if((vf->type != VF_INODE && vf->type != VF_CONSOLE) || vf->vp == 0)
    return -1;
  if(vf->type == VF_INODE && !vfile_inode_ok(vf))
    return -1;

  struct stat st;
  if(fs_stat(vf->vp, &st) < 0){
    if(vf->type != VF_CONSOLE || vp_is_live(vf->vp))
      return -1;
    if(vf->vp->mnt == &mtable[0]){
      struct vnode *r = vfs_root();
      if(r != 0)
        vput(r);
    }
    memset(&st, 0, sizeof(st));
    st.dev = vf->vp->dev;
    st.ino = vf->vp->inum;
    st.type = T_DEVICE;
    st.nlink = 1;
    st.size = 0;
  } else if(vf->type == VF_INODE && !vfile_inode_ok(vf)){
    return -1;
  }
  if(ipc_grant_write(req->rcvid, 0, 0, &st, sizeof(st)) != EIPC_OK)
    return -1;
  return 0;
}

static int
handle_pipe(const struct ipc_request_msg *req)
{
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 ||
     req->grant_len[0] < 2 * sizeof(int))
    return -1;

  struct vfs_proc *vp = find_or_alloc_proc(req->sender_pid);
  if(vp == 0)
    return -1;

  int pid_slot = alloc_pipe_slot();
  if(pid_slot < 0)
    return -1;

  int rf_idx = alloc_vfile();
  int wf_idx = (rf_idx >= 0) ? alloc_vfile() : -1;
  if(rf_idx < 0 || wf_idx < 0){
    if(rf_idx >= 0) vfiles[rf_idx].refcnt = 0;
    pipes[pid_slot].used = 0;
    return -1;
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
    return -1;
  }

  int fds[2] = { fd0, fd1 };
  if(ipc_grant_write(req->rcvid, 0, 0, fds, sizeof(fds)) != EIPC_OK){
    vp->ofile[fd0] = -1;
    vp->ofile[fd1] = -1;
    vfile_close(rf_idx);
    vfile_close(wf_idx);
    return -1;
  }

  return 0;
}

static int
handle_chdir(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vfs_proc *pr = find_or_alloc_proc(req->sender_pid);
  if(pr == 0)
    return -1;

  struct vnode *vn = vfs_namei(req->sender_pid, path);
  if(vn == 0)
    return -1;
  if(vn->type != T_DIR){
    vput(vn);
    return -1;
  }

  if(pr->cwd != 0)
    vput(pr->cwd);
  pr->cwd = vn;
  return 0;
}

static int
handle_mkdir(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  struct vnode *vn = vfs_create_path(req->sender_pid, path, T_DIR, 0, 0, 0);
  if(vn == 0)
    return -1;
  vput(vn);
  return 0;
}

static int
handle_mknod(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  short major = (short)req->data[0];
  short minor = (short)req->data[1];
  struct vnode *vn = vfs_create_path(req->sender_pid, path, T_DEVICE, major, minor, 0);
  if(vn == 0)
    return -1;
  vput(vn);
  return 0;
}

static int
handle_unlink(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;
  return vfs_unlink_path(req->sender_pid, path);
}

static int
handle_link(const struct ipc_request_msg *req)
{
  char oldpath[MAXPATH], newpath[MAXPATH];
  if(extract_path_grant(req, 0, oldpath, MAXPATH) < 0 ||
     extract_path_grant(req, 1, newpath, MAXPATH) < 0)
    return -1;
  return vfs_link_path(req->sender_pid, oldpath, newpath);
}

static int
handle_mount(const struct ipc_request_msg *req)
{
  char fstype[VFS_MAX_FSTYPE], path[MAXPATH];
  if(extract_path_grant(req, 0, fstype, sizeof(fstype)) < 0 ||
     extract_path_grant(req, 1, path, MAXPATH) < 0)
    return -1;
  return vfs_do_mount(req->sender_pid, fstype, path, (int)req->data[0]);
}

static int
handle_umount(const struct ipc_request_msg *req)
{
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;
  return vfs_do_umount(req->sender_pid, path);
}

// ---- Kernel-only ELF loader handlers (sender_pid == 0 strictly enforced) ----

static int
handle_exec_open(const struct ipc_request_msg *req, uint64 *d0_out)
{
  if(req->sender_pid != 0)
    return -1;

  int pid = (int)req->data[0];
  char path[MAXPATH];
  if(extract_path_grant(req, 0, path, MAXPATH) < 0)
    return -1;

  int slot = -1;
  for(int i = 0; i < NEXEC_SLOT; i++){
    if(!exec_slots[i].used){
      slot = i;
      break;
    }
  }
  if(slot < 0)
    return -1;

  struct vnode *vn = vfs_namei(pid, path);
  if(vn == 0 || vn->type != T_FILE){
    if(vn != 0)
      vput(vn);
    return -1;
  }

  uint64 gen = ++exec_gen_seq;
  exec_slots[slot].used = 1;
  exec_slots[slot].gen = gen;
  exec_slots[slot].vp = vn;
  *d0_out = gen;
  return slot;
}

static int
handle_exec_read(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int slot = (int)req->data[0];
  uint64 gen = req->data[1];
  uint64 off = req->data[2];
  uint64 n = req->data[3];

  if(slot < 0 || slot >= NEXEC_SLOT ||
     !exec_slots[slot].used || exec_slots[slot].gen != gen ||
     off > 0xffffffffULL || n > STAGE_SZ || off + n < off)
    return -1;
  if(n == 0)
    return 0;
  if((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < (uint32)n)
    return -1;

  int r = fs_read(exec_slots[slot].vp, vfs_stage, (uint)off, (uint)n);
  if(r < 0)
    return -1;
  if(r > 0 && ipc_grant_write(req->rcvid, 0, 0, vfs_stage, (uint32)r) != EIPC_OK)
    return -1;
  return r;
}

static int
handle_exec_close(const struct ipc_request_msg *req)
{
  if(req->sender_pid != 0)
    return -1;

  int slot = (int)req->data[0];
  uint64 gen = req->data[1];
  if(slot < 0 || slot >= NEXEC_SLOT ||
     !exec_slots[slot].used || exec_slots[slot].gen != gen)
    return -1;

  struct vnode *vn = exec_slots[slot].vp;
  memset(&exec_slots[slot], 0, sizeof(exec_slots[slot]));
  if(vn != 0)
    vput(vn);
  return 0;
}

int
main(int argc, char *argv[])
{
  if(argc < 6)
    exit(1);

  vfs_recv_cap = atoi(argv[1]);
  vfs_console_cap = atoi(argv[2]);
  vfs_fs_caps[FS_NONE] = -1;
  vfs_fs_caps[FS_XV6] = atoi(argv[3]);
  vfs_fs_caps[FS_EXT2] = atoi(argv[4]);
  vfs_fs_caps[FS_FAT32] = atoi(argv[5]);

  // Mount root xv6fs volume (triggers WAL replay and orphan reclamation in xv6fsd)
  // and seed PID 1 (init) working directory at "/".
  if(vfs_mount_root() < 0)
    exit(1);
  if(find_or_alloc_proc(1) == 0)
    exit(1);

  if(proc_hook_register(vfs_recv_cap) < 0)
    exit(1);
  if(exec_bind(vfs_recv_cap) < 0)
    exit(1);

  ipc_loop_init(&vfs_srv_loop, vfs_recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&vfs_srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & VFS_NOTIFY_CONSOLE_RX)
        pump_console_waiters();
      continue;
    }

    int status;
    uint64 d0 = 0;
    switch(req.tag){
    case VFS_OP_PING:
      status = 0;
      break;
    case VFS_OP_OPEN:
      status = handle_open(&req);
      break;
    case VFS_OP_READ:
      status = handle_read(&req);
      break;
    case VFS_OP_WRITE:
      status = handle_write(&req);
      break;
    case VFS_OP_CLOSE:
      status = handle_close(&req);
      break;
    case VFS_OP_DUP:
      status = handle_dup(&req);
      break;
    case VFS_OP_FSTAT:
      status = handle_fstat(&req);
      break;
    case VFS_OP_PIPE:
      status = handle_pipe(&req);
      break;
    case VFS_OP_CHDIR:
      status = handle_chdir(&req);
      break;
    case VFS_OP_MKDIR:
      status = handle_mkdir(&req);
      break;
    case VFS_OP_MKNOD:
      status = handle_mknod(&req);
      break;
    case VFS_OP_UNLINK:
      status = handle_unlink(&req);
      break;
    case VFS_OP_LINK:
      status = handle_link(&req);
      break;
    case VFS_OP_MOUNT:
      status = handle_mount(&req);
      break;
    case VFS_OP_UMOUNT:
      status = handle_umount(&req);
      break;
    case VFS_OP_GETDENTS:
      status = handle_getdents(&req);
      break;
    case VFS_OP_STAT:
      status = handle_stat(&req);
      break;
    case EXEC_OP_OPEN:
      status = handle_exec_open(&req, &d0);
      break;
    case EXEC_OP_READ:
      status = handle_exec_read(&req);
      break;
    case EXEC_OP_CLOSE:
      status = handle_exec_close(&req);
      break;
    case PROC_HOOK_FORK:
      status = handle_hook_fork(&req);
      break;
    case PROC_HOOK_EXIT:
      status = handle_hook_exit(&req);
      break;
    default:
      status = EIPC_INVAL;
      break;
    }
    if(status != VFS_DEFERRED)
      vfs_reply_status(req.rcvid, status, d0);
  }

  proc_hook_unregister();
  exit(0);
}

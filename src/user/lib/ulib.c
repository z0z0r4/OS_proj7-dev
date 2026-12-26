#include "kernel/include/types.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "kernel/include/riscv.h"
#include "kernel/include/vm.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "kernel/include/ipc.h"
#include "abi/pm_abi.h"
#include "abi/vfs_abi.h"
#include "user/lib/user.h"

_Static_assert(PM_CAP_NAME_MAX == NCAPNAME, "PM_CAP_NAME_MAX must match NCAPNAME");

// Process environment vector initialized by start() from kernel envp.
char **environ;

// Cached fd 0 classification for gets(): 0 = unknown, 1 = non-device, 2 = T_DEVICE.
// Invalidated whenever ulib mutates fd 0 via open/close/dup/pipe.
static int stdin_kind;

// Per-image cached capability slots for CAP_NAME_VFSD and CAP_NAME_PROCD (-1 = unresolved).
static int cached_vfs_cap = -1;
static int cached_procd_cap = -1;

int
vfs_cap(void)
{
  int c = cached_vfs_cap;
  if(c >= 0)
    return c;
  c = ipc_cap_find(CAP_NAME_VFSD);
  if(c >= 0)
    cached_vfs_cap = c;
  return c;
}

int
procd_cap(void)
{
  int c = cached_procd_cap;
  if(c >= 0)
    return c;
  c = ipc_cap_find(CAP_NAME_PROCD);
  if(c >= 0)
    cached_procd_cap = c;
  return c;
}

static int
ulib_pm_call(const struct ipc_request_msg *req, struct ipc_reply_msg *resp)
{
  int c = procd_cap();
  if(c < 0)
    return EIPC_NOENT;
  int rc = ipc_call(c, req, resp);
  if(rc == EIPC_INVAL || rc == EIPC_PERM){
    int nc = ipc_cap_find(CAP_NAME_PROCD);
    if(nc < 0){
      cached_procd_cap = -1;
    } else if(nc != c){
      cached_procd_cap = nc;
      rc = ipc_call(nc, req, resp);
    }
  }
  return rc;
}

static int
ulib_pm_call_grant(const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                   const struct ipc_grant *grants, int ngrants)
{
  int c = procd_cap();
  if(c < 0)
    return EIPC_NOENT;
  int rc = ipc_call_grant(c, req, resp, grants, ngrants);
  if(rc == EIPC_INVAL || rc == EIPC_PERM){
    int nc = ipc_cap_find(CAP_NAME_PROCD);
    if(nc < 0){
      cached_procd_cap = -1;
    } else if(nc != c){
      cached_procd_cap = nc;
      rc = ipc_call_grant(nc, req, resp, grants, ngrants);
    }
  }
  return rc;
}

int
proc_fork_cfg(int flags, int tier, const struct pm_cap_spec *caps, int ncaps)
{
  if(ncaps < 0 || ncaps > NOIPC)
    return -1;
  if(ncaps > 0 && caps == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_FORK;
  req.data[0] = (uint64)(uint32)flags;
  req.data[1] = (uint64)(long)tier;
  req.data[2] = (uint64)(uint32)ncaps;

  int rc;
  if(ncaps > 0){
    struct ipc_grant g;
    g.va = (uint64)caps;
    g.len = (uint32)ncaps * (uint32)sizeof(struct pm_cap_spec);
    g.flags = IPC_GRANT_R;
    rc = ulib_pm_call_grant(&req, &resp, &g, 1);
  } else {
    rc = ulib_pm_call(&req, &resp);
  }

  if(rc == PM_FORK_CHILD_RET){
    if(flags & FORK_CLEAN_CAPS){
      cached_vfs_cap = -1;
      cached_procd_cap = -1;
      stdin_kind = 0;
    }
    return 0;
  }
  if(rc != EIPC_OK)
    return -1;
  return resp.status;
}

int
fork(void)
{
  return proc_fork_cfg(0, PROC_TIER_FREE, 0, 0);
}

int
wait(int *status)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_WAIT;

  int rc;
  if(status != 0){
    struct ipc_grant g;
    g.va = (uint64)status;
    g.len = sizeof(int);
    g.flags = IPC_GRANT_W;
    rc = ulib_pm_call_grant(&req, &resp, &g, 1);
  } else {
    rc = ulib_pm_call(&req, &resp);
  }
  if(rc != EIPC_OK)
    return -1;
  return resp.status;
}

int
kill(int pid)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_KILL;
  req.data[0] = (uint64)(long)pid;

  if(ulib_pm_call(&req, &resp) != EIPC_OK)
    return -1;
  return resp.status;
}

int
findpid(const char *name)
{
  if(name == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_FINDPID;

  g.va = (uint64)name;
  g.len = PM_PROC_NAME_MAX;
  g.flags = IPC_GRANT_R;

  if(ulib_pm_call_grant(&req, &resp, &g, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
proclist(struct pm_proc_info *out, int max_n)
{
  if(max_n < 0 || (max_n > 0 && out == 0))
    return -1;
  if((uint64)(uint32)max_n > 0xffffffffULL / sizeof(struct pm_proc_info))
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_PROCLIST;
  req.data[0] = (uint64)(uint32)max_n;

  int rc;
  if(max_n == 0){
    rc = ulib_pm_call(&req, &resp);
  } else {
    struct ipc_grant g;
    g.va = (uint64)out;
    g.len = (uint32)max_n * (uint32)sizeof(struct pm_proc_info);
    g.flags = IPC_GRANT_W;
    rc = ulib_pm_call_grant(&req, &resp, &g, 1);
  }
  if(rc != EIPC_OK)
    return -1;
  return resp.status;
}

static int
ulib_vfs_call(const struct ipc_request_msg *req, struct ipc_reply_msg *resp)
{
  int c = vfs_cap();
  if(c < 0)
    return EIPC_NOENT;
  int rc = ipc_call(c, req, resp);
  if(rc == EIPC_INVAL || rc == EIPC_PERM){
    int nc = ipc_cap_find(CAP_NAME_VFSD);
    if(nc < 0){
      cached_vfs_cap = -1;
    } else if(nc != c){
      cached_vfs_cap = nc;
      rc = ipc_call(nc, req, resp);
    }
  }
  return rc;
}

static int
ulib_vfs_call_grant(const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                    const struct ipc_grant *grants, int ngrants)
{
  int c = vfs_cap();
  if(c < 0)
    return EIPC_NOENT;
  int rc = ipc_call_grant(c, req, resp, grants, ngrants);
  if(rc == EIPC_INVAL || rc == EIPC_PERM){
    int nc = ipc_cap_find(CAP_NAME_VFSD);
    if(nc < 0){
      cached_vfs_cap = -1;
    } else if(nc != c){
      cached_vfs_cap = nc;
      rc = ipc_call_grant(nc, req, resp, grants, ngrants);
    }
  }
  return rc;
}

int
execve(const char *path, char **argv, char **envp)
{
  if(path == 0 || argv == 0)
    return -1;

  uint32 argc = 0, envc = 0;
  uint64 str_bytes = 0;
  uint64 rel_sp = (uint64)USERSTACK * PGSIZE;

  if(envp != 0){
    for(; envp[envc] != 0; envc++){
      if(envc >= MAXENV)
        return -1;
      uint64 len = (uint64)strlen(envp[envc]) + 1;
      if(rel_sp < len)
        return -1;
      rel_sp -= len;
      str_bytes += len;
    }
  }
  for(; argv[argc] != 0; argc++){
    if(argc >= MAXARG)
      return -1;
    uint64 len = (uint64)strlen(argv[argc]) + 1;
    if(rel_sp < len)
      return -1;
    rel_sp -= len;
    str_bytes += len;
  }

  uint64 env_vec = (uint64)(envc + 1) * sizeof(uint64);
  if(rel_sp < env_vec)
    return -1;
  rel_sp -= env_vec;
  rel_sp &= ~15ULL;

  uint64 arg_vec = (uint64)(argc + 1) * sizeof(uint64);
  if(rel_sp < arg_vec)
    return -1;

  uint64 total = sizeof(struct pm_exec_hdr) + str_bytes;
  if(total > PM_EXEC_ARGS_MAX)
    return -1;

  uchar inline_buf[PM_EXEC_INLINE_MAX];
  uchar *pack = inline_buf;
  int heap_bytes = 0;
  if(total > PM_EXEC_INLINE_MAX){
    heap_bytes = (int)PGROUNDUP(total);
    char *hb = sbrk(heap_bytes);
    if(hb == SBRK_ERROR)
      return -1;
    pack = (uchar *)hb;
  }

  struct pm_exec_hdr hdr;
  hdr.argc = argc;
  hdr.envc = envc;
  hdr.total_bytes = (uint32)total;
  hdr.reserved = 0;
  memmove(pack, &hdr, sizeof(hdr));

  uint64 off = sizeof(hdr);
  for(uint32 i = 0; i < argc; i++){
    uint len = strlen(argv[i]) + 1;
    memmove(pack + off, argv[i], (int)len);
    off += len;
  }
  for(uint32 i = 0; i < envc; i++){
    uint len = strlen(envp[i]) + 1;
    memmove(pack + off, envp[i], (int)len);
    off += len;
  }

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grants[2];
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_EXEC;

  grants[0].va = (uint64)path;
  grants[0].len = MAXPATH;
  grants[0].flags = IPC_GRANT_R;
  grants[1].va = (uint64)pack;
  grants[1].len = (uint32)total;
  grants[1].flags = IPC_GRANT_R;

  (void)ulib_pm_call_grant(&req, &resp, grants, 2);
  if(heap_bytes > 0)
    (void)sbrk(-heap_bytes);
  return -1;
}

int
exec(const char *path, char **argv)
{
  return execve(path, argv, environ);
}

int
open(const char *path, int omode)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_OPEN;
  req.data[0] = (uint64)omode;

  grant.va = (uint64)path;
  grant.len = MAXPATH;
  grant.flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  if(resp.status == 0)
    stdin_kind = 0;
  return resp.status;
}

int
read(int fd, void *buf, int n)
{
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_READ;
  req.data[0] = (uint64)fd;
  req.data[1] = (uint64)n;

  if(n == 0){
    if(ulib_vfs_call(&req, &resp) != EIPC_OK)
      return -1;
    return resp.status;
  }

  grant.va = (uint64)buf;
  grant.len = (uint32)n;
  grant.flags = IPC_GRANT_W;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
getdents(int fd, void *buf, int n)
{
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_GETDENTS;
  req.data[0] = (uint64)fd;
  req.data[1] = (uint64)n;

  if(n == 0){
    if(ulib_vfs_call(&req, &resp) != EIPC_OK)
      return -1;
    return resp.status;
  }

  grant.va = (uint64)buf;
  grant.len = (uint32)n;
  grant.flags = IPC_GRANT_W;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
write(int fd, const void *buf, int n)
{
  if(fd < 0 || fd >= NOFILE || n < 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_WRITE;
  req.data[0] = (uint64)fd;
  req.data[1] = (uint64)n;

  if(n == 0){
    if(ulib_vfs_call(&req, &resp) != EIPC_OK)
      return -1;
    return resp.status;
  }

  grant.va = (uint64)buf;
  grant.len = (uint32)n;
  grant.flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
close(int fd)
{
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_CLOSE;
  req.data[0] = (uint64)fd;

  if(ulib_vfs_call(&req, &resp) != EIPC_OK)
    return -1;
  if(fd == 0)
    stdin_kind = 0;
  return resp.status;
}

int
dup(int fd)
{
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_DUP;
  req.data[0] = (uint64)fd;

  if(ulib_vfs_call(&req, &resp) != EIPC_OK)
    return -1;
  if(resp.status == 0)
    stdin_kind = 0;
  return resp.status;
}

int
fstat(int fd, struct stat *st)
{
  if(fd < 0 || fd >= NOFILE)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_FSTAT;
  req.data[0] = (uint64)fd;

  grant.va = (uint64)st;
  grant.len = sizeof(struct stat);
  grant.flags = IPC_GRANT_W;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
pipe(int *p)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_PIPE;

  grant.va = (uint64)p;
  grant.len = 2 * sizeof(int);
  grant.flags = IPC_GRANT_W;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  if(resp.status == 0 && (p[0] == 0 || p[1] == 0))
    stdin_kind = 0;
  return resp.status;
}

static int
vfs_path1_call(uint64 tag, const char *path, uint64 d0, uint64 d1)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = tag;
  req.data[0] = d0;
  req.data[1] = d1;

  grant.va = (uint64)path;
  grant.len = MAXPATH;
  grant.flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

int
chdir(const char *path)
{
  return vfs_path1_call(VFS_OP_CHDIR, path, 0, 0);
}

int
mkdir(const char *path)
{
  return vfs_path1_call(VFS_OP_MKDIR, path, 0, 0);
}

int
mknod(const char *path, short major, short minor)
{
  return vfs_path1_call(VFS_OP_MKNOD, path, (uint64)(int)major, (uint64)(int)minor);
}

int
unlink(const char *path)
{
  return vfs_path1_call(VFS_OP_UNLINK, path, 0, 0);
}

int
umount(const char *path)
{
  return vfs_path1_call(VFS_OP_UMOUNT, path, 0, 0);
}

int
link(const char *old, const char *new)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grants[2];

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_LINK;

  grants[0].va = (uint64)old;
  grants[0].len = MAXPATH;
  grants[0].flags = IPC_GRANT_R;
  grants[1].va = (uint64)new;
  grants[1].len = MAXPATH;
  grants[1].flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, grants, 2) != EIPC_OK)
    return -1;
  return resp.status;
}

int
mount(const char *fstype, const char *path, int dev)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grants[2];

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_MOUNT;
  req.data[0] = (uint64)dev;

  grants[0].va = (uint64)fstype;
  grants[0].len = VFS_MAX_FSTYPE;
  grants[0].flags = IPC_GRANT_R;
  grants[1].va = (uint64)path;
  grants[1].len = MAXPATH;
  grants[1].flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, grants, 2) != EIPC_OK)
    return -1;
  return resp.status;
}

int
fsck(const char *fstype, int dev)
{
  if(fstype == 0)
    return -1;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_FSCK;
  req.data[0] = (uint64)dev;

  grant.va = (uint64)fstype;
  grant.len = VFS_MAX_FSTYPE;
  grant.flags = IPC_GRANT_R;

  if(ulib_vfs_call_grant(&req, &resp, &grant, 1) != EIPC_OK)
    return -1;
  return resp.status;
}

//
// wrapper so that it's OK if main() does not call exit().
//
void
start(int argc, char **argv, char **envp)
{
  extern int main(int, char**, char**);
  environ = envp;
  main(argc, argv, envp);
  exit(0);
}

char*
strcpy(char *s, const char *t)
{
  char *os;

  os = s;
  while((*s++ = *t++) != 0)
    ;
  return os;
}

int
strcmp(const char *p, const char *q)
{
  while(*p && *p == *q)
    p++, q++;
  return (uchar)*p - (uchar)*q;
}

uint
strlen(const char *s)
{
  int n;

  for(n = 0; s[n]; n++)
    ;
  return n;
}

typedef uint64 __attribute__((__may_alias__)) u64_alias;

void*
memset(void *dst, int c, uint n)
{
  uchar *cdst = (uchar *)dst;
  uchar byte = (uchar)c;

  while(n > 0 && ((uint64)cdst & 7) != 0){
    *cdst++ = byte;
    n--;
  }
  if(n >= 8){
    uint64 word = (uint64)byte * 0x0101010101010101ULL;
    u64_alias *wdst = (u64_alias *)cdst;
    while(n >= 8){
      *wdst++ = word;
      n -= 8;
    }
    cdst = (uchar *)wdst;
  }
  while(n-- > 0)
    *cdst++ = byte;
  return dst;
}

char*
strchr(const char *s, char c)
{
  for(; *s; s++)
    if(*s == c)
      return (char*)s;
  return 0;
}

char*
gets(char *buf, int max)
{
  int i, cc;
  char c;

  if(max <= 0)
    return buf;

  if(max > 2){
    if(stdin_kind == 0){
      struct stat st;
      stdin_kind = (fstat(0, &st) == 0 && st.type == T_DEVICE) ? 2 : 1;
    }
    if(stdin_kind == 2){
      // Canonical console device always returns at most one line ending at '\n',
      // avoiding per-byte IPC round-trips without over-reading past line end.
      for(i = 0; i + 1 < max; ){
        cc = read(0, buf + i, max - 1 - i);
        if(cc < 1)
          break;
        i += cc;
        if(buf[i - 1] == '\n' || buf[i - 1] == '\r')
          break;
      }
      buf[i] = '\0';
      return buf;
    }
  }

  for(i=0; i+1 < max; ){
    cc = read(0, &c, 1);
    if(cc < 1)
      break;
    buf[i++] = c;
    if(c == '\n' || c == '\r')
      break;
  }
  buf[i] = '\0';
  return buf;
}

int
stat(const char *n, struct stat *st)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grants[2];

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_STAT;

  grants[0].va = (uint64)n;
  grants[0].len = MAXPATH;
  grants[0].flags = IPC_GRANT_R;
  grants[1].va = (uint64)st;
  grants[1].len = sizeof(struct stat);
  grants[1].flags = IPC_GRANT_W;

  if(ulib_vfs_call_grant(&req, &resp, grants, 2) != EIPC_OK)
    return -1;
  return resp.status;
}

int
atoi(const char *s)
{
  int n;

  n = 0;
  while('0' <= *s && *s <= '9')
    n = n*10 + *s++ - '0';
  return n;
}

void*
memmove(void *vdst, const void *vsrc, int n)
{
  uchar *d;
  const uchar *s;
  uint rem;

  if(n <= 0 || vdst == vsrc)
    return vdst;

  d = (uchar *)vdst;
  s = (const uchar *)vsrc;
  rem = (uint)n;

  if((uint64)s < (uint64)d && (uint64)s + rem > (uint64)d){
    s += rem;
    d += rem;
    if((((uint64)d ^ (uint64)s) & 7) == 0){
      while(rem > 0 && ((uint64)d & 7) != 0){
        *--d = *--s;
        rem--;
      }
      while(rem >= 8){
        d -= 8;
        s -= 8;
        *(u64_alias *)d = *(const u64_alias *)s;
        rem -= 8;
      }
    }
    while(rem-- > 0)
      *--d = *--s;
  } else {
    if((((uint64)d ^ (uint64)s) & 7) == 0){
      while(rem > 0 && ((uint64)d & 7) != 0){
        *d++ = *s++;
        rem--;
      }
      while(rem >= 8){
        *(u64_alias *)d = *(const u64_alias *)s;
        d += 8;
        s += 8;
        rem -= 8;
      }
    }
    while(rem-- > 0)
      *d++ = *s++;
  }
  return vdst;
}

int
memcmp(const void *s1, const void *s2, uint n)
{
  const uchar *p1 = (const uchar *)s1;
  const uchar *p2 = (const uchar *)s2;

  if((((uint64)p1 ^ (uint64)p2) & 7) == 0){
    while(n > 0 && ((uint64)p1 & 7) != 0){
      if(*p1 != *p2)
        return (int)*p1 - (int)*p2;
      p1++;
      p2++;
      n--;
    }
    while(n >= 8){
      if(*(const u64_alias *)p1 != *(const u64_alias *)p2)
        break;
      p1 += 8;
      p2 += 8;
      n -= 8;
    }
  }
  while(n-- > 0){
    if(*p1 != *p2)
      return (int)*p1 - (int)*p2;
    p1++;
    p2++;
  }
  return 0;
}

void *
memcpy(void *dst, const void *src, uint n)
{
  return memmove(dst, src, n);
}

char *
sbrk(int n) {
  return sys_sbrk(n, SBRK_EAGER);
}

char *
sbrklazy(int n) {
  return sys_sbrk(n, SBRK_LAZY);
}


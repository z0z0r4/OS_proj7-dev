// SPDX-License-Identifier: BSD-2-Clause
//
// Comprehensive verification suite for microkernel user-space FD management:
//   1. Lowest-available FD allocation, NOFILE exhaustion & stdout redirection
//   2. Shared file offset across dup() and fork()
//   3. fork() followed by immediate parent exit() (HOOK_FORK/HOOK_EXIT race)
//   4. Pipe multi-writer EOF on crash/kill, broken pipe & 16 KiB streaming
//   5. Crash reclamation on open-unlinked files & bad-pointer resilience
//   6. Privilege & hook-spoofing isolation checks
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/stat.h"
#include "include/fcntl.h"
#include "kernel/include/ipc.h"
#include "kernel/include/syscall.h"
#include "abi/pm_abi.h"
#include "abi/vfs_abi.h"
#include "user/lib/user.h"

static void
fail(const char *msg)
{
  printf("fdtest: FAIL: %s\n", msg);
  exit(1);
}

static void
test_lowest_fd_and_redir(void)
{
  printf("[1/6] lowest-fd allocation & redirection... ");

  int fds[NOFILE];
  int count = 0;
  for(int i = 0; i < NOFILE; i++){
    int fd = open("README", O_RDONLY);
    if(fd < 0)
      break;
    if(count > 0 && fd != fds[count - 1] + 1)
      fail("non-monotonic fd allocation");
    fds[count++] = fd;
  }
  if(count != NOFILE - 3)
    fail("unexpected free fd count (expected NOFILE - 3)");
  if(open("README", O_RDONLY) != -1)
    fail("open succeeded past NOFILE");

  int hole1 = fds[1];
  int hole2 = fds[4];
  if(close(hole1) != 0 || close(hole2) != 0)
    fail("close holes failed");

  int r1 = open("README", O_RDONLY);
  int r2 = dup(fds[0]);
  if(r1 != hole1 || r2 != hole2)
    fail("open/dup did not pick lowest available fd slots");

  for(int i = 0; i < count; i++){
    int fd = (i == 1) ? r1 : (i == 4) ? r2 : fds[i];
    if(close(fd) != 0)
      fail("cleanup close failed");
  }

  // Test shell-style close(1) + open() stdout redirection in child
  unlink("fd_redir");
  int pid = fork();
  if(pid < 0)
    fail("fork redir");
  if(pid == 0){
    close(1);
    int fd = open("fd_redir", O_CREATE | O_WRONLY | O_TRUNC);
    if(fd != 1)
      exit(2);
    printf("redir-%d-ok\n", 7319);
    exit(0);
  }
  int st = -1;
  wait(&st);
  if(st != 0)
    fail("redir child failed");

  int fd = open("fd_redir", O_RDONLY);
  if(fd < 0)
    fail("open fd_redir");
  char buf[32];
  memset(buf, 0, sizeof(buf));
  int n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  unlink("fd_redir");
  if(n != 14 || strcmp(buf, "redir-7319-ok\n") != 0)
    fail("redir content mismatch");

  printf("OK\n");
}

static void
test_shared_offset_dup_and_fork(void)
{
  printf("[2/6] shared file offset across dup() & fork()... ");

  unlink("fd_shared");
  int fd1 = open("fd_shared", O_CREATE | O_RDWR | O_TRUNC);
  if(fd1 < 0)
    fail("open fd_shared");
  int fd2 = dup(fd1);
  if(fd2 < 0)
    fail("dup fd1");

  if(write(fd1, "ABCD", 4) != 4)
    fail("write fd1");
  if(write(fd2, "EFGH", 4) != 4)
    fail("write fd2");

  int pid = fork();
  if(pid < 0)
    fail("fork shared");
  if(pid == 0){
    if(write(fd1, "IJKL", 4) != 4)
      exit(1);
    close(fd1);
    close(fd2);
    exit(0);
  }
  int st = -1;
  wait(&st);
  if(st != 0)
    fail("shared child failed");

  if(write(fd2, "MNOP", 4) != 4)
    fail("write fd2 after child");
  close(fd1);
  close(fd2);

  int rfd = open("fd_shared", O_RDONLY);
  int rfd2 = dup(rfd);
  char a[9], b[9];
  memset(a, 0, sizeof(a));
  memset(b, 0, sizeof(b));
  if(read(rfd, a, 8) != 8 || read(rfd2, b, 8) != 8)
    fail("alternating dup read failed");
  close(rfd);
  close(rfd2);
  unlink("fd_shared");

  if(strcmp(a, "ABCDEFGH") != 0 || strcmp(b, "IJKLMNOP") != 0)
    fail("shared offset readback mismatch");

  printf("OK\n");
}

static void
test_fork_parent_immediate_exit(void)
{
  printf("[3/6] fork() followed by immediate parent exit()... ");

  unlink("fd_orphan");
  int f = open("fd_orphan", O_CREATE | O_RDWR | O_TRUNC);
  if(f < 0 || write(f, "PERSIST!", 8) != 8)
    fail("setup fd_orphan");
  close(f);

  int res_pipe[2];
  if(pipe(res_pipe) < 0)
    fail("pipe res_pipe");

  int mid = fork();
  if(mid < 0)
    fail("fork mid");
  if(mid == 0){
    close(res_pipe[0]);
    int rfd = open("fd_orphan", O_RDONLY);
    if(rfd < 0)
      exit(1);

    int grand = fork();
    if(grand < 0)
      exit(1);
    if(grand > 0){
      // Parent exits IMMEDIATELY without closing or waiting; HOOK_EXIT(mid)
      // must drop mid's refcnt without invalidating grand's inherited FDs.
      exit(0);
    }

    // Grandchild waits for mid to fully exit, then reads inherited rfd.
    pause(3);
    char buf[16];
    memset(buf, 0, sizeof(buf));
    int n = read(rfd, buf, 8);
    close(rfd);
    if(n == 8 && strcmp(buf, "PERSIST!") == 0)
      write(res_pipe[1], "OK!", 3);
    else
      write(res_pipe[1], "BAD", 3);
    close(res_pipe[1]);
    exit(0);
  }

  close(res_pipe[1]);
  wait(0); // Reap mid right away

  char out[8];
  memset(out, 0, sizeof(out));
  int got = read(res_pipe[0], out, 3);
  close(res_pipe[0]);
  unlink("fd_orphan");

  if(got != 3 || strcmp(out, "OK!") != 0)
    fail("grandchild inherited fd broken after parent exit");

  // Give init a moment to reap reparented grandchild
  pause(1);
  printf("OK\n");
}

static void
test_pipe_eof_crash_and_streaming(void)
{
  printf("[4/6] pipe multi-writer crash EOF, broken pipe & 16KiB stream... ");

  // Part A: Multi-writer (dup + fork + page-fault crash) -> EOF only after last writer dies
  int p[2];
  if(pipe(p) < 0)
    fail("pipe A");
  int wdup = dup(p[1]);
  if(wdup < 0)
    fail("dup pipe write");

  int c1 = fork();
  if(c1 == 0){
    close(p[0]);
    close(wdup);
    write(p[1], "W1", 2);
    // Provoke deterministic illegal store fault (VA 0 is read-only text) without close()!
    volatile int *bad = (volatile int *)0;
    *bad = 0xdead;
    exit(99);
  }

  int c2 = fork();
  if(c2 == 0){
    close(p[0]);
    close(wdup);
    pause(2);
    write(p[1], "W2", 2);
    close(p[1]);
    exit(0);
  }

  close(p[1]);
  // wdup is still open in parent; wait for both children first
  wait(0);
  wait(0);

  char rbuf[16];
  memset(rbuf, 0, sizeof(rbuf));
  int n1 = read(p[0], rbuf, sizeof(rbuf));
  if(n1 != 4)
    fail("expected 4 bytes from W1+W2");

  // Close the very last write-end duplicate; next read MUST return 0 (EOF)
  close(wdup);
  int n2 = read(p[0], rbuf, sizeof(rbuf));
  if(n2 != 0)
    fail("expected 0-byte EOF after last writer closed");
  close(p[0]);

  // Part B: Broken pipe (read end closed -> write returns -1)
  if(pipe(p) < 0)
    fail("pipe B");
  close(p[0]);
  if(write(p[1], "x", 1) != -1)
    fail("write to broken pipe did not return -1");
  close(p[1]);

  // Part C: 16 KiB concurrent streaming with checksum verification
  if(pipe(p) < 0)
    fail("pipe C");
  const int TOTAL = 16384;
  int writer = fork();
  if(writer == 0){
    close(p[0]);
    uchar blk[333];
    int sent = 0;
    while(sent < TOTAL){
      int chunk = TOTAL - sent;
      if(chunk > (int)sizeof(blk))
        chunk = sizeof(blk);
      for(int i = 0; i < chunk; i++)
        blk[i] = (uchar)((sent + i) * 131 + 17);
      if(write(p[1], blk, chunk) != chunk)
        exit(1);
      sent += chunk;
    }
    close(p[1]);
    exit(0);
  }
  close(p[1]);
  int recvd = 0;
  uchar rblk[257];
  while(1){
    int r = read(p[0], rblk, sizeof(rblk));
    if(r < 0)
      fail("stream read error");
    if(r == 0)
      break;
    for(int i = 0; i < r; i++){
      uchar exp = (uchar)((recvd + i) * 131 + 17);
      if(rblk[i] != exp)
        fail("stream byte corruption");
    }
    recvd += r;
  }
  close(p[0]);
  int wst = -1;
  wait(&wst);
  if(wst != 0 || recvd != TOTAL)
    fail("stream total mismatch");

  // Part D: Single write > 2*PIPESIZE and > 4*PIPESIZE with >= 2 pre-parked
  // readers must drain all parked readers without parking writer on an empty pipe.
  if(pipe(p) < 0)
    fail("pipe D1");
  static uchar bigw[4 * PIPESIZE + 257];
  for(int i = 0; i < (int)sizeof(bigw); i++)
    bigw[i] = (uchar)(i * 73 + 19);

  for(int r = 0; r < 2; r++){
    int rpid = fork();
    if(rpid < 0)
      fail("fork pipe D1 reader");
    if(rpid == 0){
      close(p[1]);
      static uchar sub[PIPESIZE];
      int got = read(p[0], sub, PIPESIZE);
      close(p[0]);
      exit(got == PIPESIZE ? 0 : 1);
    }
  }
  // Let both readers park in WAIT_PIPE_READ inside vfsd before writing 2*PIPESIZE+1 B.
  pause(2);
  if(write(p[1], bigw, 2 * PIPESIZE + 1) != 2 * PIPESIZE + 1)
    fail("single write(2*PIPESIZE+1) with 2 parked readers failed");
  for(int r = 0; r < 2; r++){
    int rst = -1;
    wait(&rst);
    if(rst != 0)
      fail("parked reader in D1 did not get full PIPESIZE");
  }
  uchar tail = 0;
  if(read(p[0], &tail, 1) != 1 || tail != bigw[2 * PIPESIZE])
    fail("trailing byte after 2*PIPESIZE+1 write mismatch");
  close(p[1]);
  if(read(p[0], &tail, 1) != 0)
    fail("expected EOF after D1 close");
  close(p[0]);

  // 3 pre-parked readers + delayed reader draining tail of a single (4*PIPESIZE+257)B write.
  if(pipe(p) < 0)
    fail("pipe D2");
  for(int r = 0; r < 3; r++){
    int rpid = fork();
    if(rpid < 0)
      fail("fork pipe D2 pre-reader");
    if(rpid == 0){
      close(p[1]);
      static uchar sub[PIPESIZE];
      int got = read(p[0], sub, PIPESIZE);
      close(p[0]);
      exit(got == PIPESIZE ? 0 : 1);
    }
  }
  int drainer = fork();
  if(drainer < 0)
    fail("fork pipe D2 drainer");
  if(drainer == 0){
    close(p[1]);
    pause(4);
    static uchar sub[PIPESIZE];
    int tot = 0;
    while(tot < (int)sizeof(bigw) - 3 * PIPESIZE){
      int got = read(p[0], sub, sizeof(sub));
      if(got <= 0)
        exit(2);
      for(int i = 0; i < got; i++){
        if(sub[i] != bigw[3 * PIPESIZE + tot + i])
          exit(3);
      }
      tot += got;
    }
    close(p[0]);
    exit(0);
  }
  pause(2);
  if(write(p[1], bigw, sizeof(bigw)) != (int)sizeof(bigw))
    fail("single write(4*PIPESIZE+257) across 3 parked readers + drainer failed");
  close(p[1]);
  close(p[0]);
  for(int r = 0; r < 4; r++){
    int rst = -1;
    wait(&rst);
    if(rst != 0)
      fail("pipe D2 reader/drainer failed");
  }

  printf("OK\n");
}

static void
test_unlinkopen_crash_and_badptr(void)
{
  printf("[5/6] crash cleanup on unlinked open files & bad pointers... ");

  char block[512];
  memset(block, 'Z', sizeof(block));

  // 24 rounds > NINODE/3: if crashed processes leaked vfiles/vnodes/inodes,
  // either NFILE, NINODE, or FSSIZE would exhaust.
  for(int iter = 0; iter < 24; iter++){
    int pid = fork();
    if(pid < 0)
      fail("fork crash iter");
    if(pid == 0){
      int fd = open("fd_crash_tmp", O_CREATE | O_RDWR | O_TRUNC);
      if(fd < 0)
        exit(2);
      for(int b = 0; b < 8; b++){
        if(write(fd, block, sizeof(block)) != sizeof(block))
          exit(3);
      }
      if(unlink("fd_crash_tmp") != 0)
        exit(4);
      // Crash with fd still open!
      volatile int *null_wr = (volatile int *)0;
      *null_wr = iter;
      exit(5);
    }
    int st = 0;
    wait(&st);
    if(st != -1)
      fail("expected crashed child exit status -1");
  }

  // Bad pointer checks (must return -1 cleanly without faulting caller)
  if(open((const char *)0xffffffffffff0000ULL, O_RDONLY) != -1)
    fail("open kernel/high bad ptr");
  int fd = open("README", O_RDONLY);
  if(fd < 0)
    fail("open README");
  if(read(fd, (void *)0, 16) != -1)
    fail("read into read-only text VA 0 must fail");
  if(read(fd, (void *)0xffffffffffff0000ULL, 16) != -1)
    fail("read into invalid high VA must fail");
  if(fstat(fd, (struct stat *)0) != -1)
    fail("fstat into read-only text VA 0 must fail");
  close(fd);

  if(pipe((int *)0) != -1)
    fail("pipe into read-only text VA 0 must fail");
  if(chdir((const char *)0xffffffffffff0000ULL) != -1)
    fail("chdir bad ptr must fail");
  if(mkdir((const char *)0xffffffffffff0000ULL) != -1)
    fail("mkdir bad ptr must fail");
  if(mknod((const char *)0xffffffffffff0000ULL, 1, 0) != -1)
    fail("mknod bad ptr must fail");
  if(unlink((const char *)0xffffffffffff0000ULL) != -1)
    fail("unlink bad ptr must fail");
  if(link("README", (const char *)0xffffffffffff0000ULL) != -1)
    fail("link bad ptr must fail");
  if(mount("ext2", (const char *)0xffffffffffff0000ULL, 2) != -1)
    fail("mount bad ptr must fail");
  if(umount((const char *)0xffffffffffff0000ULL) != -1)
    fail("umount bad ptr must fail");

  printf("OK\n");
}

static void
test_privilege_isolation(void)
{
  printf("[6/6] privilege, PM/VFS badge isolation & mid-exec OOM... ");

  int vcap = vfs_cap();
  if(vcap < 0 || vcap != ipc_cap_find(CAP_NAME_VFSD))
    fail("failed to resolve CAP_NAME_VFSD");
  int pcap = procd_cap();
  if(pcap < 0 || pcap != ipc_cap_find(CAP_NAME_PROCD))
    fail("failed to resolve CAP_NAME_PROCD");

  int pm_pid = findpid("procd");
  if(pm_pid <= 1)
    fail("failed to resolve live procd PID");
  if(kill(1) != -1 || kill(pm_pid) != -1)
    fail("ordinary process allowed to kill init or procd");

  // Privileged kernel task/VM/PM syscalls must be strictly rejected for ordinary users.
  if(fork_frozen(0, 0) != -1 || fork_frozen(0, FORK_CLEAN_CAPS) != -1 ||
     proc_create() != -1)
    fail("ordinary process allowed direct fork_frozen() / proc_create()");
  if(proc_fork_cfg(0x2, 0, 0, 0) != -1 ||
     proc_fork_cfg(FORK_CLEAN_CAPS | 0x2, 0, 0, 0) != -1 ||
     proc_fork_cfg(0x100, 0, 0, 0) != -1)
    fail("procd accepted invalid proc_fork_cfg flags");
  if(proc_resume(1, 0) != -1 || proc_resume(getpid(), 0) != -1)
    fail("ordinary process allowed proc_resume()");
  if(ipc_cap_grant(0, getpid(), vcap, CAP_W, 0, 0) != -1)
    fail("ordinary process allowed ipc_cap_grant()");
  struct proc_priv priv;
  memset(&priv, 0, sizeof(priv));
  priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_TASK | SYSCALL_MASK_PM;
  if(proc_set_priv(getpid(), &priv) != -1 || proc_set_priv(1, &priv) != -1)
    fail("ordinary process allowed proc_set_priv()");
  struct proc_exit_event ev;
  if(proc_reap(&ev, 1) != -1)
    fail("ordinary process allowed proc_reap()");
  if(proc_set_tier(0, 10) != -1 || proc_set_tier(1, 10) != -1 ||
     proc_kill(getpid()) != -1 || proc_abort(getpid()) != -1)
    fail("ordinary process allowed privileged proc_* control");
  if(proc_vm_reset(1) != -1 || proc_vm_alloc(1, 0, 4096, PROC_VM_PROT_READ) != -1 ||
     proc_vm_write(1, 0, &ev, 0) != -1)
    fail("ordinary process allowed proc_vm_*");

  int priv_ep = ipc_ep_create();
  int priv_r = (priv_ep >= 0) ? ipc_cap_mint(priv_ep, CAP_R, 0) : -1;
  if(priv_ep < 0 || priv_r < 0)
    fail("failed to create local CAP_R for pm_bind privilege test");
  if(pm_bind(priv_r, PM_NOTIFY_EXIT) != -1)
    fail("ordinary process allowed pm_bind()");
  ipc_close(priv_r);
  ipc_close(priv_ep);

  // Spoofed VFS_OP_PM_* requests without VFS_BADGE_PM must be rejected by vfsd.
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_PM_EXEC_OPEN;
  req.data[0] = 1;
  if(ipc_call(vcap, &req, &resp) != EIPC_OK || resp.status != -1)
    fail("spoofed VFS_OP_PM_EXEC_OPEN was not rejected");

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_PM_EXIT;
  req.data[0] = 1;
  if(ipc_call(vcap, &req, &resp) != EIPC_OK || resp.status != -1)
    fail("spoofed VFS_OP_PM_EXIT was not rejected");

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = VFS_OP_PM_FORK;
  req.data[0] = 1;
  req.data[1] = getpid();
  if(ipc_call(vcap, &req, &resp) != EIPC_OK || resp.status != -1)
    fail("spoofed VFS_OP_PM_FORK was not rejected");
  if(ipc_notify(vcap, VFS_NOTIFY_CONSOLE_RX) != EIPC_PERM)
    fail("ordinary process allowed ipc_notify() on CAP_W-only CAP_NAME_VFSD");

  // Spoofed PM_OP_REGISTER_SVC / PM_OP_PUBLISH_SVC without PM_BADGE_INIT must fail.
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_REGISTER_SVC;
  req.data[0] = getpid();
  if(ipc_call(pcap, &req, &resp) != EIPC_OK || resp.status != -1)
    fail("spoofed PM_OP_REGISTER_SVC was not rejected");

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_PUBLISH_SVC;
  req.data[0] = getpid();
  if(ipc_call(pcap, &req, &resp) != EIPC_OK || resp.status != -1)
    fail("spoofed PM_OP_PUBLISH_SVC was not rejected");

  // Verify PM_OP_PROCLIST / proclist() directory query & /ps utility:
  if(proclist(0, -1) != -1 || proclist(0, 4) != -1)
    fail("proclist() accepted invalid NULL/negative arguments");

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_PROCLIST;
  req.data[0] = 2;
  struct pm_proc_info tiny_info;
  struct ipc_grant bad_g;
  bad_g.va = (uint64)&tiny_info;
  bad_g.len = sizeof(tiny_info); // smaller than 2 * sizeof(pm_proc_info)
  bad_g.flags = IPC_GRANT_W;
  if(ipc_call_grant(pcap, &req, &resp, &bad_g, 1) != EIPC_OK || resp.status != -1)
    fail("PM_OP_PROCLIST accepted undersized grant buffer");

  int total_cnt = proclist(0, 0);
  if(total_cnt < 10)
    fail("proclist(0, 0) returned fewer than 10 active system/user tasks");

  static const struct {
    const char *name;
    int         tier;
    int         ppid;
  } expected_svcs[] = {
    { "init",         0,   0 },
    { "procd",        105, 1 },
    { "vfsd",         110, 1 },
    { "consoled",     120, 1 },
    { "xv6fsd",       120, 1 },
    { "ext2d",        120, 1 },
    { "fat32d",       120, 1 },
    { "uartd",        130, 1 },
    { "virtio_diskd", 130, 1 },
  };

  // Spawn a tiered child that exits into PM_STATE_ZOMBIE before wait(), so
  // proclist() verifies live services, self, and zombie tier/state tracking.
  int zchild = proc_fork_cfg(0, 37, 0, 0);
  if(zchild < 0)
    fail("proc_fork_cfg for proclist zombie check failed");
  if(zchild == 0)
    exit(0);

  static struct pm_proc_info plist[NPROC];
  int nlist = 0;
  for(int tries = 0; tries < 50; tries++){
    nlist = proclist(plist, NPROC);
    int zready = 0;
    for(int i = 0; i < nlist; i++){
      if(plist[i].pid == zchild && plist[i].state == PM_STATE_ZOMBIE){
        zready = 1;
        break;
      }
    }
    if(zready)
      break;
    pause(1);
  }
  if(nlist < 11)
    fail("proclist(plist, NPROC) missing expected tasks");

  int saw_self = 0, saw_zchild = 0;
  uint svc_seen_mask = 0;
  for(int i = 0; i < nlist; i++){
    if(i > 0 && plist[i - 1].pid >= plist[i].pid)
      fail("proclist() output not strictly sorted by ascending PID");

    if(plist[i].pid == getpid()){
      if((plist[i].flags & PM_INFO_SVC) != 0 || plist[i].state != PM_STATE_LIVE)
        fail("self entry in proclist() has wrong role or state");
      saw_self = 1;
    }
    if(plist[i].pid == zchild){
      if((plist[i].flags & PM_INFO_SVC) != 0 ||
         plist[i].ppid != getpid() ||
         plist[i].tier != 37 ||
         plist[i].state != PM_STATE_ZOMBIE)
        fail("zombie child entry in proclist() mismatch");
      saw_zchild = 1;
    }
    for(uint s = 0; s < sizeof(expected_svcs) / sizeof(expected_svcs[0]); s++){
      if(strcmp(plist[i].name, expected_svcs[s].name) == 0){
        if((plist[i].flags & PM_INFO_SVC) == 0 ||
           plist[i].tier != expected_svcs[s].tier ||
           plist[i].ppid != expected_svcs[s].ppid ||
           plist[i].pid != findpid(expected_svcs[s].name))
          fail("service directory entry in proclist() mismatch");
        svc_seen_mask |= (1U << s);
      }
    }
  }
  if(!saw_self || !saw_zchild || svc_seen_mask != ((1U << 9) - 1U))
    fail("proclist() missing self, zombie child, or resident services");

  int zst = -1;
  if(wait(&zst) != zchild || zst != 0)
    fail("wait for proclist zombie child failed");
  nlist = proclist(plist, NPROC);
  for(int i = 0; i < nlist; i++){
    if(plist[i].pid == zchild)
      fail("reaped zombie child still present in proclist()");
  }

  int ps_pipe[2];
  if(pipe(ps_pipe) < 0)
    fail("pipe for /ps execution check failed");
  int pspid = fork();
  if(pspid < 0)
    fail("fork for /ps execution check failed");
  if(pspid == 0){
    close(ps_pipe[0]);
    close(1);
    if(dup(ps_pipe[1]) != 1)
      exit(2);
    close(ps_pipe[1]);
    char *ps_argv[] = { "ps", "-s", 0 };
    exec("/ps", ps_argv);
    exit(3);
  }
  close(ps_pipe[1]);
  char ps_out[512];
  int ps_len = 0, nr;
  while(ps_len < (int)sizeof(ps_out) - 1 &&
        (nr = read(ps_pipe[0], ps_out + ps_len, (int)sizeof(ps_out) - 1 - ps_len)) > 0)
    ps_len += nr;
  ps_out[ps_len] = '\0';
  close(ps_pipe[0]);
  int ps_st = -1;
  if(wait(&ps_st) != pspid || ps_st != 0 || ps_len < 120)
    fail("/ps -s execution failed");

  int bpid = fork();
  if(bpid < 0)
    fail("fork for /boot exec isolation check failed");
  if(bpid == 0){
    char *bargv[] = { "init", 0 };
    if(exec("/boot/init", bargv) != -1)
      exit(2);
    if(exec("/boot/procd", bargv) != -1)
      exit(3);
    if(exec("/boot/vfsd", bargv) != -1)
      exit(4);
    exit(0);
  }
  int bst = -1;
  if(wait(&bst) != bpid || bst != 0)
    fail("ordinary process bypassed vfsd/procd into /boot namespace");

  // Mid-exec OOM test across point_of_no_return:
  // Sibling holds nearly all physical RAM so a tiny victim child has enough
  // pages to fork and validate /usertests ELF headers, crosses proc_vm_reset(),
  // then hits OOM in proc_vm_alloc() and must be terminated cleanly (xstate == -1)
  // without leaking VFS exec handles or physical pages.
  int rdy[2], rel[2];
  if(pipe(rdy) < 0 || pipe(rel) < 0)
    fail("pipe for mid-exec OOM test failed");

  int hog = fork();
  if(hog < 0)
    fail("fork RAM hog failed");
  if(hog == 0){
    close(rdy[0]);
    close(rel[1]);
    const int steps[] = { 256, 16, 1 };
    for(int si = 0; si < 3; si++){
      int np = steps[si];
      for(;;){
        char *a = sbrk(np * 4096);
        if(a == SBRK_ERROR)
          break;
        for(int p = 0; p < np; p++)
          *(a + (uint64)(p + 1) * 4096 - 1) = 1;
      }
    }
    // Leave 12 pages free: enough to fork victim (~4 pages), leaving <16 pages
    // even after victim's old image is freed—far short of /usertests (~45+ pages).
    sbrk(-12 * 4096);
    char ch = 'R';
    (void)write(rdy[1], &ch, 1);
    (void)read(rel[0], &ch, 1);
    exit(0);
  }
  close(rdy[1]);
  close(rel[0]);
  char sig = 0;
  if(read(rdy[0], &sig, 1) != 1 || sig != 'R')
    fail("RAM hog failed to signal readiness");
  close(rdy[0]);

  int victim = fork();
  if(victim < 0){
    (void)write(rel[1], "X", 1);
    close(rel[1]);
    wait(0);
    fail("fork mid-exec OOM victim failed");
  }
  if(victim == 0){
    close(rel[1]);
    char *uargv[] = { "usertests", 0 };
    exec("/usertests", uargv);
    exit(99);
  }
  int vst = 0;
  if(wait(&vst) != victim || vst != -1){
    (void)write(rel[1], "X", 1);
    close(rel[1]);
    wait(0);
    fail("mid-exec OOM victim did not terminate with xstate == -1");
  }

  (void)write(rel[1], "X", 1);
  close(rel[1]);
  int hst = -1;
  if(wait(&hst) != hog || hst != 0)
    fail("RAM hog did not exit cleanly");

  // Confirm procd + vfsd exec pipeline remains healthy after mid-exec OOM abort.
  int check_pid = fork();
  if(check_pid < 0)
    fail("post-OOM fork failed");
  if(check_pid == 0){
    close(1);
    char *eargv[] = { "echo", "ok", 0 };
    exec("/echo", eargv);
    exit(7);
  }
  int cst = -1;
  if(wait(&cst) != check_pid || cst != 0)
    fail("post-OOM exec /echo failed");

  printf("OK\n");
}

static uchar fd_async_wbuf[20480];
static uchar fd_async_rbuf[20480];

static void
async_fill_pattern(uchar *buf, int len, uchar seed)
{
  for(int i = 0; i < len; i++)
    buf[i] = (uchar)((seed * 37 + (i * 13) + (i >> 5)) & 0xff);
}

static int
async_rw_worker(const char *path, uchar seed, int total_len)
{
  async_fill_pattern(fd_async_wbuf, total_len, seed);
  int fd = open(path, O_CREATE | O_RDWR | O_TRUNC);
  if(fd < 0)
    return 10;
  if(write(fd, fd_async_wbuf, total_len) != total_len){
    close(fd);
    return 11;
  }
  struct stat st;
  if(fstat(fd, &st) != 0 || st.size != (uint64)total_len){
    close(fd);
    return 12;
  }
  close(fd);

  fd = open(path, O_RDONLY);
  if(fd < 0)
    return 13;
  int got = 0;
  while(got < total_len){
    int r = read(fd, fd_async_rbuf + got, total_len - got);
    if(r <= 0){
      close(fd);
      return 14;
    }
    got += r;
  }
  close(fd);
  if(memcmp(fd_async_rbuf, fd_async_wbuf, (uint)total_len) != 0)
    return 15;
  return 0;
}

static void
test_async_vfs_concurrency(void)
{
  printf("[7/7] async VFS concurrency, non-blocking fsck/mount & shared-FD order... ");

  mkdir("/fd_m_ext2");
  mkdir("/fd_m_fat32");
  if(mount("ext2", "/fd_m_ext2", 2) != 0)
    fail("async mount ext2 failed");
  if(mount("fat32", "/fd_m_fat32", 3) != 0)
    fail("async mount fat32 failed");

  // 1. Six concurrent multi-chunk (> STAGE_SZ) workers spanning xv6fs, ext2, and fat32
  //    while parent concurrently exercises pipes and fork/exit hooks.
  const char *paths[6] = {
    "/fd_a0", "/fd_a1",
    "/fd_m_ext2/a2", "/fd_m_ext2/a3",
    "/fd_m_fat32/a4", "/fd_m_fat32/a5",
  };
  int wpids[6];
  for(int i = 0; i < 6; i++){
    wpids[i] = fork();
    if(wpids[i] < 0)
      fail("async worker fork failed");
    if(wpids[i] == 0)
      exit(async_rw_worker(paths[i], (uchar)(i + 1), 20480));
  }

  // Concurrent pipe traffic + short fork/exit churn while all 3 FS backends are busy
  int p[2];
  if(pipe(p) != 0)
    fail("async concurrent pipe failed");
  for(int round = 0; round < 8; round++){
    uchar tok = (uchar)(0x40 + round), rx = 0;
    if(write(p[1], &tok, 1) != 1 || read(p[0], &rx, 1) != 1 || rx != tok)
      fail("async concurrent pipe round-trip mismatch");
  }
  close(p[0]);
  close(p[1]);

  for(int i = 0; i < 6; i++){
    int st = -1;
    if(wait(&st) <= 0 || st != 0)
      fail("async multi-backend worker failed");
  }
  for(int i = 0; i < 6; i++)
    unlink(paths[i]);

  // 2. Shared-FD atomic multi-chunk writes across 4 forked children (4 * 20480 = 81920 bytes).
  int sfd = open("/fd_m_ext2/shared_async", O_CREATE | O_RDWR | O_TRUNC);
  if(sfd < 0)
    fail("shared_async open failed");
  for(int c = 0; c < 4; c++){
    int pid = fork();
    if(pid < 0)
      fail("shared_async fork failed");
    if(pid == 0){
      memset(fd_async_wbuf, 0x61 + c, 20480);
      if(write(sfd, fd_async_wbuf, 20480) != 20480)
        exit(1);
      exit(0);
    }
  }
  for(int c = 0; c < 4; c++){
    int st = -1;
    if(wait(&st) <= 0 || st != 0)
      fail("shared_async child write failed");
  }
  struct stat sst;
  if(fstat(sfd, &sst) != 0 || sst.size != 81920)
    fail("shared_async fstat size != 81920");
  close(sfd);

  // Verify each 20480-byte slice is homogeneous (no mid-write chunk interleaving!)
  sfd = open("/fd_m_ext2/shared_async", O_RDONLY);
  if(sfd < 0)
    fail("shared_async reopen failed");
  int seen_mask = 0;
  int verified_bytes = 0;
  for(int slice = 0; slice < 4; slice++){
    int got = 0;
    while(got < 20480){
      int r = read(sfd, fd_async_rbuf + got, 20480 - got);
      if(r <= 0)
        fail("shared_async readback failed");
      got += r;
    }
    uchar ch = fd_async_rbuf[0];
    if(ch < 0x61 || ch > 0x64)
      fail("shared_async unexpected slice byte");
    for(int b = 0; b < 20480; b++){
      if(fd_async_rbuf[b] != ch)
        fail("shared_async multi-chunk write interleaved!");
    }
    seen_mask |= (1 << (ch - 0x61));
    verified_bytes += got;
  }
  close(sfd);
  if(seen_mask != 0x0f || verified_bytes != 81920)
    fail("shared_async missing child slice");
  unlink("/fd_m_ext2/shared_async");

  // 3. Kill child mid-async-write on ext2, reap it, and immediately umount ext2
  //    (verifies draining-aborted-async retry in vfs_umount_prepare!).
  int kpid = fork();
  if(kpid < 0)
    fail("kill-mid-write fork failed");
  if(kpid == 0){
    int kfd = open("/fd_m_ext2/killme", O_CREATE | O_RDWR | O_TRUNC);
    if(kfd < 0)
      exit(1);
    memset(fd_async_wbuf, 0x55, 20480);
    for(int r = 0; r < 64; r++)
      (void)write(kfd, fd_async_wbuf, 20480);
    close(kfd);
    exit(0);
  }
  pause(1);
  kill(kpid);
  int kst = -1;
  if(wait(&kst) != kpid)
    fail("wait kill-mid-write child failed");
  if(umount("/fd_m_ext2") != 0)
    fail("immediate umount after killing async writer failed");

  // 4. Offline async fsck("ext2", 2) concurrently with active fat32 I/O + root I/O + pipes!
  int fpid = fork();
  if(fpid < 0)
    fail("concurrent fsck fork failed");
  if(fpid == 0){
    int rc = fsck("ext2", 2);
    exit((rc >= 0) ? 0 : 1);
  }
  int mpid = fork();
  if(mpid < 0)
    fail("concurrent fat32 worker fork failed");
  if(mpid == 0)
    exit(async_rw_worker("/fd_m_fat32/during_fsck", 0x99, 12288));

  // Root xv6fs I/O while ext2 fsck and fat32 I/O are in flight
  if(async_rw_worker("/fd_fsck_root", 0x77, 8192) != 0)
    fail("root xv6fs I/O failed during concurrent ext2 fsck");
  unlink("/fd_fsck_root");

  for(int k = 0; k < 2; k++){
    int st = -1;
    if(wait(&st) <= 0 || st != 0)
      fail("concurrent fsck or fat32 worker failed");
  }
  unlink("/fd_m_fat32/during_fsck");

  // Remount ext2 cleanly to clean up killme and verify filesystem health
  if(mount("ext2", "/fd_m_ext2", 2) != 0)
    fail("post-fsck remount ext2 failed");
  unlink("/fd_m_ext2/killme");
  if(umount("/fd_m_ext2") != 0)
    fail("final umount ext2 failed");
  if(umount("/fd_m_fat32") != 0)
    fail("final umount fat32 failed");
  unlink("/fd_m_ext2");
  unlink("/fd_m_fat32");

  printf("OK\n");
  printf("fdtest: ASYNC_VFS_CONCURRENCY_OK=%d\n", verified_bytes);
}

int
main(void)
{
  printf("=== fdtest: microkernel centralized-vfsd FD suite ===\n");
  test_lowest_fd_and_redir();
  test_shared_offset_dup_and_fork();
  test_fork_parent_immediate_exit();
  test_pipe_eof_crash_and_streaming();
  test_unlinkopen_crash_and_badptr();
  test_privilege_isolation();
  test_async_vfs_concurrency();
  printf("ALL FDTESTS PASSED [TOKEN:FD_CENTRAL_VFSD_OK_9481]\n");
  exit(0);
}

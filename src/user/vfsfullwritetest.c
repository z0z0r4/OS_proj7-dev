// SPDX-License-Identifier: BSD-2-Clause
//
// V1-B: real vfsd blocked pipe-writer failure isolation and recovery test.
//
// Each round fills a subject pipe to PIPESIZE bytes, forks one direct child
// that closes its read end and blocks writing one more byte through the current
// vfsd, kills vfsd, checks that the child's write returns -1 and the child
// exits with the agreed success code, waits for init to start a fresh vfsd,
// restores stdio, verifies old descriptors are gone from the new instance, and
// exercises a fresh pipe and root-volume file operations.
//
// The full-pipe state is established deterministically by the parent holding
// both pipe ends without reading and observing write(..., PIPESIZE) == PIPESIZE.
// However, whether the child has actually entered vfsd's WAIT_PIPE_WRITE
// waiter is NOT directly observable: ready handshake, settle ticks, and the VFS
// barrier are probabilistic scheduling synchronization only. A child write that
// returns -1 is not a strict proof of internal waiter state; it could also come
// from a request submitted after vfsd death or rejected by the new vfsd. This
// test is an integration test, not a strict internal waiter-state proof.

#include "kernel/types.h"
#include "include/fcntl.h"
#include "include/file.h"
#include "include/fs_param.h"
#include "user/user.h"

#define VFSFULLWRITE_ROUNDS          3
#define VFSFULLWRITE_SPACING_TICKS  60
#define VFSFULLWRITE_SETTLE_TICKS    5
#define VFSFULLWRITE_WAIT_ITERS    100

#define CHILD_OK               0
#define CHILD_ERR_CLOSE       20
#define CHILD_ERR_PROBE       21
#define CHILD_ERR_PROBE_CLOSE 22
#define CHILD_ERR_READY       23
#define CHILD_ERR_WRITE       24

enum parent_state {
  PSTATE_LIVE = 0,       // A: before kill, stdio valid
  PSTATE_STALE_WAIT,     // B: kill issued, stdio stale
  PSTATE_RECOVERING,     // C: new vfsd found, stdio not yet restored
  PSTATE_READY,          // D: new vfsd active, stdio restored
};

struct round_ctx {
  enum parent_state state;
  int round;
  int old_pid;
  int new_pid;
  int child_pid;
  int child_reaped;
  int child_wstatus;
  int subject_rfd;
  int subject_wfd;
  int ready_rfd;
  int ready_wfd;
  int new_rfd;
  int new_wfd;
  int file_fd;
  int file_created;
  const char *file_path;
};

static int stdio_stale;

static const char *round_paths[VFSFULLWRITE_ROUNDS] = {
  "/v1b_r0",
  "/v1b_r1",
  "/v1b_r2",
};

static int restore_stdio(void);
static void fail_live(struct round_ctx *rc, const char *msg)
  __attribute__((noreturn));
static void fail_ready(struct round_ctx *rc, const char *msg)
  __attribute__((noreturn));
static void run_child(int subject_rfd, int subject_wfd,
                      int ready_rfd, int ready_wfd)
  __attribute__((noreturn));

static void
init_round_ctx(struct round_ctx *rc, int round)
{
  rc->state = PSTATE_LIVE;
  rc->round = round;
  rc->old_pid = -1;
  rc->new_pid = -1;
  rc->child_pid = -1;
  rc->child_reaped = 0;
  rc->child_wstatus = -1;
  rc->subject_rfd = -1;
  rc->subject_wfd = -1;
  rc->ready_rfd = -1;
  rc->ready_wfd = -1;
  rc->new_rfd = -1;
  rc->new_wfd = -1;
  rc->file_fd = -1;
  rc->file_created = 0;
  rc->file_path = round_paths[round];
}

// Close an owned descriptor and invalidate its slot so cleanup cannot close
// it a second time. Standard streams are never owned by these fields.
static int
close_owned_fd(int *fd)
{
  int f = *fd;

  *fd = -1;
  if(f < 0)
    return 0;
  if(f <= 2)
    return -1;
  return close(f);
}

static void
cleanup_child_force(struct round_ctx *rc)
{
  int st = -1;
  int w;

  if(rc->child_pid <= 0 || rc->child_reaped)
    return;
  kill(rc->child_pid);
  w = wait(&st);
  if(w == rc->child_pid){
    rc->child_wstatus = st;
    rc->child_reaped = 1;
  }
}

static void
cleanup_live_fds(struct round_ctx *rc)
{
  (void)close_owned_fd(&rc->subject_rfd);
  (void)close_owned_fd(&rc->subject_wfd);
  (void)close_owned_fd(&rc->ready_rfd);
  (void)close_owned_fd(&rc->ready_wfd);
}

static void
cleanup_new_fds(struct round_ctx *rc)
{
  (void)close_owned_fd(&rc->new_rfd);
  (void)close_owned_fd(&rc->new_wfd);
  (void)close_owned_fd(&rc->file_fd);
  if(rc->file_created && rc->file_path != 0){
    if(unlink(rc->file_path) == 0){
      rc->file_created = 0;
      rc->file_path = 0;
    }
  }
}

// State A: vfsd has not been killed, so stdio is still valid.
static void
fail_live(struct round_ctx *rc, const char *msg)
{
  rc->state = PSTATE_LIVE;
  cleanup_child_force(rc);
  cleanup_live_fds(rc);
  printf("vfsfullwritetest: FAIL: round %d: %s\n", rc->round + 1, msg);
  exit(1);
}

// State D: a new vfsd is active and stdio has been restored.
static void
fail_ready(struct round_ctx *rc, const char *msg)
{
  rc->state = PSTATE_READY;
  cleanup_new_fds(rc);
  if(stdio_stale)
    exit(1);
  printf("vfsfullwritetest: FAIL: round %d: %s\n", rc->round + 1, msg);
  exit(1);
}

// After vfsd dies, this process's descriptors lived in the old instance.
// Reopen the console on a fresh instance and require the standard streams to
// land on 0, 1, and 2 respectively.
static int
restore_stdio(void)
{
  int fd;
  int d1;
  int d2;

  close(0);
  close(1);
  close(2);

  fd = open("console", O_RDWR);
  if(fd < 0){
    mknod("console", CONSOLE, 0);
    fd = open("console", O_RDWR);
  }
  if(fd != 0)
    return -1;

  d1 = dup(0);
  if(d1 != 1)
    return -1;
  d2 = dup(0);
  if(d2 != 2)
    return -1;

  stdio_stale = 0;
  return 0;
}

static int
wait_restart_quiet(int old_pid)
{
  for(int i = 0; i < VFSFULLWRITE_WAIT_ITERS; i++){
    int pid = findpid("vfsd");
    if(pid > 0 && pid != old_pid)
      return pid;
    pause(1);
  }
  return -1;
}

static void
run_child(int subject_rfd, int subject_wfd, int ready_rfd, int ready_wfd)
{
  char c = 'W';
  int probe;
  int r;

  if(close(ready_rfd) < 0)
    exit(CHILD_ERR_CLOSE);
  if(close(subject_rfd) < 0)
    exit(CHILD_ERR_CLOSE);

  // This only rules out an initially invalid descriptor; it does not show
  // that the subsequent write is submitted or reaches a vfsd waiter.
  probe = dup(subject_wfd);
  if(probe < 0)
    exit(CHILD_ERR_PROBE);
  if(close(probe) < 0)
    exit(CHILD_ERR_PROBE_CLOSE);

  if(write(ready_wfd, "R", 1) != 1)
    exit(CHILD_ERR_READY);

  // The parent filled the subject pipe to PIPESIZE and holds both ends
  // without reading. Only write() returning -1 is the agreed success result.
  r = write(subject_wfd, &c, 1);
  if(r == -1)
    exit(CHILD_OK);
  exit(CHILD_ERR_WRITE);
}

static int
pipe_pair_valid(int p[2])
{
  return p[0] > 2 && p[1] > 2 && p[0] != p[1];
}

static void
discard_pipe_pair(int p[2])
{
  if(p[0] > 2)
    close(p[0]);
  if(p[1] > 2 && p[1] != p[0])
    close(p[1]);
}

// State A pipe creation: on failure close any partially owned pair once and
// report while stdio is still valid.
static void
create_pipe_pair(int *rfd, int *wfd, struct round_ctx *rc, const char *msg)
{
  int p[2] = {-1, -1};

  if(pipe(p) < 0){
    discard_pipe_pair(p);
    fail_live(rc, msg);
  }
  if(!pipe_pair_valid(p)){
    discard_pipe_pair(p);
    fail_live(rc, "pipe returned invalid descriptors");
  }
  *rfd = p[0];
  *wfd = p[1];
}

static int
old_fd_is_invalid(int old_fd)
{
  int probe = dup(old_fd);
  if(probe < 0)
    return 1;
  close(probe);
  return 0;
}

static void
verify_old_fds_invalid(struct round_ctx *rc, int old_subject_rfd,
                       int old_subject_wfd, int old_ready_rfd,
                       int old_ready_wfd)
{
  if(!old_fd_is_invalid(old_subject_rfd))
    fail_ready(rc, "old subject read fd unexpectedly valid in new vfsd");
  if(!old_fd_is_invalid(old_subject_wfd))
    fail_ready(rc, "old subject write fd unexpectedly valid in new vfsd");
  if(!old_fd_is_invalid(old_ready_rfd))
    fail_ready(rc, "old ready read fd unexpectedly valid in new vfsd");
  if(!old_fd_is_invalid(old_ready_wfd))
    fail_ready(rc, "old ready write fd unexpectedly valid in new vfsd");
}

static void
test_new_pipe(struct round_ctx *rc)
{
  int p[2] = {-1, -1};
  char c = 0;

  if(pipe(p) < 0){
    discard_pipe_pair(p);
    fail_ready(rc, "new pipe creation failed");
  }
  if(!pipe_pair_valid(p)){
    discard_pipe_pair(p);
    fail_ready(rc, "new pipe returned invalid descriptors");
  }
  rc->new_rfd = p[0];
  rc->new_wfd = p[1];

  if(write(rc->new_wfd, "B", 1) != 1)
    fail_ready(rc, "new pipe write failed");
  if(read(rc->new_rfd, &c, 1) != 1 || c != 'B')
    fail_ready(rc, "new pipe read mismatch");
  if(close_owned_fd(&rc->new_rfd) < 0)
    fail_ready(rc, "new pipe read close failed");
  if(close_owned_fd(&rc->new_wfd) < 0)
    fail_ready(rc, "new pipe write close failed");
}

static void
test_root_file(struct round_ctx *rc)
{
  char buf[3] = {0, 0, 0};
  const char *path = rc->file_path;
  const char *unlink_path;
  int fd;

  if(path == 0)
    fail_ready(rc, "missing root file path");

  fd = open(path, O_CREATE | O_RDWR | O_TRUNC);
  if(fd < 0)
    fail_ready(rc, "root file create open failed");
  rc->file_fd = fd;
  rc->file_created = 1;

  if(write(rc->file_fd, "V1B", 3) != 3)
    fail_ready(rc, "root file write failed");
  if(close_owned_fd(&rc->file_fd) < 0)
    fail_ready(rc, "root file write close failed");

  fd = open(path, O_RDONLY);
  if(fd < 0)
    fail_ready(rc, "root file reopen failed");
  rc->file_fd = fd;

  if(read(rc->file_fd, buf, 3) != 3 ||
     buf[0] != 'V' || buf[1] != '1' || buf[2] != 'B')
    fail_ready(rc, "root file read mismatch");
  if(close_owned_fd(&rc->file_fd) < 0)
    fail_ready(rc, "root file read close failed");

  unlink_path = rc->file_path;
  if(unlink(unlink_path) < 0)
    fail_ready(rc, "root file unlink failed");
  rc->file_created = 0;
  rc->file_path = 0;
}

static void
run_round(int round)
{
  struct round_ctx rc;
  char fill[PIPESIZE];
  int old_subject_rfd;
  int old_subject_wfd;
  int old_ready_rfd;
  int old_ready_wfd;
  int barrier_fd;
  int wpid;
  int wstatus = -1;
  int new_pid;
  int nr;
  char c = 0;

  init_round_ctx(&rc, round);

  if(pause(VFSFULLWRITE_SPACING_TICKS) < 0)
    fail_live(&rc, "spacing pause failed");

  rc.old_pid = findpid("vfsd");
  if(rc.old_pid <= 0)
    fail_live(&rc, "failed to find current vfsd");

  create_pipe_pair(&rc.subject_rfd, &rc.subject_wfd, &rc,
                   "subject pipe creation failed");

  for(int i = 0; i < PIPESIZE; i++)
    fill[i] = (char)('A' + (i % 26));
  if(write(rc.subject_wfd, fill, PIPESIZE) != PIPESIZE)
    fail_live(&rc, "subject pipe fill write did not write PIPESIZE");

  create_pipe_pair(&rc.ready_rfd, &rc.ready_wfd, &rc,
                   "ready pipe creation failed");

  rc.child_pid = fork();
  if(rc.child_pid < 0){
    rc.child_pid = -1;
    fail_live(&rc, "fork failed");
  }
  if(rc.child_pid == 0)
    run_child(rc.subject_rfd, rc.subject_wfd, rc.ready_rfd, rc.ready_wfd);

  old_ready_wfd = rc.ready_wfd;
  if(close_owned_fd(&rc.ready_wfd) < 0)
    fail_live(&rc, "parent close ready write fd failed");

  nr = read(rc.ready_rfd, &c, 1);
  if(nr != 1 || c != 'R')
    fail_live(&rc, "ready handshake failed");

  if(pause(VFSFULLWRITE_SETTLE_TICKS) < 0)
    fail_live(&rc, "settle pause failed");

  // Synchronous round-trip to the old vfsd; readiness/settling does not
  // observe or establish any internal WAIT_PIPE_WRITE waiter state.
  barrier_fd = dup(0);
  if(barrier_fd < 0)
    fail_live(&rc, "VFS barrier dup failed");
  if(close(barrier_fd) < 0)
    fail_live(&rc, "VFS barrier close failed");

  if(findpid("vfsd") != rc.old_pid)
    fail_live(&rc, "vfsd changed before kill");

  if(kill(rc.old_pid) < 0)
    fail_live(&rc, "kill vfsd failed");

  stdio_stale = 1;
  rc.state = PSTATE_STALE_WAIT;

  wpid = wait(&wstatus);
  if(wpid == rc.child_pid){
    rc.child_reaped = 1;
    rc.child_wstatus = wstatus;
  }

  new_pid = wait_restart_quiet(rc.old_pid);
  if(new_pid < 0){
    cleanup_child_force(&rc);
    exit(1);
  }
  rc.new_pid = new_pid;

  rc.state = PSTATE_RECOVERING;
  if(restore_stdio() < 0)
    exit(1);
  rc.state = PSTATE_READY;

  if(!rc.child_reaped)
    cleanup_child_force(&rc);

  if(wpid != rc.child_pid)
    fail_ready(&rc, "wait did not return test child pid");
  if(rc.child_wstatus != CHILD_OK)
    fail_ready(&rc, "child did not observe write returning -1");

  // old fds stay untouched after this point; never close these numbers,
  // because the new instance can reuse them for new objects.
  old_subject_rfd = rc.subject_rfd;
  old_subject_wfd = rc.subject_wfd;
  old_ready_rfd = rc.ready_rfd;
  rc.subject_rfd = -1;
  rc.subject_wfd = -1;
  rc.ready_rfd = -1;

  verify_old_fds_invalid(&rc, old_subject_rfd, old_subject_wfd,
                         old_ready_rfd, old_ready_wfd);

  test_new_pipe(&rc);
  test_root_file(&rc);

  printf("  round %d: vfsd %d -> %d ok\n", rc.round + 1,
         rc.old_pid, new_pid);
}

int
main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;

  printf("=== vfsfullwritetest: start (rounds=%d) ===\n",
         VFSFULLWRITE_ROUNDS);
  for(int r = 0; r < VFSFULLWRITE_ROUNDS; r++)
    run_round(r);
  printf("vfsfullwritetest: ALL_OK\n");
  exit(0);
}

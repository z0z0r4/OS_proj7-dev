// init: The initial user-level program

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/spinlock.h"
#include "kernel/sleeplock.h"
#include "kernel/fs.h"
#include "kernel/file.h"
#include "kernel/ipc.h"
#include "kernel/devdrv.h"
#include "kernel/cons_abi.h"
#include "user/user.h"
#include "kernel/fcntl.h"

#define CAP_CTRD   0
#define PERM_READ  (1UL << 0)

char *argv[] = { "sh", 0 };

// Stage 3B runtime tests. Test A runs before the first consdrvd start, while
// the UART route is guaranteed inactive. Test B runs after the first
// successful PING, while consdrvd's route is active. Both run before the
// console is registered, so they report through exit statuses and are printed
// once init has opened the console.
static int irq_a_status = -1;
static int irq_b_status = -1;
static int irq_b_done = 0;

// Run the unauthorized-bind test in an ordinary fork child. The child holds
// an exact CAP_R on a temporary endpoint but has no IRQ authority. Exit codes:
// 0 = EIPC_PERM as expected, 1 = EIPC_BUSY (route was not idle),
// 2 = EIPC_OK (authority gate failed), 3 = any other error.
static int
irq_test_a(void)
{
  struct dev_info info;
  if(devinfo(DEV_ID_UART0, &info) < 0)
    return -1;

  int ep = ipc_ep_create();
  if(ep < 0)
    return -2;

  int cap = ipc_cap_mint(ep, CAP_R, 0);
  if(cap < 0){
    ipc_close(ep);
    return -3;
  }

  int pid = fork();
  if(pid < 0){
    ipc_close(cap);
    ipc_close(ep);
    return -4;
  }
  if(pid == 0){
    int r = irq_bind(info.irq, cap, 1);
    if(r == EIPC_PERM)
      exit(0);
    if(r == EIPC_BUSY)
      exit(1);
    if(r == EIPC_OK)
      exit(2);
    exit(3);
  }

  int st = -1;
  int wpid = wait(&st);
  // Closing the last CAP_R (if bind unexpectedly succeeded) makes
  // ipc_close_slot() detach the external source and tear the route down.
  ipc_close(cap);
  ipc_close(ep);

  if(wpid != pid)
    return -5;
  return st;
}

// Run the management-isolation test in an ordinary fork child that inherited
// init's temporary CAP_R on consdrvd's endpoint (same endpoint and
// generation). Exit codes are non-overlapping bit flags.
static int
irq_test_b(int cap, int irq)
{
  int pid = fork();
  if(pid < 0)
    return -1;

  if(pid == 0){
    if(irq_ack(irq, cap) != EIPC_PERM)
      exit(1);
    if(irq_enable(irq, cap) != EIPC_PERM)
      exit(2);
    if(irq_disable(irq, cap) != EIPC_PERM)
      exit(4);
    if(procdump() != -1)
      exit(8);
    if(irq_bind(irq, cap, 1) != EIPC_BUSY)
      exit(16);
    if(irq_unbind(irq, cap) != EIPC_PERM)
      exit(32);
    exit(0);
  }

  int st = -1;
  int wpid = wait(&st);
  if(wpid != pid)
    return -2;
  return st;
}

static int
start_consdrvd(void)
{
  // Resolve the architecture-specific UART IRQ from devinfo; never hardcode
  // the IRQ number (RISC-V and LoongArch differ).
  struct dev_info info;
  if(devinfo(DEV_ID_UART0, &info) < 0)
    return -1;

  int ep = ipc_ep_create();
  if(ep < 0)
    return -1;

  int srv_cap = ipc_cap_mint(ep, CAP_R, 0);
  int cli_cap = ipc_cap_mint(ep, CAP_W, 0);
  if(srv_cap < 0 || cli_cap < 0){
    if(srv_cap >= 0) ipc_close(srv_cap);
    if(cli_cap >= 0) ipc_close(cli_cap);
    ipc_close(ep);
    return -1;
  }

  // The kernel copies exactly srv_cap into the service child and grants it
  // exclusive UART0 IRQ authority. Only initproc may call this.
  int pid = service_fork(srv_cap, info.irq);
  if(pid < 0){
    ipc_close(srv_cap);
    ipc_close(cli_cap);
    ipc_close(ep);
    return -1;
  }
  if(pid == 0){
    // service_fork() copied only srv_cap; ep and cli_cap were never
    // inherited by this child, so there is nothing to close here.
    // Ensure consdrvd never inherits console FDs (prevents self-IPC deadlock).
    close(0);
    close(1);
    close(2);
    char cap_str[4];
    int n = 0;
    if(srv_cap >= 10)
      cap_str[n++] = '0' + (srv_cap / 10);
    cap_str[n++] = '0' + (srv_cap % 10);
    cap_str[n] = 0;
    char *cargv[] = { "consdrvd", cap_str, 0 };
    exec("/boot/consdrvd", cargv);
    exit(1);
  }

  ipc_close(ep);

  // Wait until consdrvd completes dvmmap + irq_bind + irq_enable + IER setup.
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = CONS_OP_PING;
  if(ipc_call(cli_cap, &req, &resp) != EIPC_OK || resp.status != 0){
    ipc_close(cli_cap);
    ipc_close(srv_cap);
    kill(pid);
    return -1;
  }

  // Stage 3B Test B, first start only: keep srv_cap across the ordinary fork
  // so the test child inherits a CAP_R on the exact endpoint/generation that
  // consdrvd's active route uses. It still has no IRQ authority.
  if(!irq_b_done){
    irq_b_done = 1;
    irq_b_status = irq_test_b(srv_cap, info.irq);
  }
  ipc_close(srv_cap);
  if(irq_b_status != 0){
    ipc_close(cli_cap);
    kill(pid);
    return -1;
  }

  // The denied operations must not have disturbed the active route.
  memset(&req, 0, sizeof(req));
  req.tag = CONS_OP_PING;
  if(ipc_call(cli_cap, &req, &resp) != EIPC_OK || resp.status != 0){
    ipc_close(cli_cap);
    kill(pid);
    return -1;
  }

  if(dev_register(CONSOLE, cli_cap) < 0){
    ipc_close(cli_cap);
    kill(pid);
    return -1;
  }
  ipc_close(cli_cap);
  return pid;
}

static void
start_ctrd_daemon(void)
{
  int ep = ipc_ep_create();
  if(ep < 0){
    printf("init: ipc_ep_create failed\n");
    return;
  }

  // 派生只读接收能力给 ctrd 守护进程
  int srv_cap = ipc_cap_mint(ep, CAP_R, 0);
  int pid = fork();
  if(pid < 0){
    printf("init: fork ctrd failed\n");
    ipc_close(srv_cap);
    ipc_close(ep);
    return;
  }
  if(pid == 0){
    ipc_close(ep); // 守护进程不能保留全权主能力
    char cap_str[4];
    cap_str[0] = '0' + srv_cap;
    cap_str[1] = 0;
    char *dargv[] = { "ctrd", cap_str, 0 };
    exec("ctrd", dargv);
    printf("init: exec ctrd failed\n");
    exit(1);
  }
  ipc_close(srv_cap);

  // 把降权后的只读客户端能力精准落到槽位 0
  int tmp_grant = ipc_cap_mint(ep, CAP_W | CAP_GRANT, 0);
  ipc_close(ep); // 释放槽位 0，并丢弃全权主能力
  int cli_cap = ipc_cap_mint(tmp_grant, CAP_W, PERM_READ);
  ipc_close(tmp_grant);

  if(cli_cap != CAP_CTRD)
    printf("init: warning: ctrd client cap landed on %d instead of %d\n",
           cli_cap, CAP_CTRD);
}

int
main(void)
{
  int pid, wpid, cons_pid;

  // Test A must run before the first service start so the UART route is idle.
  irq_a_status = irq_test_a();

  cons_pid = start_consdrvd();
  if(cons_pid < 0)
    exit(1);

  if(open("console", O_RDWR) < 0){
    mknod("console", CONSOLE, 0);
    open("console", O_RDWR);
  }
  dup(0);  // stdout
  dup(0);  // stderr

  printf("init: IRQ auth test A: %s\n", irq_a_status == 0 ? "PASS" : "FAIL");
  printf("init: IRQ auth test B: %s\n", irq_b_status == 0 ? "PASS" : "FAIL");
  printf("init: consdrvd pid=%d\n", cons_pid);
  if(irq_a_status != 0 || irq_b_status != 0)
    exit(1);

  start_ctrd_daemon();

  for(;;){
    if(cons_pid < 0)
      cons_pid = start_consdrvd();
    printf("init: starting sh\n");
    pid = fork();
    if(pid < 0){
      printf("init: fork failed\n");
      exit(1);
    }
    if(pid == 0){
      exec("sh", argv);
      printf("init: exec sh failed\n");
      exit(1);
    }

    for(;;){
      // this call to wait() returns if the shell exits,
      // consdrvd exits, or a parentless process exits.
      wpid = wait((int *) 0);
      if(wpid == cons_pid){
        // Console driver exited; respawn and re-register immediately.
        // Test B does not run again on this path.
        cons_pid = start_consdrvd();
        if(cons_pid > 0)
          printf("init: consdrvd pid=%d\n", cons_pid);
      } else if(wpid == pid){
        // the shell exited; restart it.
        break;
      } else if(wpid < 0){
        printf("init: wait returned an error\n");
        exit(1);
      } else {
        // it was a parentless process; do nothing.
      }
    }
  }
}

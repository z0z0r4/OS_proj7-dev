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

char *argv[] = { "sh", 0 };

static void
fmt_int(int val, char *buf)
{
  int n = 0;
  if(val >= 10)
    buf[n++] = '0' + (val / 10);
  buf[n++] = '0' + (val % 10);
  buf[n] = '\0';
}

static int
start_consdrvd(void)
{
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

  int pid = fork_svc();
  if(pid < 0){
    ipc_close(srv_cap);
    ipc_close(cli_cap);
    ipc_close(ep);
    return -1;
  }
  if(pid == 0){
    ipc_close(ep);
    ipc_close(cli_cap);
    close(0);
    close(1);
    close(2);
    char cap_str[4];
    fmt_int(srv_cap, cap_str);
    char *cargv[] = { "consdrvd", cap_str, 0 };
    exec("/boot/consdrvd", cargv);
    exit(1);
  }

  ipc_close(srv_cap);
  ipc_close(ep);
  if(irq_grant(pid, info.irq) < 0){
    ipc_close(cli_cap);
    kill(pid);
    return -1;
  }

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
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

int
main(void)
{
  int pid, wpid;

  if(start_consdrvd() < 0)
    exit(1);

  if(open("console", O_RDWR) < 0){
    mknod("console", CONSOLE, 0);
    open("console", O_RDWR);
  }
  dup(0);
  dup(0);

  for(;;){
    printf("init: starting sh\n");
    pid = fork();
    if(pid < 0)
      exit(1);
    if(pid == 0){
      exec("sh", argv);
      exit(1);
    }
    for(;;){
      wpid = wait((int *) 0);
      if(wpid == pid)
        break;
      if(wpid < 0)
        exit(1);
    }
  }
}

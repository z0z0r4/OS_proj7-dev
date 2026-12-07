// init: Bootstraps microkernel services (uartd, consoled, virtio_diskd, vfsd)
// and launches the interactive shell.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/spinlock.h"
#include "kernel/sleeplock.h"
#include "kernel/fs.h"
#include "kernel/file.h"
#include "kernel/ipc.h"
#include "kernel/devdrv.h"
#include "kernel/uart_abi.h"
#include "kernel/console_abi.h"
#include "kernel/vfs_abi.h"
#include "kernel/blk_abi.h"
#include "kernel/kfs_tmp.h"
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

static void
close_all_except(int k0, int k1, int k2)
{
  for(int i = 0; i < NOIPC; i++){
    if(i != k0 && i != k1 && i != k2)
      ipc_close(i);
  }
}

static int
wait_service_ping(int cli_cap, uint64 ping_op)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = ping_op;
  if(ipc_call(cli_cap, &req, &resp) != EIPC_OK || resp.status != 0)
    return -1;
  return 0;
}

static int
place_cap_at_slot(int grant_cap, uint32 rights, uint64 badge, int target_slot)
{
  int tmp[NOIPC];
  int ntmp = 0;
  int landed = -1;

  for(int i = 0; i < NOIPC; i++){
    int c = ipc_cap_mint(grant_cap, rights, badge);
    if(c < 0)
      break;
    if(c == target_slot){
      landed = c;
      break;
    }
    tmp[ntmp++] = c;
  }

  for(int i = 0; i < ntmp; i++)
    ipc_close(tmp[i]);

  return landed;
}

static int
bootstrap_core_services(void)
{
  struct dev_info uart_info;
  struct dev_info blk_info;
  if(devinfo(DEV_ID_UART0, &uart_info) < 0)
    return -1;
  if(devinfo(DEV_ID_BLK0, &blk_info) < 0)
    return -1;

  int uart_ep = ipc_ep_create();
  int console_ep = ipc_ep_create();
  int blk_ep = ipc_ep_create();
  int vfs_ep = ipc_ep_create();
  if(uart_ep < 0 || console_ep < 0 || blk_ep < 0 || vfs_ep < 0)
    return -1;

  // 1. Spawn uartd (/boot/uartd <recv_cap> <console_notify_cap>)
  int uart_srv = ipc_cap_mint(uart_ep, CAP_R, 0);
  int console_notify = ipc_cap_mint(console_ep, CAP_W, 0);
  int uart_cli = ipc_cap_mint(uart_ep, CAP_W, 0);
  if(uart_srv < 0 || console_notify < 0 || uart_cli < 0)
    return -1;

  int pid = fork_svc();
  if(pid < 0)
    return -1;
  if(pid == 0){
    close_all_except(uart_srv, console_notify, -1);
    char s0[4], s1[4];
    fmt_int(uart_srv, s0);
    fmt_int(console_notify, s1);
    char *uargv[] = { "uartd", s0, s1, 0 };
    exec("/boot/uartd", uargv);
    exit(1);
  }
  ipc_close(uart_srv);
  ipc_close(console_notify);
  ipc_close(uart_ep);
  if(irq_grant(pid, uart_info.irq) < 0)
    return -1;
  if(wait_service_ping(uart_cli, UART_OP_PING) < 0)
    return -1;

  // 2. Spawn consoled (/boot/consoled <recv_cap> <uart_cli> <vfs_notify>)
  int console_srv = ipc_cap_mint(console_ep, CAP_R, 0);
  int vfs_notify = ipc_cap_mint(vfs_ep, CAP_W, 0);
  int console_cli = ipc_cap_mint(console_ep, CAP_W, 0);
  if(console_srv < 0 || vfs_notify < 0 || console_cli < 0)
    return -1;

  pid = fork_svc();
  if(pid < 0)
    return -1;
  if(pid == 0){
    close_all_except(console_srv, uart_cli, vfs_notify);
    char s0[4], s1[4], s2[4];
    fmt_int(console_srv, s0);
    fmt_int(uart_cli, s1);
    fmt_int(vfs_notify, s2);
    char *cargv[] = { "consoled", s0, s1, s2, 0 };
    exec("/boot/consoled", cargv);
    exit(1);
  }
  ipc_close(console_srv);
  ipc_close(uart_cli);
  ipc_close(vfs_notify);
  ipc_close(console_ep);
  if(wait_service_ping(console_cli, CONSOLE_OP_PING) < 0)
    return -1;

  // 3. Spawn virtio_diskd (/boot/virtio_diskd <recv_cap> <dev_id>) on DEV_ID_BLK0
  int blk_srv = ipc_cap_mint(blk_ep, CAP_R, 0);
  int blk_cli = ipc_cap_mint(blk_ep, CAP_W, BLK_VOL_RAW);
  if(blk_srv < 0 || blk_cli < 0)
    return -1;

  pid = fork_svc();
  if(pid < 0)
    return -1;
  if(pid == 0){
    close_all_except(blk_srv, -1, -1);
    char s0[4], s1[4];
    fmt_int(blk_srv, s0);
    fmt_int(DEV_ID_BLK0, s1);
    char *bargv[] = { "virtio_diskd", s0, s1, 0 };
    exec("/boot/virtio_diskd", bargv);
    exit(1);
  }
  ipc_close(blk_srv);
  ipc_close(blk_ep);
  if(irq_grant(pid, blk_info.irq) < 0)
    return -1;
  if(wait_service_ping(blk_cli, BLK_OP_PING) < 0)
    return -1;
  // Bind transitional bio.c -> virtio_diskd bridge and run root fsinit()
  // (superblock + WAL crash recovery) now that DEV_ID_BLK0 is live.
  if(kfs_cmd(KFS_BIND_BLK, blk_cli, 0, 0, 0) < 0)
    return -1;
  ipc_close(blk_cli);

  // 4. Spawn vfsd (/boot/vfsd <recv_cap> <hook_cap> <console_cli>)
  int vfs_srv = ipc_cap_mint(vfs_ep, CAP_R, 0);
  int vfs_hook = ipc_cap_mint(vfs_ep, CAP_W, 0);
  if(vfs_srv < 0 || vfs_hook < 0)
    return -1;

  pid = fork_svc();
  if(pid < 0)
    return -1;
  if(pid == 0){
    close_all_except(vfs_srv, vfs_hook, console_cli);
    char s0[4], s1[4], s2[4];
    fmt_int(vfs_srv, s0);
    fmt_int(vfs_hook, s1);
    fmt_int(console_cli, s2);
    char *vargv[] = { "vfsd", s0, s1, s2, 0 };
    exec("/boot/vfsd", vargv);
    exit(1);
  }
  ipc_close(vfs_srv);
  ipc_close(vfs_hook);
  ipc_close(console_cli);

  // Place inherited CAP_VFSD (CAP_W only, badge=0) into well-known slot CAP_VFSD (15).
  int vfs_cli = place_cap_at_slot(vfs_ep, CAP_W, 0, CAP_VFSD);
  ipc_close(vfs_ep);
  if(vfs_cli != CAP_VFSD)
    return -1;
  if(wait_service_ping(CAP_VFSD, VFS_OP_PING) < 0)
    return -1;

  close_all_except(CAP_VFSD, -1, -1);
  return 0;
}

int
main(void)
{
  int pid, wpid;

  if(bootstrap_core_services() < 0)
    exit(1);

  if(open("console", O_RDWR) < 0){
    mknod("console", CONSOLE, 0);
    open("console", O_RDWR);
  }
  dup(0);  // stdout
  dup(0);  // stderr

  for(;;){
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
      wpid = wait((int *) 0);
      if(wpid == pid){
        break;
      } else if(wpid < 0){
        printf("init: wait returned an error\n");
        exit(1);
      }
    }
  }
}

// init: Bootstraps microkernel services (uartd, consoled, virtio_diskd, xv6fsd,
// ext2d, fat32d, vfsd) with least-privilege capabilities and launches sh.

#include "kernel/types.h"
#include "include/stat.h"
#include "kernel/param.h"
#include "include/fs_param.h"
#include "include/fs.h"
#include "include/file.h"
#include "kernel/ipc.h"
#include "kernel/devdrv.h"
#include "abi/uart_abi.h"
#include "abi/console_abi.h"
#include "abi/vfs_abi.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/user.h"
#include "include/fcntl.h"

char *argv[] = { "sh", 0 };

static void
fmt_int(int val, char *buf)
{
  char tmp[12];
  int n = 0;
  if(val <= 0){
    buf[0] = '0';
    buf[1] = '\0';
    return;
  }
  while(val > 0){
    tmp[n++] = '0' + (val % 10);
    val /= 10;
  }
  for(int i = 0; i < n; i++)
    buf[i] = tmp[n - 1 - i];
  buf[n] = '\0';
}

static int
should_keep_cap(int slot, const int *keep, int nkeep)
{
  for(int i = 0; i < nkeep; i++){
    if(keep[i] == slot)
      return 1;
  }
  return 0;
}

static void
close_all_except_list(const int *keep, int nkeep)
{
  for(int i = 0; i < NOIPC; i++){
    if(!should_keep_cap(i, keep, nkeep))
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

// Spawn a PFLAG_SERVICE process running path with integer argv[1..nargs],
// retaining only capability slots in keep[0..nkeep-1] in the child.
#define SVC_MAX_KEEP   8
#define SVC_MAX_ARGS   8
#define SVC_INT_BUFSZ 12

static int
spawn_service(const char *path, const char *name,
              const int *keep, int nkeep,
              const int *args, int nargs)
{
  if(nargs < 0 || nargs > SVC_MAX_ARGS || nkeep < 0 || nkeep > SVC_MAX_KEEP)
    return -1;
  int pid = fork_svc();
  if(pid < 0)
    return -1;
  if(pid == 0){
    close_all_except_list(keep, nkeep);
    char bufs[SVC_MAX_ARGS][SVC_INT_BUFSZ];
    char *sargv[SVC_MAX_ARGS + 2];
    sargv[0] = (char *)name;
    for(int i = 0; i < nargs; i++){
      fmt_int(args[i], bufs[i]);
      sargv[i + 1] = bufs[i];
    }
    sargv[nargs + 1] = 0;
    exec(path, sargv);
    exit(1);
  }
  return pid;
}

// Start uartd (/boot/uartd <recv_cap> <console_notify_cap>).
// Consumes uart_ep; returns client send cap uart_cli or -1 on error.
static int
start_uartd(int uart_ep, int console_ep)
{
  struct dev_info uart_info;
  if(devinfo(DEV_ID_UART0, &uart_info) < 0)
    return -1;

  int uart_srv = ipc_cap_mint(uart_ep, CAP_R, 0);
  int console_notify = ipc_cap_mint(console_ep, CAP_W, 0);
  int uart_cli = ipc_cap_mint(uart_ep, CAP_W, 0);
  ipc_close(uart_ep);
  if(uart_srv < 0 || console_notify < 0 || uart_cli < 0)
    return -1;

  int args[2] = { uart_srv, console_notify };
  int pid = spawn_service("/boot/uartd", "uartd", args, 2, args, 2);
  ipc_close(uart_srv);
  ipc_close(console_notify);
  if(pid < 0 || irq_grant(pid, uart_info.irq) < 0 ||
     wait_service_ping(uart_cli, UART_OP_PING) < 0)
    return -1;

  return uart_cli;
}

// Start consoled (/boot/consoled <recv_cap> <uart_cli> <vfs_notify>).
// Consumes console_ep and uart_cli; writes client send caps for vfsd and xv6fsd.
static int
start_consoled(int console_ep, int uart_cli, int vfs_ep,
               int *console_vfs_out, int *console_xv6_out)
{
  int console_srv = ipc_cap_mint(console_ep, CAP_R, 0);
  int vfs_notify = ipc_cap_mint(vfs_ep, CAP_W, 0);
  int console_vfs = ipc_cap_mint(console_ep, CAP_W, 0);
  int console_xv6 = ipc_cap_mint(console_ep, CAP_W, 0);
  ipc_close(console_ep);
  if(console_srv < 0 || vfs_notify < 0 || console_vfs < 0 || console_xv6 < 0)
    return -1;

  int args[3] = { console_srv, uart_cli, vfs_notify };
  int pid = spawn_service("/boot/consoled", "consoled", args, 3, args, 3);
  ipc_close(console_srv);
  ipc_close(uart_cli);
  ipc_close(vfs_notify);
  if(pid < 0 || wait_service_ping(console_vfs, CONSOLE_OP_PING) < 0)
    return -1;

  *console_vfs_out = console_vfs;
  *console_xv6_out = console_xv6;
  return 0;
}

// Start virtio_diskd (/boot/virtio_diskd <recv_cap> <dev_id>) on DEV_ID_BLK0,
// and mint partition-isolated volume send caps for xv6fsd, ext2d, and fat32d.
static int
start_virtio_diskd(int blk_ep, int *blk_xv6_out, int *blk_ext2_out, int *blk_fat32_out)
{
  struct dev_info blk_info;
  if(devinfo(DEV_ID_BLK0, &blk_info) < 0)
    return -1;

  int blk_srv = ipc_cap_mint(blk_ep, CAP_R, 0);
  int blk_xv6 = ipc_cap_mint(blk_ep, CAP_W, BLK_VOL_XV6);
  int blk_ext2 = ipc_cap_mint(blk_ep, CAP_W, BLK_VOL_EXT2);
  int blk_fat32 = ipc_cap_mint(blk_ep, CAP_W, BLK_VOL_FAT32);
  ipc_close(blk_ep);
  if(blk_srv < 0 || blk_xv6 < 0 || blk_ext2 < 0 || blk_fat32 < 0)
    return -1;

  int keep[1] = { blk_srv };
  int args[2] = { blk_srv, DEV_ID_BLK0 };
  int pid = spawn_service("/boot/virtio_diskd", "virtio_diskd",
                          keep, 1, args, 2);
  ipc_close(blk_srv);
  if(pid < 0 || irq_grant(pid, blk_info.irq) < 0 ||
     wait_service_ping(blk_xv6, BLK_OP_PING) < 0)
    return -1;

  *blk_xv6_out = blk_xv6;
  *blk_ext2_out = blk_ext2;
  *blk_fat32_out = blk_fat32;
  return 0;
}

// Spawn a user-space filesystem daemon (xv6fsd / ext2d / fat32d), verify
// readiness via FS_OP_PING, and return its client send cap for vfsd.
static int
start_fsd(const char *path, const char *name, int blk_cap, int console_cap)
{
  int fs_ep = ipc_ep_create();
  if(fs_ep < 0)
    return -1;

  int fs_srv = ipc_cap_mint(fs_ep, CAP_R, 0);
  int fs_cli = ipc_cap_mint(fs_ep, CAP_W, 0);
  ipc_close(fs_ep);
  if(fs_srv < 0 || fs_cli < 0)
    return -1;

  int args[3] = { fs_srv, blk_cap, console_cap };
  int nargs = (console_cap >= 0) ? 3 : 2;
  int pid = spawn_service(path, name, args, nargs, args, nargs);
  ipc_close(fs_srv);
  ipc_close(blk_cap);
  if(console_cap >= 0)
    ipc_close(console_cap);
  if(pid < 0 || wait_service_ping(fs_cli, FS_OP_PING) < 0){
    ipc_close(fs_cli);
    return -1;
  }

  return fs_cli;
}

// Start vfsd (/boot/vfsd <recv_cap> <hook_cap> <console_cli> <xv6_cli>
// <ext2_cli> <fat32_cli>), close all backend send caps in init so ordinary
// processes never inherit them, and place CAP_VFSD at slot 15.
static int
start_vfsd(int vfs_ep, int console_cli,
           int xv6_cli, int ext2_cli, int fat32_cli)
{
  int vfs_srv = ipc_cap_mint(vfs_ep, CAP_R, 0);
  int vfs_hook = ipc_cap_mint(vfs_ep, CAP_W, 0);
  if(vfs_srv < 0 || vfs_hook < 0)
    return -1;

  int args[6] = { vfs_srv, vfs_hook, console_cli, xv6_cli, ext2_cli, fat32_cli };
  int pid = spawn_service("/boot/vfsd", "vfsd", args, 6, args, 6);
  ipc_close(vfs_srv);
  ipc_close(vfs_hook);
  ipc_close(console_cli);
  ipc_close(xv6_cli);
  ipc_close(ext2_cli);
  ipc_close(fat32_cli);
  if(pid < 0)
    return -1;

  int vfs_cli = place_cap_at_slot(vfs_ep, CAP_W, 0, CAP_VFSD);
  ipc_close(vfs_ep);
  if(vfs_cli != CAP_VFSD || wait_service_ping(CAP_VFSD, VFS_OP_PING) < 0)
    return -1;

  return 0;
}

static int
bootstrap_core_services(void)
{
  int uart_ep = ipc_ep_create();
  int console_ep = ipc_ep_create();
  int blk_ep = ipc_ep_create();
  int vfs_ep = ipc_ep_create();
  if(uart_ep < 0 || console_ep < 0 || blk_ep < 0 || vfs_ep < 0)
    return -1;

  int uart_cli = start_uartd(uart_ep, console_ep);
  if(uart_cli < 0)
    return -1;

  int console_vfs = -1, console_xv6 = -1;
  if(start_consoled(console_ep, uart_cli, vfs_ep, &console_vfs, &console_xv6) < 0)
    return -1;

  int blk_xv6 = -1, blk_ext2 = -1, blk_fat32 = -1;
  if(start_virtio_diskd(blk_ep, &blk_xv6, &blk_ext2, &blk_fat32) < 0)
    return -1;

  int xv6_cli = start_fsd("/boot/xv6fsd", "xv6fsd", blk_xv6, console_xv6);
  if(xv6_cli < 0)
    return -1;

  int ext2_cli = start_fsd("/boot/ext2d", "ext2d", blk_ext2, -1);
  if(ext2_cli < 0)
    return -1;

  int fat32_cli = start_fsd("/boot/fat32d", "fat32d", blk_fat32, -1);
  if(fat32_cli < 0)
    return -1;

  if(start_vfsd(vfs_ep, console_vfs, xv6_cli, ext2_cli, fat32_cli) < 0)
    return -1;

  int keep_vfs[1] = { CAP_VFSD };
  close_all_except_list(keep_vfs, 1);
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

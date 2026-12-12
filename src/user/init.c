// init: Bootstraps and supervises microkernel services (uartd, consoled,
// virtio_diskd, xv6fsd, ext2d, fat32d, vfsd) with least-privilege capabilities
// and launches sh.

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

enum svc_id {
  SVC_UART = 0,
  SVC_CONSOLE,
  SVC_BLK,
  SVC_XV6FS,
  SVC_EXT2,
  SVC_FAT32,
  SVC_VFS,
  SVC_COUNT
};

static const char *svc_names[SVC_COUNT] = {
  "uartd", "consoled", "virtio_diskd", "xv6fsd", "ext2d", "fat32d", "vfsd"
};

// Crash-loop protection: if a service restarts more than SVC_MAX_RAPID_RESTARTS
// times within SVC_RAPID_WINDOW_TICKS, stop restarting and close init's
// supervisor capability (CAP_W | CAP_GRANT_R | CAP_GRANT_W) on its endpoint.
// Because init never holds CAP_R on service endpoints, ep->recv_refs already
// drops to 0 immediately whenever a service exits, failing callers fast with
// EIPC_DEAD instead of hanging in sendq.
#define SVC_RAPID_WINDOW_TICKS 50
#define SVC_MAX_RAPID_RESTARTS 5

// Master endpoint capabilities retained privately by init for crash recovery.
// Never inherited by sh or ordinary user processes (closed before exec("sh")).
static int svc_eps[SVC_COUNT];
static int svc_pids[SVC_COUNT];
static uint svc_last_restart[SVC_COUNT];
static int svc_crash_streak[SVC_COUNT];
static int uart_irq;
static int blk_irq;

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

static void
close_svc_endpoint(enum svc_id id)
{
  if(svc_eps[id] >= 0){
    ipc_close(svc_eps[id]);
    svc_eps[id] = -1;
  }
}

static int
console_alive(void)
{
  return svc_eps[SVC_VFS] >= 0 && svc_pids[SVC_VFS] > 0 &&
         svc_eps[SVC_CONSOLE] >= 0 && svc_pids[SVC_CONSOLE] > 0 &&
         svc_eps[SVC_UART] >= 0 && svc_pids[SVC_UART] > 0;
}

static void
reopen_init_stdio(void)
{
  close(0);
  close(1);
  close(2);
  if(open("console", O_RDWR) < 0){
    mknod("console", CONSOLE, 0);
    if(open("console", O_RDWR) < 0)
      return;
  }
  dup(0);  // stdout
  dup(0);  // stderr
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

static int
launch_uartd(void)
{
  if(svc_eps[SVC_UART] < 0 || svc_eps[SVC_CONSOLE] < 0)
    return -1;

  int uart_srv = ipc_cap_mint(svc_eps[SVC_UART], CAP_R, 0);
  int console_notify = ipc_cap_mint(svc_eps[SVC_CONSOLE], CAP_W, 0);
  if(uart_srv < 0 || console_notify < 0){
    if(uart_srv >= 0) ipc_close(uart_srv);
    if(console_notify >= 0) ipc_close(console_notify);
    return -1;
  }

  int args[2] = { uart_srv, console_notify };
  int pid = spawn_service("/boot/uartd", "uartd", args, 2, args, 2);
  ipc_close(uart_srv);
  ipc_close(console_notify);
  if(pid < 0 || irq_grant(pid, uart_irq) < 0 ||
     wait_service_ping(svc_eps[SVC_UART], UART_OP_PING) < 0){
    if(pid > 0)
      kill(pid);
    return -1;
  }

  svc_pids[SVC_UART] = pid;
  return pid;
}

static int
launch_consoled(void)
{
  if(svc_eps[SVC_CONSOLE] < 0 || svc_eps[SVC_UART] < 0 || svc_eps[SVC_VFS] < 0)
    return -1;

  int console_srv = ipc_cap_mint(svc_eps[SVC_CONSOLE], CAP_R, 0);
  int uart_cli = ipc_cap_mint(svc_eps[SVC_UART], CAP_W, 0);
  int vfs_notify = ipc_cap_mint(svc_eps[SVC_VFS], CAP_W, 0);
  if(console_srv < 0 || uart_cli < 0 || vfs_notify < 0){
    if(console_srv >= 0) ipc_close(console_srv);
    if(uart_cli >= 0) ipc_close(uart_cli);
    if(vfs_notify >= 0) ipc_close(vfs_notify);
    return -1;
  }

  int args[3] = { console_srv, uart_cli, vfs_notify };
  int pid = spawn_service("/boot/consoled", "consoled", args, 3, args, 3);
  ipc_close(console_srv);
  ipc_close(uart_cli);
  ipc_close(vfs_notify);
  if(pid < 0 || wait_service_ping(svc_eps[SVC_CONSOLE], CONSOLE_OP_PING) < 0){
    if(pid > 0)
      kill(pid);
    return -1;
  }

  svc_pids[SVC_CONSOLE] = pid;
  return pid;
}

static int
launch_virtio_diskd(void)
{
  if(svc_eps[SVC_BLK] < 0)
    return -1;

  int blk_srv = ipc_cap_mint(svc_eps[SVC_BLK], CAP_R, 0);
  if(blk_srv < 0)
    return -1;

  int keep[1] = { blk_srv };
  int args[2] = { blk_srv, DEV_ID_BLK0 };
  int pid = spawn_service("/boot/virtio_diskd", "virtio_diskd",
                          keep, 1, args, 2);
  ipc_close(blk_srv);
  if(pid < 0 || irq_grant(pid, blk_irq) < 0 ||
     wait_service_ping(svc_eps[SVC_BLK], BLK_OP_PING) < 0){
    if(pid > 0)
      kill(pid);
    return -1;
  }

  svc_pids[SVC_BLK] = pid;
  return pid;
}

static int
launch_fsd(enum svc_id id, const char *path, const char *name,
           uint64 vol_badge, int with_console)
{
  if(svc_eps[id] < 0 || svc_eps[SVC_BLK] < 0 ||
     (with_console && svc_eps[SVC_CONSOLE] < 0))
    return -1;

  int fs_srv = ipc_cap_mint(svc_eps[id], CAP_R, 0);
  int blk_cli = ipc_cap_mint(svc_eps[SVC_BLK], CAP_W, vol_badge);
  int console_cli = with_console ? ipc_cap_mint(svc_eps[SVC_CONSOLE], CAP_W, 0) : -1;
  if(fs_srv < 0 || blk_cli < 0 || (with_console && console_cli < 0)){
    if(fs_srv >= 0) ipc_close(fs_srv);
    if(blk_cli >= 0) ipc_close(blk_cli);
    if(console_cli >= 0) ipc_close(console_cli);
    return -1;
  }

  int args[3] = { fs_srv, blk_cli, console_cli };
  int nargs = with_console ? 3 : 2;
  int pid = spawn_service(path, name, args, nargs, args, nargs);
  ipc_close(fs_srv);
  ipc_close(blk_cli);
  if(console_cli >= 0)
    ipc_close(console_cli);
  if(pid < 0 || wait_service_ping(svc_eps[id], FS_OP_PING) < 0){
    if(pid > 0)
      kill(pid);
    return -1;
  }

  svc_pids[id] = pid;
  return pid;
}

static int
launch_vfsd(void)
{
  if(svc_eps[SVC_VFS] < 0 || svc_eps[SVC_CONSOLE] < 0 ||
     svc_eps[SVC_XV6FS] < 0 || svc_eps[SVC_EXT2] < 0 ||
     svc_eps[SVC_FAT32] < 0)
    return -1;

  int vfs_srv = ipc_cap_mint(svc_eps[SVC_VFS], CAP_R, 0);
  int vfs_hook = ipc_cap_mint(svc_eps[SVC_VFS], CAP_W, 0);
  int console_cli = ipc_cap_mint(svc_eps[SVC_CONSOLE], CAP_W, 0);
  int xv6_cli = ipc_cap_mint(svc_eps[SVC_XV6FS], CAP_W, 0);
  int ext2_cli = ipc_cap_mint(svc_eps[SVC_EXT2], CAP_W, 0);
  int fat32_cli = ipc_cap_mint(svc_eps[SVC_FAT32], CAP_W, 0);
  if(vfs_srv < 0 || vfs_hook < 0 || console_cli < 0 ||
     xv6_cli < 0 || ext2_cli < 0 || fat32_cli < 0){
    if(vfs_srv >= 0) ipc_close(vfs_srv);
    if(vfs_hook >= 0) ipc_close(vfs_hook);
    if(console_cli >= 0) ipc_close(console_cli);
    if(xv6_cli >= 0) ipc_close(xv6_cli);
    if(ext2_cli >= 0) ipc_close(ext2_cli);
    if(fat32_cli >= 0) ipc_close(fat32_cli);
    return -1;
  }

  int args[6] = { vfs_srv, vfs_hook, console_cli, xv6_cli, ext2_cli, fat32_cli };
  int pid = spawn_service("/boot/vfsd", "vfsd", args, 6, args, 6);
  ipc_close(vfs_srv);
  ipc_close(vfs_hook);
  ipc_close(console_cli);
  ipc_close(xv6_cli);
  ipc_close(ext2_cli);
  ipc_close(fat32_cli);
  if(pid < 0 || wait_service_ping(svc_eps[SVC_VFS], VFS_OP_PING) < 0){
    if(pid > 0)
      kill(pid);
    return -1;
  }

  svc_pids[SVC_VFS] = pid;
  return pid;
}

static int
launch_service_by_id(enum svc_id id)
{
  switch(id){
  case SVC_UART:
    return launch_uartd();
  case SVC_CONSOLE:
    return launch_consoled();
  case SVC_BLK:
    return launch_virtio_diskd();
  case SVC_XV6FS:
    return launch_fsd(SVC_XV6FS, "/boot/xv6fsd", "xv6fsd", BLK_VOL_XV6, 1);
  case SVC_EXT2:
    return launch_fsd(SVC_EXT2, "/boot/ext2d", "ext2d", BLK_VOL_EXT2, 0);
  case SVC_FAT32:
    return launch_fsd(SVC_FAT32, "/boot/fat32d", "fat32d", BLK_VOL_FAT32, 0);
  case SVC_VFS:
    return launch_vfsd();
  default:
    return -1;
  }
}

// Service crash-recovery boundary:
// - Non-core services (uartd, consoled, virtio_diskd, xv6fsd, ext2d, fat32d)
//   recover transparently on their existing endpoints (active mounts on a
//   restarted FS daemon fail stale handles honestly until umount + mount).
// - vfsd is the stateful core FD/namespace server: restarting it restores
//   init's own console stdio and future shells, while pre-existing FDs held
//   by already-running user processes are invalidated by design.
// - Because init retains only CAP_W | CAP_GRANT_R | CAP_GRANT_W (never CAP_R)
//   on svc_eps[], ep->recv_refs drops to 0 immediately when a service exits,
//   waking queued senders and wait_service_ping() with EIPC_DEAD instead of
//   blocking in sendq.
// - If a service crash-loops or fails to respawn, init closes its retained
//   supervisor capability so no further restarts occur.
static void
handle_service_exit(int wpid)
{
  for(int i = 0; i < SVC_COUNT; i++){
    if(svc_pids[i] > 0 && svc_pids[i] == wpid){
      svc_pids[i] = -1;

      uint now = uptime();
      if(svc_crash_streak[i] > 0 &&
         (now - svc_last_restart[i]) < SVC_RAPID_WINDOW_TICKS){
        svc_crash_streak[i]++;
      } else {
        svc_crash_streak[i] = 1;
      }
      svc_last_restart[i] = now;

      if(svc_crash_streak[i] > SVC_MAX_RAPID_RESTARTS){
        close_svc_endpoint((enum svc_id)i);
        if(console_alive())
          printf("init: %s crash loop detected, endpoint closed\n", svc_names[i]);
        return;
      }

      if(svc_crash_streak[i] > 1)
        pause((svc_crash_streak[i] - 1) * 2);

      int npid = launch_service_by_id((enum svc_id)i);
      if(npid < 0){
        close_svc_endpoint((enum svc_id)i);
        if(console_alive())
          printf("init: failed to restart %s, endpoint closed\n", svc_names[i]);
        return;
      }

      if(i == SVC_VFS)
        reopen_init_stdio();

      // Log only after restart + PING succeeds so restarting uartd/consoled
      // never deadlocks init on console write.
      if(console_alive())
        printf("init: restarted %s (pid %d)\n", svc_names[i], npid);
      return;
    }
  }
}

static int
bootstrap_core_services(void)
{
  struct dev_info uart_info, blk_info;
  if(devinfo(DEV_ID_UART0, &uart_info) < 0 || devinfo(DEV_ID_BLK0, &blk_info) < 0)
    return -1;
  uart_irq = uart_info.irq;
  blk_irq = blk_info.irq;

  for(int i = 0; i < SVC_COUNT; i++){
    int raw = ipc_ep_create();
    svc_eps[i] = -1;
    svc_pids[i] = -1;
    svc_last_restart[i] = 0;
    svc_crash_streak[i] = 0;
    if(raw < 0)
      return -1;
    // Drop CAP_R before retaining the supervisor handle so ep->recv_refs tracks
    // live service receivers only; keep CAP_W so resident daemons keep send_refs > 0
    // across boot / upstream restarts and init can ping them directly.
    svc_eps[i] = ipc_cap_mint(raw, CAP_W | CAP_GRANT_R | CAP_GRANT_W, 0);
    ipc_close(raw);
    if(svc_eps[i] < 0)
      return -1;
  }

  for(int i = 0; i < SVC_COUNT; i++){
    if(launch_service_by_id((enum svc_id)i) < 0)
      return -1;
  }

  // Place CAP_VFSD at fixed slot 15 for init and forked user processes.
  int vfs_cli = place_cap_at_slot(svc_eps[SVC_VFS], CAP_W, 0, CAP_VFSD);
  if(vfs_cli != CAP_VFSD || wait_service_ping(CAP_VFSD, VFS_OP_PING) < 0)
    return -1;

  return 0;
}

int
main(void)
{
  int pid, wpid;

  if(bootstrap_core_services() < 0)
    exit(1);

  reopen_init_stdio();

  for(;;){
    printf("init: starting sh\n");
    pid = fork();
    if(pid < 0){
      printf("init: fork failed\n");
      exit(1);
    }
    if(pid == 0){
      // Strip supervisor master endpoints before exec so sh and ordinary
      // user processes inherit only CAP_VFSD.
      int keep_vfs[1] = { CAP_VFSD };
      close_all_except_list(keep_vfs, 1);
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
      } else {
        handle_service_exit(wpid);
      }
    }
  }
}

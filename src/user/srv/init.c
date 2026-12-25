// init: Bootstraps and supervises microkernel services (procd, uartd, consoled,
// virtio_diskd, xv6fsd, ext2d, fat32d, vfsd) with least-privilege capabilities
// and launches sh.

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/fs.h"
#include "include/file.h"
#include "kernel/include/ipc.h"
#include "kernel/include/devdrv.h"
#include "abi/pm_abi.h"
#include "abi/uart_abi.h"
#include "abi/console_abi.h"
#include "abi/vfs_abi.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "include/fcntl.h"

char *argv[] = { "sh", 0 };

enum svc_id {
  SVC_PROC = 0,
  SVC_UART,
  SVC_CONSOLE,
  SVC_BLK,
  SVC_XV6FS,
  SVC_EXT2,
  SVC_FAT32,
  SVC_VFS,
  SVC_COUNT
};

static const char *svc_names[SVC_COUNT] = {
  "procd", "uartd", "consoled", "virtio_diskd",
  "xv6fsd", "ext2d", "fat32d", "vfsd"
};

// Strict process-bound DAG dependency topology tiers enforced by kernel IPC truncation:
//   untiered (init / sh / ordinary user apps == PROC_TIER_FREE == 0; user sub-tiers 1..99)
//   -> procd (105)
//   -> vfsd (110)
//      |-> consoled (120) -> uartd (130)
//      \-> {xv6fsd, ext2d, fat32d} (120) -> virtio_diskd (130)
#define SVC_TIER_PROC    105
#define SVC_TIER_VFS     110
#define SVC_TIER_FS      120
#define SVC_TIER_CONSOLE 120
#define SVC_TIER_DRV     130

static const int svc_tiers[SVC_COUNT] = {
  [SVC_PROC]    = SVC_TIER_PROC,
  [SVC_UART]    = SVC_TIER_DRV,
  [SVC_CONSOLE] = SVC_TIER_CONSOLE,
  [SVC_BLK]     = SVC_TIER_DRV,
  [SVC_XV6FS]   = SVC_TIER_FS,
  [SVC_EXT2]    = SVC_TIER_FS,
  [SVC_FAT32]   = SVC_TIER_FS,
  [SVC_VFS]     = SVC_TIER_VFS,
};

#define SVC_RAPID_WINDOW_TICKS 50
#define SVC_MAX_RAPID_RESTARTS 5

// Master endpoint capabilities retained privately by init for crash recovery.
// Never inherited by sh or ordinary user processes.
static int svc_eps[SVC_COUNT];
static int svc_pids[SVC_COUNT];
static uint svc_last_restart[SVC_COUNT];
static int svc_crash_streak[SVC_COUNT];
static int procd_cli_cap = -1;
static int vfs_cli_cap = -1;
static int sh_pid = -1;
static uint sh_last_spawn;
static uint64 vfs_client_epoch;
static int uart_irq;
static int blk_irq;

static void
notify_vfs(uint64 bits)
{
  if(svc_eps[SVC_VFS] < 0 || svc_pids[SVC_VFS] <= 0)
    return;
  int ncap = ipc_cap_mint(svc_eps[SVC_VFS], CAP_N, 0);
  if(ncap >= 0){
    ipc_notify(ncap, bits);
    ipc_close(ncap);
  }
}

static void
notify_vfs_service_down(enum svc_id id)
{
  switch(id){
  case SVC_UART:
  case SVC_CONSOLE:
    notify_vfs(VFS_NOTIFY_CONSOLE_RX | VFS_NOTIFY_CONSOLE_TX);
    break;
  case SVC_XV6FS:
    notify_vfs(VFS_NOTIFY_ROOT_DOWN);
    break;
  case SVC_EXT2:
    notify_vfs(VFS_NOTIFY_EXT2_DOWN);
    break;
  case SVC_FAT32:
    notify_vfs(VFS_NOTIFY_FAT32_DOWN);
    break;
  default:
    break;
  }
}

static void
note_child_exit(int wpid)
{
  if(wpid <= 0)
    return;
  if(wpid == sh_pid){
    sh_pid = -1;
    return;
  }
  for(int i = 0; i < SVC_COUNT; i++){
    if(svc_pids[i] > 0 && svc_pids[i] == wpid){
      svc_pids[i] = -1;
      notify_vfs_service_down((enum svc_id)i);
      return;
    }
  }
}

static int init_stdio_ok;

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

static void
close_svc_endpoint(enum svc_id id)
{
  if(svc_eps[id] >= 0){
    ipc_close(svc_eps[id]);
    svc_eps[id] = -1;
  }
  svc_pids[id] = -1;
  notify_vfs_service_down(id);
}

static void
kill_and_reap_spawn(int pid)
{
  if(pid <= 0)
    return;
  kill(pid);
  for(;;){
    int wpid = wait((int *)0);
    if(wpid < 0 || wpid == pid)
      break;
    note_child_exit(wpid);
  }
}

static int
pm_register_svc(int pid, int tier)
{
  if(procd_cli_cap < 0)
    return -1;
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_REGISTER_SVC;
  req.data[0] = (uint64)pid;
  req.data[1] = (uint64)tier;
  if(ipc_call(procd_cli_cap, &req, &resp) != EIPC_OK || resp.status != 0)
    return -1;
  return 0;
}

static int
pm_publish_svc(int pid, const char *name)
{
  if(procd_cli_cap < 0 || name == 0)
    return -1;
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant g;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = PM_OP_PUBLISH_SVC;
  req.data[0] = (uint64)pid;
  g.va = (uint64)name;
  g.len = strlen(name) + 1;
  g.flags = IPC_GRANT_R;
  if(ipc_call_grant(procd_cli_cap, &req, &resp, &g, 1) != EIPC_OK ||
     resp.status != 0)
    return -1;
  return 0;
}

// Sleep for `ticks` while continuing to reap any exiting service/user zombies.
// Uses a short-lived helper from the reserved NPROC_SVC pool so init can still
// drain orphaned user zombies even when NPROC_USER is 100% exhausted.
static void
sleep_and_reap(int ticks)
{
  if(ticks <= 0)
    ticks = 1;
  int timer_pid = fork_frozen(0, FORK_SVC | FORK_CLEAN_CAPS);
  if(timer_pid == 0){
    pause(ticks);
    exit(0);
  }
  if(timer_pid < 0){
    pause(ticks);
    return;
  }
  if(pm_register_svc(timer_pid, PROC_TIER_FREE) < 0 ||
     proc_resume(timer_pid) < 0){
    (void)proc_ctl(timer_pid, PROC_CTL_ABORT_FROZEN);
    pause(ticks);
    return;
  }
  for(;;){
    int wpid = wait((int *)0);
    if(wpid < 0 || wpid == timer_pid)
      break;
    note_child_exit(wpid);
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
  init_stdio_ok = 0;
  close(0);
  close(1);
  close(2);
  int fd0 = open("console", O_RDWR);
  if(fd0 < 0){
    mknod("console", CONSOLE, 0);
    fd0 = open("console", O_RDWR);
    if(fd0 < 0)
      return;
  }
  if(fd0 != 0){
    close(fd0);
    return;
  }
  int fd1 = dup(0);  // stdout
  int fd2 = dup(0);  // stderr
  if(fd1 == 1 && fd2 == 2)
    init_stdio_ok = 1;
}

static int
call_service_ping(int cli_cap, uint64 ping_op)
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
ping_service(int master_ep, uint64 ping_op)
{
  int cli_cap = ipc_cap_mint(master_ep, CAP_W, 0);
  if(cli_cap < 0)
    return -1;
  int rc = call_service_ping(cli_cap, ping_op);
  ipc_close(cli_cap);
  return rc;
}

#define SVC_MAX_CAPS   NOIPC
#define SVC_MAX_EXTRA  8
#define SVC_INT_BUFSZ  12

struct svc_cap_spec {
  const char *name;
  int         src_cap;
  uint32      rights;
  uint64      badge;
};

static int
spawn_service(const char *path, const char *name, int tier,
              int grant_dev, int grant_irq, int grant_pm,
              const struct svc_cap_spec *caps, int ncaps,
              const int *extra_args, int nextra)
{
  if(ncaps < 0 || ncaps > SVC_MAX_CAPS ||
     nextra < 0 || nextra > SVC_MAX_EXTRA)
    return -1;

  int pid = fork_frozen(0, FORK_SVC | FORK_CLEAN_CAPS);
  if(pid < 0)
    return -1;
  if(pid == 0){
    char bufs[SVC_MAX_EXTRA][SVC_INT_BUFSZ];
    char *sargv[SVC_MAX_EXTRA + 2];
    sargv[0] = (char *)name;
    for(int i = 0; i < nextra; i++){
      fmt_int(extra_args[i], bufs[i]);
      sargv[i + 1] = bufs[i];
    }
    sargv[nextra + 1] = 0;
    exec_boot(path, sargv);
    exit(1);
  }

  if(proc_set_tier(pid, tier) < 0 ||
     (grant_pm && pm_grant(pid) < 0) ||
     (grant_dev > 0 && dev_grant(pid, grant_dev) < 0) ||
     (grant_irq > 0 && irq_grant(pid, grant_irq) < 0)){
    (void)proc_ctl(pid, PROC_CTL_ABORT_FROZEN);
    return -1;
  }

  for(int i = 0; i < ncaps; i++){
    if(ipc_cap_grant(0, pid, caps[i].src_cap, caps[i].rights,
                     caps[i].badge, caps[i].name) < 0){
      (void)proc_ctl(pid, PROC_CTL_ABORT_FROZEN);
      return -1;
    }
  }

  if(!grant_pm && pm_register_svc(pid, tier) < 0){
    (void)proc_ctl(pid, PROC_CTL_ABORT_FROZEN);
    return -1;
  }

  if(proc_resume(pid) < 0){
    (void)proc_ctl(pid, PROC_CTL_ABORT_FROZEN);
    return -1;
  }
  return pid;
}

static int
launch_procd(void)
{
  if(svc_eps[SVC_PROC] < 0 || svc_eps[SVC_VFS] < 0)
    return -1;

  struct svc_cap_spec caps[2] = {
    { CAP_NAME_SELF, svc_eps[SVC_PROC], CAP_R, 0 },
    { CAP_NAME_VFSD, svc_eps[SVC_VFS],  CAP_W, VFS_BADGE_PM },
  };
  int pid = spawn_service("/boot/procd", "procd", svc_tiers[SVC_PROC],
                          0, 0, 1, caps, 2, 0, 0);
  if(pid < 0)
    return -1;

  procd_cli_cap = ipc_cap_mint(svc_eps[SVC_PROC], CAP_W, PM_BADGE_INIT);
  if(procd_cli_cap < 0 ||
     ipc_cap_set_name(procd_cli_cap, CAP_NAME_PROCD) != EIPC_OK ||
     call_service_ping(procd_cli_cap, PM_OP_PING) < 0)
    return -1;

  svc_pids[SVC_PROC] = pid;
  return pid;
}

static int
launch_uartd(void)
{
  if(svc_eps[SVC_UART] < 0 || svc_eps[SVC_CONSOLE] < 0)
    return -1;

  struct svc_cap_spec caps[2] = {
    { CAP_NAME_SELF,     svc_eps[SVC_UART],    CAP_R, 0 },
    { CAP_NAME_CONSOLED, svc_eps[SVC_CONSOLE], CAP_N, 0 },
  };
  int pid = spawn_service("/boot/uartd", "uartd", svc_tiers[SVC_UART],
                          DEV_ID_UART0, uart_irq, 0, caps, 2, 0, 0);
  if(pid < 0)
    return -1;
  if(ping_service(svc_eps[SVC_UART], UART_OP_PING) < 0 ||
     pm_publish_svc(pid, "uartd") < 0){
    kill_and_reap_spawn(pid);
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

  struct svc_cap_spec caps[3] = {
    { CAP_NAME_SELF,  svc_eps[SVC_CONSOLE], CAP_R, 0 },
    { CAP_NAME_UARTD, svc_eps[SVC_UART],    CAP_W, 0 },
    { CAP_NAME_VFSD,  svc_eps[SVC_VFS],     CAP_N, 0 },
  };
  int pid = spawn_service("/boot/consoled", "consoled", svc_tiers[SVC_CONSOLE],
                          0, 0, 0, caps, 3, 0, 0);
  if(pid < 0)
    return -1;
  if(ping_service(svc_eps[SVC_CONSOLE], CONSOLE_OP_PING) < 0 ||
     pm_publish_svc(pid, "consoled") < 0){
    kill_and_reap_spawn(pid);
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

  struct svc_cap_spec caps[1] = {
    { CAP_NAME_SELF, svc_eps[SVC_BLK], CAP_R, 0 },
  };
  int extra[1] = { DEV_ID_BLK0 };
  int pid = spawn_service("/boot/virtio_diskd", "virtio_diskd",
                          svc_tiers[SVC_BLK], DEV_ID_BLK0, blk_irq, 0,
                          caps, 1, extra, 1);
  if(pid < 0)
    return -1;
  if(ping_service(svc_eps[SVC_BLK], BLK_OP_PING) < 0 ||
     pm_publish_svc(pid, "virtio_diskd") < 0){
    kill_and_reap_spawn(pid);
    return -1;
  }

  svc_pids[SVC_BLK] = pid;
  return pid;
}

static int
launch_fsd(enum svc_id id, const char *path, const char *name, uint64 vol_badge)
{
  if(svc_eps[id] < 0 || svc_eps[SVC_BLK] < 0)
    return -1;

  struct svc_cap_spec caps[2] = {
    { CAP_NAME_SELF, svc_eps[id],      CAP_R, 0 },
    { CAP_NAME_BLKD, svc_eps[SVC_BLK], CAP_W, vol_badge },
  };
  int pid = spawn_service(path, name, svc_tiers[id], 0, 0, 0, caps, 2, 0, 0);
  if(pid < 0)
    return -1;
  if(ping_service(svc_eps[id], FS_OP_PING) < 0 ||
     pm_publish_svc(pid, name) < 0){
    kill_and_reap_spawn(pid);
    return -1;
  }

  svc_pids[id] = pid;
  return pid;
}

static int
launch_vfsd(void)
{
  if(svc_eps[SVC_VFS] < 0 || svc_eps[SVC_CONSOLE] < 0 ||
     svc_eps[SVC_XV6FS] < 0)
    return -1;

  uint64 vfs_epoch = ++vfs_client_epoch;
  if(vfs_epoch == 0)
    return -1;

  struct svc_cap_spec caps[5];
  int ncaps = 0;
  caps[ncaps++] = (struct svc_cap_spec){ CAP_NAME_SELF,     svc_eps[SVC_VFS],     CAP_R, 0 };
  caps[ncaps++] = (struct svc_cap_spec){ CAP_NAME_CONSOLED, svc_eps[SVC_CONSOLE], CAP_W, 0 };
  caps[ncaps++] = (struct svc_cap_spec){ CAP_NAME_XV6FSD,   svc_eps[SVC_XV6FS],   CAP_W, vfs_epoch };
  if(svc_eps[SVC_EXT2] >= 0)
    caps[ncaps++] = (struct svc_cap_spec){ CAP_NAME_EXT2D,  svc_eps[SVC_EXT2],    CAP_W, vfs_epoch };
  if(svc_eps[SVC_FAT32] >= 0)
    caps[ncaps++] = (struct svc_cap_spec){ CAP_NAME_FAT32D, svc_eps[SVC_FAT32],   CAP_W, vfs_epoch };

  int pid = spawn_service("/boot/vfsd", "vfsd", svc_tiers[SVC_VFS],
                          0, 0, 0, caps, ncaps, 0, 0);
  if(pid < 0)
    return -1;
  if(ping_service(svc_eps[SVC_VFS], VFS_OP_PING) < 0 ||
     pm_publish_svc(pid, "vfsd") < 0){
    kill_and_reap_spawn(pid);
    return -1;
  }

  svc_pids[SVC_VFS] = pid;
  return pid;
}

static int
launch_service_by_id(enum svc_id id)
{
  switch(id){
  case SVC_PROC:
    return launch_procd();
  case SVC_UART:
    return launch_uartd();
  case SVC_CONSOLE:
    return launch_consoled();
  case SVC_BLK:
    return launch_virtio_diskd();
  case SVC_XV6FS:
    return launch_fsd(SVC_XV6FS, "/boot/xv6fsd", "xv6fsd", BLK_VOL_XV6);
  case SVC_EXT2:
    return launch_fsd(SVC_EXT2, "/boot/ext2d", "ext2d", BLK_VOL_EXT2);
  case SVC_FAT32:
    return launch_fsd(SVC_FAT32, "/boot/fat32d", "fat32d", BLK_VOL_FAT32);
  case SVC_VFS:
    return launch_vfsd();
  default:
    return -1;
  }
}

static int
service_deps_open(enum svc_id id)
{
  if(svc_eps[id] < 0)
    return 0;
  switch(id){
  case SVC_UART:
    return svc_eps[SVC_CONSOLE] >= 0;
  case SVC_CONSOLE:
    return svc_eps[SVC_UART] >= 0 && svc_eps[SVC_VFS] >= 0;
  case SVC_BLK:
    return 1;
  case SVC_XV6FS:
  case SVC_EXT2:
  case SVC_FAT32:
    return svc_eps[SVC_BLK] >= 0;
  case SVC_VFS:
    return svc_eps[SVC_CONSOLE] >= 0 && svc_eps[SVC_XV6FS] >= 0;
  default:
    return 0;
  }
}

static int
service_deps_ready(enum svc_id id)
{
  switch(id){
  case SVC_UART:
  case SVC_BLK:
    return 1;
  case SVC_CONSOLE:
    return svc_eps[SVC_UART] < 0 || svc_pids[SVC_UART] > 0;
  case SVC_XV6FS:
  case SVC_EXT2:
  case SVC_FAT32:
    return svc_eps[SVC_BLK] < 0 || svc_pids[SVC_BLK] > 0;
  case SVC_VFS:
    return (svc_eps[SVC_CONSOLE] < 0 || svc_pids[SVC_CONSOLE] > 0) &&
           (svc_eps[SVC_XV6FS] < 0 || svc_pids[SVC_XV6FS] > 0) &&
           (svc_eps[SVC_EXT2] < 0 || svc_pids[SVC_EXT2] > 0) &&
           (svc_eps[SVC_FAT32] < 0 || svc_pids[SVC_FAT32] > 0);
  default:
    return 0;
  }
}

static int
has_pending_services(void)
{
  for(int i = 0; i < SVC_COUNT; i++){
    if(svc_eps[i] >= 0 && svc_pids[i] <= 0)
      return 1;
  }
  return 0;
}

static void
recover_one_service(enum svc_id id)
{
  if(svc_eps[id] < 0 || svc_pids[id] > 0 || id == SVC_PROC)
    return;

  if(!service_deps_open(id)){
    close_svc_endpoint(id);
    if(console_alive())
      printf("init: failed to restart %s, endpoint closed\n", svc_names[id]);
    return;
  }

  if(!service_deps_ready(id))
    return;

  uint now = uptime();
  if(svc_crash_streak[id] > 0 &&
     (now - svc_last_restart[id]) < SVC_RAPID_WINDOW_TICKS){
    svc_crash_streak[id]++;
  } else {
    svc_crash_streak[id] = 1;
  }
  svc_last_restart[id] = now;

  if(svc_crash_streak[id] > SVC_MAX_RAPID_RESTARTS){
    close_svc_endpoint(id);
    if(console_alive())
      printf("init: %s crash loop detected, endpoint closed\n", svc_names[id]);
    return;
  }

  if(svc_crash_streak[id] > 1)
    sleep_and_reap((svc_crash_streak[id] - 1) * 2);

  if(!service_deps_ready(id))
    return;
  if(!service_deps_open(id)){
    close_svc_endpoint(id);
    if(console_alive())
      printf("init: failed to restart %s, endpoint closed\n", svc_names[id]);
    return;
  }

  int npid = launch_service_by_id(id);
  if(npid < 0)
    return;

  if(id == SVC_BLK && svc_pids[SVC_VFS] > 0){
    if(svc_pids[SVC_XV6FS] > 0)
      notify_vfs(VFS_NOTIFY_ROOT_RESTART);
    if(svc_pids[SVC_EXT2] > 0)
      notify_vfs(VFS_NOTIFY_EXT2_RESTART);
    if(svc_pids[SVC_FAT32] > 0)
      notify_vfs(VFS_NOTIFY_FAT32_RESTART);
  }
  if((id == SVC_UART || id == SVC_CONSOLE) && svc_pids[SVC_VFS] > 0)
    notify_vfs(VFS_NOTIFY_CONSOLE_RX | VFS_NOTIFY_CONSOLE_TX);
  if(id == SVC_XV6FS && svc_pids[SVC_VFS] > 0)
    notify_vfs(VFS_NOTIFY_ROOT_RESTART);
  if(id == SVC_EXT2 && svc_pids[SVC_VFS] > 0)
    notify_vfs(VFS_NOTIFY_EXT2_RESTART);
  if(id == SVC_FAT32 && svc_pids[SVC_VFS] > 0)
    notify_vfs(VFS_NOTIFY_FAT32_RESTART);
  if(id == SVC_VFS ||
     (!init_stdio_ok && console_alive() &&
      (id == SVC_XV6FS || id == SVC_CONSOLE || id == SVC_UART)))
    reopen_init_stdio();

  if(console_alive())
    printf("init: restarted %s (pid %d)\n", svc_names[id], npid);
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
    svc_eps[i] = ipc_ep_create();
    svc_pids[i] = -1;
    svc_last_restart[i] = 0;
    svc_crash_streak[i] = 0;
    if(svc_eps[i] < 0)
      return -1;
  }

  for(int i = 0; i < SVC_COUNT; i++){
    if(launch_service_by_id((enum svc_id)i) < 0)
      return -1;
  }

  vfs_cli_cap = ipc_cap_mint(svc_eps[SVC_VFS], CAP_W, 0);
  if(vfs_cli_cap < 0 ||
     ipc_cap_set_name(vfs_cli_cap, CAP_NAME_VFSD) != EIPC_OK ||
     call_service_ping(vfs_cli_cap, VFS_OP_PING) < 0)
    return -1;

  return 0;
}

int
main(void)
{
  if(bootstrap_core_services() < 0)
    exit(1);

  reopen_init_stdio();

  for(;;){
    while(has_pending_services()){
      for(int i = 0; i < SVC_COUNT; i++){
        if(svc_eps[i] >= 0 && svc_pids[i] <= 0)
          recover_one_service((enum svc_id)i);
      }
      if(has_pending_services())
        sleep_and_reap(1);
    }

    if(sh_pid <= 0 && console_alive()){
      uint now = uptime();
      if(sh_last_spawn > 0 && (now - sh_last_spawn) < 2)
        sleep_and_reap(2);
      if(console_alive() && !has_pending_services()){
        if(!init_stdio_ok)
          reopen_init_stdio();
        if(console_alive())
          printf("init: starting sh\n");
        sh_last_spawn = uptime();

        struct pm_cap_spec sh_caps[2] = {
          { svc_eps[SVC_VFS],  CAP_W, 0, CAP_NAME_VFSD },
          { svc_eps[SVC_PROC], CAP_W, 0, CAP_NAME_PROCD },
        };
        int pid = proc_fork_cfg(FORK_CLEAN_CAPS, PROC_TIER_FREE, sh_caps, 2);
        if(pid < 0){
          sleep_and_reap(2);
          continue;
        }
        if(pid == 0){
          char *sh_envp[] = { "PATH=.:/", 0 };
          execve("/sh", argv, sh_envp);
          if(console_alive())
            printf("init: exec sh failed\n");
          exit(1);
        }
        sh_pid = pid;
      }
    }

    if(has_pending_services())
      continue;

    int wpid = wait((int *) 0);
    if(wpid < 0){
      pause(10);
      continue;
    }
    note_child_exit(wpid);
  }
}

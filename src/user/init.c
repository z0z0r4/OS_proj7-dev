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

// Strict process-bound DAG dependency topology tiers enforced by kernel IPC truncation:
//   untiered (init / sh / ordinary user apps == PROC_TIER_FREE == 0; user sub-tiers 1..99)
//   -> vfsd (110) -> {xv6fsd, ext2d, fat32d} (120) -> consoled (130) -> {virtio_diskd, uartd} (140)
#define SVC_TIER_VFS     110
#define SVC_TIER_FS      120
#define SVC_TIER_CONSOLE 130
#define SVC_TIER_DRV     140

static const int svc_tiers[SVC_COUNT] = {
  [SVC_UART]    = SVC_TIER_DRV,
  [SVC_CONSOLE] = SVC_TIER_CONSOLE,
  [SVC_BLK]     = SVC_TIER_DRV,
  [SVC_XV6FS]   = SVC_TIER_FS,
  [SVC_EXT2]    = SVC_TIER_FS,
  [SVC_FAT32]   = SVC_TIER_FS,
  [SVC_VFS]     = SVC_TIER_VFS,
};

// Crash-loop protection: if a service restarts more than SVC_MAX_RAPID_RESTARTS
// times within SVC_RAPID_WINDOW_TICKS, stop restarting and close init's
// supervisor capability (CAP_W | CAP_GRANT_R | CAP_GRANT_W) on its endpoint.
// Because CAP_R is globally unique to the live service process (never held by
// init), ep->receiver clears immediately whenever a service exits, failing
// callers fast with EIPC_DEAD instead of hanging in sendq.
#define SVC_RAPID_WINDOW_TICKS 50
#define SVC_MAX_RAPID_RESTARTS 5

// Master endpoint capabilities retained privately by init for crash recovery.
// Never inherited by sh or ordinary user processes (closed before exec("sh")).
static int svc_eps[SVC_COUNT];
static int svc_pids[SVC_COUNT];
static uint svc_last_restart[SVC_COUNT];
static int svc_crash_streak[SVC_COUNT];
static uint64 vfs_client_epoch;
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

// Spawn a PFLAG_SERVICE process running path, delivering capabilities via
// ipc_grant_cap() over a private 1-shot bootstrap endpoint so init NEVER holds
// CAP_R on any service endpoint across fork_svc() -> do_fork() -> proc_notify_fork().
#define SVC_MAX_KEEP   8
#define SVC_MAX_ARGS   8
#define SVC_INT_BUFSZ 12
_Static_assert(SVC_MAX_KEEP <= 8, "packed_slots holds at most 8 cap slots");

struct svc_cap_spec {
  int    src_cap;
  uint32 rights;
  uint64 badge;
};

static int
spawn_service(const char *path, const char *name, int tier,
              const struct svc_cap_spec *caps, int ncaps,
              const int *extra_args, int nextra)
{
  if(ncaps < 0 || ncaps > SVC_MAX_KEEP ||
     nextra < 0 || ncaps + nextra > SVC_MAX_ARGS)
    return -1;

  int boot_raw = ipc_ep_create();
  if(boot_raw < 0)
    return -1;
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ipc_close(boot_raw);
  if(boot_srv < 0 || boot_cli < 0){
    if(boot_srv >= 0) ipc_close(boot_srv);
    if(boot_cli >= 0) ipc_close(boot_cli);
    return -1;
  }

  int pid = fork_svc();
  if(pid < 0){
    ipc_close(boot_srv);
    ipc_close(boot_cli);
    return -1;
  }
  if(pid == 0){
    int keep_boot[1] = { boot_cli };
    close_all_except_list(keep_boot, 1);

    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.tag = 1;
    if(ipc_call_caps(boot_cli, &req, &resp, ncaps) != EIPC_OK || resp.status != 0)
      exit(1);
    ipc_close(boot_cli);

    char bufs[SVC_MAX_ARGS][SVC_INT_BUFSZ];
    char *sargv[SVC_MAX_ARGS + 2];
    sargv[0] = (char *)name;
    for(int i = 0; i < ncaps; i++){
      int slot = (int)((resp.data[0] >> (i * 8)) & 0xffU);
      fmt_int(slot, bufs[i]);
      sargv[i + 1] = bufs[i];
    }
    for(int i = 0; i < nextra; i++){
      fmt_int(extra_args[i], bufs[ncaps + i]);
      sargv[ncaps + i + 1] = bufs[ncaps + i];
    }
    sargv[ncaps + nextra + 1] = 0;
    exec(path, sargv);
    exit(1);
  }

  ipc_close(boot_cli);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  if(ipc_recv(boot_srv, &req) != EIPC_OK || req.rcvid == 0 || req.sender_pid != pid){
    ipc_close(boot_srv);
    kill(pid);
    return -1;
  }

  // Assign the child's process topology tier while it is frozen in BLOCKED_REPLY
  // BEFORE injecting CAP_R on svc_eps[], so ep->receiver already carries its final
  // DAG tier the instant it becomes visible to concurrent callers.
  if(proc_set_tier(pid, tier) < 0){
    ipc_close(boot_srv);
    kill(pid);
    return -1;
  }

  uint64 packed_slots = 0;
  int ok = 1;
  for(int i = 0; i < ncaps; i++){
    int slot = ipc_grant_cap(req.rcvid, caps[i].src_cap,
                             caps[i].rights, caps[i].badge);
    if(slot < 0){
      ok = 0;
      break;
    }
    packed_slots |= ((uint64)(slot & 0xff) << (i * 8));
  }

  resp.status = ok ? 0 : -1;
  resp.data[0] = packed_slots;
  ipc_reply(req.rcvid, &resp);
  ipc_close(boot_srv);
  if(!ok){
    kill(pid);
    return -1;
  }
  return pid;
}

static int
launch_uartd(void)
{
  if(svc_eps[SVC_UART] < 0 || svc_eps[SVC_CONSOLE] < 0)
    return -1;

  struct svc_cap_spec caps[2] = {
    { svc_eps[SVC_UART],    CAP_R, 0 },
    { svc_eps[SVC_CONSOLE], CAP_N, 0 },
  };
  int pid = spawn_service("/boot/uartd", "uartd", svc_tiers[SVC_UART],
                          caps, 2, 0, 0);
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

  struct svc_cap_spec caps[3] = {
    { svc_eps[SVC_CONSOLE], CAP_R, 0 },
    { svc_eps[SVC_UART],    CAP_W, 0 },
    { svc_eps[SVC_VFS],     CAP_N, 0 },
  };
  int pid = spawn_service("/boot/consoled", "consoled", svc_tiers[SVC_CONSOLE],
                          caps, 3, 0, 0);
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

  struct svc_cap_spec caps[1] = {
    { svc_eps[SVC_BLK], CAP_R, 0 },
  };
  int extra[1] = { DEV_ID_BLK0 };
  int pid = spawn_service("/boot/virtio_diskd", "virtio_diskd",
                          svc_tiers[SVC_BLK], caps, 1, extra, 1);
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

  struct svc_cap_spec caps[3] = {
    { svc_eps[id],          CAP_R, 0 },
    { svc_eps[SVC_BLK],     CAP_W, vol_badge },
    { svc_eps[SVC_CONSOLE], CAP_W, 0 },
  };
  int ncaps = with_console ? 3 : 2;
  int pid = spawn_service(path, name, svc_tiers[id], caps, ncaps, 0, 0);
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

  uint64 vfs_epoch = ++vfs_client_epoch;
  if(vfs_epoch == 0)
    return -1;

  struct svc_cap_spec caps[6] = {
    { svc_eps[SVC_VFS],     CAP_R, 0 },
    { svc_eps[SVC_VFS],     CAP_W, 0 },
    { svc_eps[SVC_CONSOLE], CAP_W, 0 },
    { svc_eps[SVC_XV6FS],   CAP_W, vfs_epoch },
    { svc_eps[SVC_EXT2],    CAP_W, vfs_epoch },
    { svc_eps[SVC_FAT32],   CAP_W, vfs_epoch },
  };
  int pid = spawn_service("/boot/vfsd", "vfsd", svc_tiers[SVC_VFS],
                          caps, 6, 0, 0);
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
//   on svc_eps[], ep->receiver clears immediately when a service exits and
//   ep->receiver_epoch advances on restart, waking queued senders with
//   EIPC_DEAD and invalidating stale kernel bindings without freeing ep.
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
    // ipc_ep_create() returns pure CAP_GRANT_R | CAP_GRANT_W (ep->receiver == 0);
    // mint CAP_W | CAP_GRANT_R | CAP_GRANT_W so resident daemons keep send_refs > 0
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

// init: Root capability supervisor (PID 1).
// Cold-spawns and supervises the 8 resident microkernel services from a
// declarative least-privilege manifest table, handles fault-isolated service
// recovery with exponential backoff and crash-loop circuit breaking, and
// maintains the interactive shell session.

#include "kernel/include/types.h"
#include "include/stat.h"
#include "kernel/include/param.h"
#include "include/fs_param.h"
#include "include/fs.h"
#include "include/file.h"
#include "include/fcntl.h"
#include "kernel/include/ipc.h"
#include "kernel/include/devdrv.h"
#include "kernel/include/syscall.h"
#include "abi/pm_abi.h"
#include "abi/uart_abi.h"
#include "abi/console_abi.h"
#include "abi/vfs_abi.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "user/srv/init_loader.h"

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

#define SVC_BIT(id)              (1U << (id))
#define SVC_MAX_TMPL_CAPS        5
#define SVC_INT_BUFSZ            12

// Strict process-bound DAG dependency topology tiers enforced by kernel IPC truncation:
//   untiered (init / sh / ordinary user apps == PROC_TIER_FREE == 0; user sub-tiers 1..99)
//   -> procd (105)
//   -> vfsd (110)
//      |-> consoled (120) -> uartd (130)
//      \-> {xv6fsd, ext2d, fat32d} (120) -> virtio_diskd (130)
#define SVC_TIER_PROC            105
#define SVC_TIER_VFS             110
#define SVC_TIER_FS              120
#define SVC_TIER_CONSOLE         120
#define SVC_TIER_DRV             130

#define SVC_RAPID_WINDOW_TICKS   50
#define SVC_MAX_RAPID_RESTARTS   5

#define CAP_TMPL_OPT             (1U << 0) // omit if target endpoint was closed
#define CAP_TMPL_VFS_EPOCH       (1U << 1) // stamp monotonic vfs_client_epoch badge

#define SVC_FLAG_GRANT_PM        (1U << 0) // grant SYSCALL_MASK_TASK | SYSCALL_MASK_PM + non-restartable TCB
#define SVC_FLAG_PASS_DEV_ARG    (1U << 1) // pass decimal dev_id as argv[1]
#define SVC_FLAG_STDIO_DEP       (1U << 2) // reopen init stdio once console stack recovers

#define VFS_NOTIFY_CONSOLE_IO    (VFS_NOTIFY_CONSOLE_RX | VFS_NOTIFY_CONSOLE_TX)

struct svc_cap_tmpl {
  const char *name;
  enum svc_id ep_id;
  uint32      rights;
  uint32      flags;
  uint64      badge;
};

struct svc_manifest {
  const char         *name;
  int                 tier;
  int                 dev_id;
  uint32              flags;
  uint64              ping_op;
  uint32              open_deps;
  uint32              ready_deps;
  uint64              down_notify;
  uint64              restart_notify;
  int                 ncaps;
  struct svc_cap_tmpl caps[SVC_MAX_TMPL_CAPS];
};

// Declarative microkernel service topology & capability manifest.
static const struct svc_manifest svcs[SVC_COUNT] = {
  [SVC_PROC] = {
    .name       = "procd",
    .tier       = SVC_TIER_PROC,
    .flags      = SVC_FLAG_GRANT_PM,
    .ping_op    = PM_OP_PING,
    .open_deps  = SVC_BIT(SVC_VFS),
    .ncaps      = 2,
    .caps       = {
      { CAP_NAME_SELF, SVC_PROC, CAP_R, 0, 0 },
      { CAP_NAME_VFSD, SVC_VFS,  CAP_W, 0, VFS_BADGE_PM },
    },
  },
  [SVC_UART] = {
    .name           = "uartd",
    .tier           = SVC_TIER_DRV,
    .dev_id         = DEV_ID_UART0,
    .flags          = SVC_FLAG_STDIO_DEP,
    .ping_op        = UART_OP_PING,
    .open_deps      = SVC_BIT(SVC_CONSOLE),
    .down_notify    = VFS_NOTIFY_CONSOLE_IO,
    .restart_notify = VFS_NOTIFY_CONSOLE_IO,
    .ncaps          = 2,
    .caps           = {
      { CAP_NAME_SELF,     SVC_UART,    CAP_R, 0, 0 },
      { CAP_NAME_CONSOLED, SVC_CONSOLE, CAP_N, 0, 0 },
    },
  },
  [SVC_CONSOLE] = {
    .name           = "consoled",
    .tier           = SVC_TIER_CONSOLE,
    .flags          = SVC_FLAG_STDIO_DEP,
    .ping_op        = CONSOLE_OP_PING,
    .open_deps      = SVC_BIT(SVC_UART) | SVC_BIT(SVC_VFS),
    .ready_deps     = SVC_BIT(SVC_UART),
    .down_notify    = VFS_NOTIFY_CONSOLE_IO,
    .restart_notify = VFS_NOTIFY_CONSOLE_IO,
    .ncaps          = 3,
    .caps           = {
      { CAP_NAME_SELF,  SVC_CONSOLE, CAP_R, 0, 0 },
      { CAP_NAME_UARTD, SVC_UART,    CAP_W, 0, 0 },
      { CAP_NAME_VFSD,  SVC_VFS,     CAP_N, 0, 0 },
    },
  },
  [SVC_BLK] = {
    .name    = "virtio_diskd",
    .tier    = SVC_TIER_DRV,
    .dev_id  = DEV_ID_BLK0,
    .flags   = SVC_FLAG_PASS_DEV_ARG,
    .ping_op = BLK_OP_PING,
    .ncaps   = 1,
    .caps    = {
      { CAP_NAME_SELF, SVC_BLK, CAP_R, 0, 0 },
    },
  },
  [SVC_XV6FS] = {
    .name           = "xv6fsd",
    .tier           = SVC_TIER_FS,
    .flags          = SVC_FLAG_STDIO_DEP,
    .ping_op        = FS_OP_PING,
    .open_deps      = SVC_BIT(SVC_BLK),
    .ready_deps     = SVC_BIT(SVC_BLK),
    .down_notify    = VFS_NOTIFY_ROOT_DOWN,
    .restart_notify = VFS_NOTIFY_ROOT_RESTART,
    .ncaps          = 2,
    .caps           = {
      { CAP_NAME_SELF, SVC_XV6FS, CAP_R, 0, 0 },
      { CAP_NAME_BLKD, SVC_BLK,   CAP_W, 0, BLK_VOL_XV6 },
    },
  },
  [SVC_EXT2] = {
    .name           = "ext2d",
    .tier           = SVC_TIER_FS,
    .ping_op        = FS_OP_PING,
    .open_deps      = SVC_BIT(SVC_BLK),
    .ready_deps     = SVC_BIT(SVC_BLK),
    .down_notify    = VFS_NOTIFY_EXT2_DOWN,
    .restart_notify = VFS_NOTIFY_EXT2_RESTART,
    .ncaps          = 2,
    .caps           = {
      { CAP_NAME_SELF, SVC_EXT2, CAP_R, 0, 0 },
      { CAP_NAME_BLKD, SVC_BLK,  CAP_W, 0, BLK_VOL_EXT2 },
    },
  },
  [SVC_FAT32] = {
    .name           = "fat32d",
    .tier           = SVC_TIER_FS,
    .ping_op        = FS_OP_PING,
    .open_deps      = SVC_BIT(SVC_BLK),
    .ready_deps     = SVC_BIT(SVC_BLK),
    .down_notify    = VFS_NOTIFY_FAT32_DOWN,
    .restart_notify = VFS_NOTIFY_FAT32_RESTART,
    .ncaps          = 2,
    .caps           = {
      { CAP_NAME_SELF, SVC_FAT32, CAP_R, 0, 0 },
      { CAP_NAME_BLKD, SVC_BLK,   CAP_W, 0, BLK_VOL_FAT32 },
    },
  },
  [SVC_VFS] = {
    .name       = "vfsd",
    .tier       = SVC_TIER_VFS,
    .flags      = SVC_FLAG_STDIO_DEP,
    .ping_op    = VFS_OP_PING,
    .open_deps  = SVC_BIT(SVC_CONSOLE) | SVC_BIT(SVC_XV6FS),
    .ready_deps = SVC_BIT(SVC_CONSOLE) | SVC_BIT(SVC_XV6FS) |
                  SVC_BIT(SVC_EXT2)    | SVC_BIT(SVC_FAT32),
    .ncaps      = 5,
    .caps       = {
      { CAP_NAME_SELF,     SVC_VFS,     CAP_R, 0, 0 },
      { CAP_NAME_CONSOLED, SVC_CONSOLE, CAP_W, 0, 0 },
      { CAP_NAME_XV6FSD,   SVC_XV6FS,   CAP_W, CAP_TMPL_VFS_EPOCH, 0 },
      { CAP_NAME_EXT2D,    SVC_EXT2,    CAP_W, CAP_TMPL_OPT | CAP_TMPL_VFS_EPOCH, 0 },
      { CAP_NAME_FAT32D,   SVC_FAT32,   CAP_W, CAP_TMPL_OPT | CAP_TMPL_VFS_EPOCH, 0 },
    },
  },
};

// Master endpoint capabilities retained privately by init for crash recovery.
// Never inherited by sh or ordinary user processes.
static int svc_eps[SVC_COUNT];
static int svc_pids[SVC_COUNT];
static uint svc_last_restart[SVC_COUNT];
static int svc_crash_streak[SVC_COUNT];
static int dev_irqs[NDEV_ID];
static int procd_cli_cap = -1;
static int vfs_cli_cap = -1;
static int sh_pid = -1;
static uint sh_last_spawn;
static uint64 vfs_client_epoch;
static int init_stdio_ok;
static char *sh_argv[] = { "sh", 0 };

static void
fmt_int(int val, char *buf)
{
  char tmp[SVC_INT_BUFSZ];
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
notify_vfs(uint64 bits)
{
  if(bits == 0 || svc_eps[SVC_VFS] < 0 || svc_pids[SVC_VFS] <= 0)
    return;
  int ncap = ipc_cap_mint(svc_eps[SVC_VFS], CAP_N, 0);
  if(ncap >= 0){
    ipc_notify(ncap, bits);
    ipc_close(ncap);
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
      notify_vfs(svcs[i].down_notify);
      return;
    }
  }
}

static void
close_svc_endpoint(enum svc_id id)
{
  if(svc_eps[id] >= 0){
    ipc_close(svc_eps[id]);
    svc_eps[id] = -1;
  }
  svc_pids[id] = -1;
  notify_vfs(svcs[id].down_notify);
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

// Sleep for `ticks` while continuing to reap any exiting service/user zombies.
// Uses a short-lived helper from the reserved NPROC_SVC pool so init can still
// drain orphaned user zombies even when NPROC_USER is 100% exhausted.
static void
sleep_and_reap(int ticks)
{
  if(ticks <= 0)
    ticks = 1;
  int timer_pid = fork_frozen(0, FORK_CLEAN_CAPS);
  if(timer_pid == 0){
    pause(ticks);
    exit(0);
  }
  if(timer_pid < 0){
    pause(ticks);
    return;
  }
  if(pm_register_svc(timer_pid, PROC_TIER_FREE) < 0 ||
     proc_resume(timer_pid, 0) < 0){
    (void)proc_abort(timer_pid);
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
  int fd1 = dup(0);
  int fd2 = dup(0);
  if(fd1 == 1 && fd2 == 2)
    init_stdio_ok = 1;
}

static int
service_deps_open(enum svc_id id)
{
  if(svc_eps[id] < 0)
    return 0;
  uint32 mask = svcs[id].open_deps;
  for(int i = 0; i < SVC_COUNT; i++){
    if((mask & SVC_BIT(i)) && svc_eps[i] < 0)
      return 0;
  }
  return 1;
}

static int
service_deps_ready(enum svc_id id)
{
  uint32 mask = svcs[id].ready_deps;
  for(int i = 0; i < SVC_COUNT; i++){
    if((mask & SVC_BIT(i)) && svc_eps[i] >= 0 && svc_pids[i] <= 0)
      return 0;
  }
  return 1;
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

static int
launch_service(enum svc_id id)
{
  const struct svc_manifest *m = &svcs[id];
  if(!service_deps_open(id) || !init_archive_has(m->name))
    return -1;

  uint64 vfs_epoch = 0;
  for(int i = 0; i < m->ncaps; i++){
    if(m->caps[i].flags & CAP_TMPL_VFS_EPOCH){
      vfs_epoch = ++vfs_client_epoch;
      if(vfs_epoch == 0)
        return -1;
      break;
    }
  }

  char dev_buf[SVC_INT_BUFSZ];
  char *sargv[3];
  sargv[0] = (char *)m->name;
  if(m->flags & SVC_FLAG_PASS_DEV_ARG){
    fmt_int(m->dev_id, dev_buf);
    sargv[1] = dev_buf;
    sargv[2] = 0;
  } else {
    sargv[1] = 0;
  }

  int pid = proc_create();
  if(pid < 0)
    return -1;

  int is_pm = (m->flags & SVC_FLAG_GRANT_PM) != 0;
  int irq = (m->dev_id > 0 && m->dev_id < NDEV_ID) ? dev_irqs[m->dev_id] : 0;
  if(m->dev_id > 0 && irq <= 0){
    (void)proc_abort(pid);
    return -1;
  }

  struct proc_priv priv;
  int need_priv = 0;
  memset(&priv, 0, sizeof(priv));
  if(is_pm){
    priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_TASK | SYSCALL_MASK_PM;
    need_priv = 1;
  } else if(m->dev_id > 0){
    priv.syscall_mask = SYSCALL_MASK_BASE | SYSCALL_MASK_IRQ | SYSCALL_MASK_DEV |
                        (m->dev_id == DEV_ID_BLK0 ? SYSCALL_MASK_DMA : 0);
    priv.irq_mask = (1ULL << irq);
    priv.dev_mask = (1U << m->dev_id);
    need_priv = 1;
  }

  struct proc_exec_commit commit;
  if(init_load_service(pid, m->name, sargv, &commit) < 0 ||
     proc_set_tier(pid, m->tier) < 0 ||
     (need_priv && proc_set_priv(pid, &priv) < 0)){
    (void)proc_abort(pid);
    return -1;
  }

  for(int i = 0; i < m->ncaps; i++){
    const struct svc_cap_tmpl *c = &m->caps[i];
    int ep = svc_eps[c->ep_id];
    if(ep < 0){
      if(c->flags & CAP_TMPL_OPT)
        continue;
      (void)proc_abort(pid);
      return -1;
    }
    uint64 badge = (c->flags & CAP_TMPL_VFS_EPOCH) ? vfs_epoch : c->badge;
    if(ipc_cap_grant(0, pid, ep, c->rights, badge, c->name) < 0){
      (void)proc_abort(pid);
      return -1;
    }
  }

  if(!is_pm && pm_register_svc(pid, m->tier) < 0){
    (void)proc_abort(pid);
    return -1;
  }

  if(proc_resume(pid, &commit) < 0){
    (void)proc_abort(pid);
    return -1;
  }

  if(is_pm){
    procd_cli_cap = ipc_cap_mint(svc_eps[id], CAP_W, PM_BADGE_INIT);
    if(procd_cli_cap < 0 ||
       ipc_cap_set_name(procd_cli_cap, CAP_NAME_PROCD) != EIPC_OK ||
       call_service_ping(procd_cli_cap, m->ping_op) < 0)
      return -1;
  } else {
    if(ping_service(svc_eps[id], m->ping_op) < 0 ||
       pm_publish_svc(pid, m->name) < 0){
      kill_and_reap_spawn(pid);
      return -1;
    }
  }

  svc_pids[id] = pid;
  return pid;
}

static void
recover_one_service(enum svc_id id)
{
  const struct svc_manifest *m = &svcs[id];
  if(svc_eps[id] < 0 || svc_pids[id] > 0 || (m->flags & SVC_FLAG_GRANT_PM))
    return;

  if(!service_deps_open(id)){
    close_svc_endpoint(id);
    if(console_alive())
      printf("init: failed to restart %s, endpoint closed\n", m->name);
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
      printf("init: %s crash loop detected, endpoint closed\n", m->name);
    return;
  }

  if(svc_crash_streak[id] > 1)
    sleep_and_reap((svc_crash_streak[id] - 1) * 2);

  if(!service_deps_ready(id))
    return;
  if(!service_deps_open(id)){
    close_svc_endpoint(id);
    if(console_alive())
      printf("init: failed to restart %s, endpoint closed\n", m->name);
    return;
  }

  int npid = launch_service(id);
  if(npid < 0)
    return;

  if(svc_pids[SVC_VFS] > 0){
    uint64 bits = m->restart_notify;
    if(id == SVC_BLK){
      for(int j = 0; j < SVC_COUNT; j++){
        if((svcs[j].ready_deps & SVC_BIT(SVC_BLK)) && svc_pids[j] > 0)
          bits |= svcs[j].restart_notify;
      }
    }
    notify_vfs(bits);
  }

  if(id == SVC_VFS ||
     (!init_stdio_ok && (m->flags & SVC_FLAG_STDIO_DEP) && console_alive()))
    reopen_init_stdio();

  if(console_alive())
    printf("init: restarted %s (pid %d)\n", m->name, npid);
}

static int
bootstrap_core_services(void)
{
  if(init_archive_init() < 0)
    return -1;

  for(int i = 0; i < SVC_COUNT; i++){
    int dev_id = svcs[i].dev_id;
    if(dev_id > 0 && dev_irqs[dev_id] <= 0){
      struct dev_info info;
      if(devinfo(dev_id, &info) < 0 || info.irq <= 0)
        return -1;
      dev_irqs[dev_id] = info.irq;
    }
    svc_eps[i] = ipc_ep_create();
    svc_pids[i] = -1;
    svc_last_restart[i] = 0;
    svc_crash_streak[i] = 0;
    if(svc_eps[i] < 0)
      return -1;
  }

  for(int i = 0; i < SVC_COUNT; i++){
    if(launch_service((enum svc_id)i) < 0)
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
          execve("/sh", sh_argv, sh_envp);
          if(console_alive())
            printf("init: exec sh failed\n");
          exit(1);
        }
        sh_pid = pid;
      }
    }

    if(has_pending_services())
      continue;

    int wpid = wait((int *)0);
    if(wpid < 0){
      pause(10);
      continue;
    }
    note_child_exit(wpid);
  }
}

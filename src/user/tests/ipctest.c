#include "kernel/include/types.h"
#include "kernel/include/memlayout.h"
#include "kernel/include/ipc.h"
#include "kernel/include/irq.h"
#include "abi/vfs_abi.h"
#include "user/lib/user.h"

static void
assert_eq_impl(long actual, long expected, const char *msg, int line)
{
  if(actual != expected){
    printf("FAIL [ipctest.c:%d] %s: got %ld, expected %ld\n",
           line, msg, actual, expected);
    exit(1);
  }
}

#define ASSERT_EQ(actual, expected, msg) \
  assert_eq_impl((long)(actual), (long)(expected), (msg), __LINE__)

struct cap_grant_spec {
  int    src_cap;
  uint32 rights;
  uint64 badge;
};

// Fork a child process and deliver specs[0..nspecs-1] directly into it via
// ipc_grant_cap() over a private 1-shot bootstrap endpoint (no CAP_R or
// CAP_GRANT_* ever crosses fork()).
// Returns child PID (> 0) in parent, 0 in child with installed slots in out_slots[].
static int
fork_with_caps_tiered(const struct cap_grant_spec *specs, int nspecs,
                      int *out_slots, int tier)
{
  ASSERT_EQ(nspecs >= 0 && nspecs <= 8, 1, "nspecs within packed bounds");

  int boot_raw = ipc_ep_create();
  ASSERT_EQ(boot_raw >= 0, 1, "boot_raw create");
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ASSERT_EQ(ipc_close(boot_raw), EIPC_OK, "close boot_raw");
  ASSERT_EQ(boot_srv >= 0 && boot_cli >= 0, 1, "mint boot caps");

  int pid = fork();
  ASSERT_EQ(pid >= 0, 1, "fork_with_caps fork");
  if(pid == 0){
    int vcap = vfs_cap();
    for(int i = 0; i < NOIPC; i++){
      if(i != boot_cli && i != vcap)
        ipc_close(i);
    }
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.tag = 1;
    ASSERT_EQ(ipc_call_caps(boot_cli, &req, &resp, nspecs), EIPC_OK, "child boot call_caps");
    ASSERT_EQ(resp.status, 0, "child boot grant status");
    ASSERT_EQ(ipc_close(boot_cli), EIPC_OK, "child close boot_cli");
    for(int i = 0; i < nspecs; i++)
      out_slots[i] = (int)((resp.data[0] >> (i * 8)) & 0xffU);
    return 0;
  }

  ASSERT_EQ(ipc_close(boot_cli), EIPC_OK, "parent close boot_cli");
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  ASSERT_EQ(ipc_recv(boot_srv, &req), EIPC_OK, "parent boot recv");
  ASSERT_EQ(req.sender_pid, pid, "boot handshake sender_pid");
  if(tier > PROC_TIER_FREE)
    ASSERT_EQ(proc_set_tier(pid, tier), 0, "parent bootstrap proc_set_tier");

  uint64 packed = 0;
  for(int i = 0; i < nspecs; i++){
    int slot = ipc_grant_cap(req.rcvid, specs[i].src_cap,
                             specs[i].rights, specs[i].badge);
    ASSERT_EQ(slot >= 0, 1, "parent ipc_grant_cap");
    packed |= ((uint64)(slot & 0xff) << (i * 8));
  }
  resp.status = 0;
  resp.data[0] = packed;
  ASSERT_EQ(ipc_reply(req.rcvid, &resp), EIPC_OK, "parent boot reply");
  ASSERT_EQ(ipc_close(boot_srv), EIPC_OK, "parent close boot_srv");
  return pid;
}

static int
fork_with_caps(const struct cap_grant_spec *specs, int nspecs, int *out_slots)
{
  return fork_with_caps_tiered(specs, nspecs, out_slots, PROC_TIER_FREE);
}

// 1. Test factory ep_create, single-CAP_R uniqueness, badge monotonicity & fork CLOFORK
static void
test_cap_permissions_and_badge(void)
{
  printf("[1/15] testing single-CAP_R, badge monotonicity & fork CLOFORK... ");

  // ipc_ep_create() returns pure control-plane CAP_GRANT_R | CAP_GRANT_W.
  int master = ipc_ep_create();
  ASSERT_EQ(master >= 0, 1, "ipc_ep_create factory");

  struct ipc_request_msg m;
  struct ipc_reply_msg r;
  memset(&m, 0, sizeof(m));
  memset(&r, 0, sizeof(r));
  ASSERT_EQ(ipc_recv(master, &m), EIPC_PERM, "factory cannot recv");
  ASSERT_EQ(ipc_send(master, &m), EIPC_PERM, "factory cannot send");
  ASSERT_EQ(ipc_call(master, &m, &r), EIPC_PERM, "factory cannot call");
  ASSERT_EQ(ipc_notify(master, 1), EIPC_PERM, "factory cannot notify");

  // CAP_R / CAP_GRANT_R reject non-zero badges; at most ONE CAP_R may exist.
  ASSERT_EQ(ipc_cap_mint(master, CAP_R, 1), EIPC_INVAL, "CAP_R non-zero badge rejected");
  ASSERT_EQ(ipc_cap_mint(master, CAP_GRANT_R, 1), EIPC_INVAL, "CAP_GRANT_R non-zero badge rejected");

  int rcap = ipc_cap_mint(master, CAP_R, 0);
  ASSERT_EQ(rcap >= 0, 1, "mint sole CAP_R");
  ASSERT_EQ(ipc_cap_mint(master, CAP_R, 0), EIPC_BUSY, "second CAP_R rejected with EIPC_BUSY");

  // Scoped CAP_GRANT_W badge monotonicity: non-zero badge cannot be forged or cleared.
  int scoped_gw = ipc_cap_mint(master, CAP_GRANT_W, 0xCAFE1234ULL);
  ASSERT_EQ(scoped_gw >= 0, 1, "mint scoped CAP_GRANT_W");
  ASSERT_EQ(ipc_cap_mint(scoped_gw, CAP_W, 0x9999ULL), EIPC_PERM, "badge forgery blocked");
  ASSERT_EQ(ipc_cap_mint(scoped_gw, CAP_W, 0), EIPC_PERM, "badge clearing blocked");
  int send_only = ipc_cap_mint(scoped_gw, CAP_W, 0xCAFE1234ULL);
  ASSERT_EQ(send_only >= 0, 1, "mint preserving scoped badge");
  ASSERT_EQ(ipc_close(scoped_gw), EIPC_OK, "close scoped_gw");

  // NULL message pointer rejected on ipc_send & ipc_recv.
  ASSERT_EQ(ipc_send(send_only, 0), EIPC_INVAL, "NULL ipc_send rejected");
  ASSERT_EQ(ipc_recv(rcap, 0), EIPC_INVAL, "NULL ipc_recv rejected");
  ASSERT_EQ(ipc_recv(send_only, &m), EIPC_PERM, "recv on CAP_W-only cap");
  ASSERT_EQ(ipc_cap_mint(send_only, CAP_W, 0xCAFE1234ULL), EIPC_PERM, "mint without CAP_GRANT_W");

  // Combined CAP_W | CAP_GRANT_W must ALSO be non-inheritable across fork().
  int sup_w = ipc_cap_mint(master, CAP_W | CAP_GRANT_W, 0);
  ASSERT_EQ(sup_w >= 0, 1, "mint CAP_W|CAP_GRANT_W");

  int pid = fork();
  if(pid == 0){
    // CAP_R and CAP_GRANT_* slots were NOT inherited across fork()!
    ASSERT_EQ(ipc_close(master), EIPC_INVAL, "factory not inherited across fork");
    ASSERT_EQ(ipc_close(rcap), EIPC_INVAL, "CAP_R not inherited across fork");
    ASSERT_EQ(ipc_close(sup_w), EIPC_INVAL, "CAP_W|CAP_GRANT_W not inherited across fork");

    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = IPC_TAG_NOTIFY;
    ASSERT_EQ(ipc_send(send_only, &req), EIPC_INVAL, "spoofed IPC_TAG_NOTIFY rejected");

    req.tag = 42;
    req.badge = 0xDEADBEEFULL;
    req.notify = 0xFEEDFACEULL;
    req.data[0] = 999;
    ASSERT_EQ(ipc_send(send_only, &req), EIPC_OK, "child ipc_send on inherited CAP_W");
    ASSERT_EQ(ipc_close(send_only), EIPC_OK, "child close send_only");
    exit(0);
  }

  ASSERT_EQ(ipc_close(send_only), EIPC_OK, "parent close send_only");
  ASSERT_EQ(ipc_close(sup_w), EIPC_OK, "parent close sup_w");
  ASSERT_EQ(ipc_recv(rcap, &m), EIPC_OK, "parent ipc_recv");
  ASSERT_EQ(m.tag, 42, "received tag");
  ASSERT_EQ(m.badge, 0xCAFE1234ULL, "kernel overwrote forged badge");
  ASSERT_EQ(m.notify, 0, "kernel cleared forged notify field");
  ASSERT_EQ(m.data[0], 999, "received payload");

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "child exit status");
  ASSERT_EQ(ipc_close(rcap), EIPC_OK, "close rcap");
  ASSERT_EQ(ipc_close(master), EIPC_OK, "close master");
  printf("OK\n");
}

// 2. Test synchronous rendezvous (both slow/fast paths) & sender EOF
static void
test_sync_send_recv_eof(void)
{
  printf("[2/15] testing sync send/recv & no-sender EOF... ");

  int master = ipc_ep_create();
  int recv_only = ipc_cap_mint(master, CAP_R, 0);
  int send_only = ipc_cap_mint(master, CAP_W, 0x77);
  ASSERT_EQ(ipc_close(master), EIPC_OK, "close master");

  int pid = fork();
  if(pid == 0){
    // recv_only (CAP_R) is automatically stripped in child; only send_only remains.
    ASSERT_EQ(ipc_close(recv_only), EIPC_INVAL, "CAP_R absent in child");
    struct ipc_request_msg msg;
    memset(&msg, 0, sizeof(msg));

    pause(2);
    msg.tag = 1;
    msg.data[0] = 0xAAAA;
    ASSERT_EQ(ipc_send(send_only, &msg), EIPC_OK, "send 1");

    msg.tag = 2;
    msg.data[0] = 0xBBBB;
    ASSERT_EQ(ipc_send(send_only, &msg), EIPC_OK, "send 2");

    ipc_close(send_only);
    exit(0);
  }

  ipc_close(send_only);
  struct ipc_request_msg rmsg;
  ASSERT_EQ(ipc_recv(recv_only, &rmsg), EIPC_OK, "recv 1");
  ASSERT_EQ(rmsg.tag, 1, "msg 1 tag");
  ASSERT_EQ(rmsg.data[0], 0xAAAA, "msg 1 data");

  pause(2);
  ASSERT_EQ(ipc_recv(recv_only, &rmsg), EIPC_OK, "recv 2");
  ASSERT_EQ(rmsg.tag, 2, "msg 2 tag");
  ASSERT_EQ(rmsg.data[0], 0xBBBB, "msg 2 data");

  ASSERT_EQ(ipc_recv(recv_only, &rmsg), EIPC_DEAD, "recv EOF after last sender closes");
  ipc_close(recv_only);

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "child status");
  printf("OK\n");
}

// 3. Test multi-client concurrent RPC against a single ipc_reply_recv server
static void
test_concurrent_rpc(void)
{
  printf("[3/15] testing 4-client concurrent RPC (ipc_call + ipc_reply_recv)... ");

  const int NCLIENTS = 4;
  const int NITER = 150;
  const uint64 OP_ADD_MUL = 10;
  const uint64 OP_STOP = 99;

  int srv_ep = ipc_ep_create();
  int admin_cap = ipc_cap_mint(srv_ep, CAP_W, 1);
  struct cap_grant_spec spec = { srv_ep, CAP_R, 0 };
  int srv_recv = -1;
  int srv_pid = fork_with_caps(&spec, 1, &srv_recv);
  if(srv_pid == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    uint64 prev_rcvid = 0;
    for(;;){
      int rc = ipc_reply_recv(srv_recv, prev_rcvid, prev_rcvid ? &rep : 0, &req);
      ASSERT_EQ(rc, EIPC_OK, "server reply_recv");
      if(req.tag == OP_STOP){
        memset(&rep, 0, sizeof(rep));
        rep.status = EIPC_OK;
        rep.data[0] = 0x55AA;
        ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "final shutdown reply");
        break;
      }
      ASSERT_EQ(req.tag, OP_ADD_MUL, "server expected OP_ADD_MUL");
      memset(&rep, 0, sizeof(rep));
      rep.status = EIPC_OK;
      rep.data[0] = (req.data[0] + req.data[1]) * req.badge;
      rep.data[1] = req.badge;
      prev_rcvid = req.rcvid;
    }
    ipc_close(srv_recv);
    exit(0);
  }

  for(int c = 0; c < NCLIENTS; c++){
    uint64 badge = 100 + c;
    int cli_cap = ipc_cap_mint(srv_ep, CAP_W, badge);
    int pid = fork();
    if(pid == 0){
      for(int i = 0; i < NITER; i++){
        struct ipc_request_msg req;
        struct ipc_reply_msg resp;
        memset(&req, 0, sizeof(req));
        req.tag = OP_ADD_MUL;
        req.data[0] = i;
        req.data[1] = c * 10;
        ASSERT_EQ(ipc_call(cli_cap, &req, &resp), EIPC_OK, "client ipc_call");
        ASSERT_EQ(resp.status, EIPC_OK, "rpc reply status");
        uint64 expected = (uint64)(i + c * 10) * badge;
        ASSERT_EQ(resp.data[0], expected, "rpc computed value");
        ASSERT_EQ(resp.data[1], badge, "rpc echoed client badge");
      }
      ipc_close(cli_cap);
      exit(0);
    }
    ipc_close(cli_cap);
  }

  for(int c = 0; c < NCLIENTS; c++){
    int st = 0;
    wait(&st);
    ASSERT_EQ(st, 0, "client exit status");
  }

  ipc_close(srv_ep);
  struct ipc_request_msg stop_req;
  struct ipc_reply_msg stop_resp;
  memset(&stop_req, 0, sizeof(stop_req));
  stop_req.tag = OP_STOP;
  ASSERT_EQ(ipc_call(admin_cap, &stop_req, &stop_resp), EIPC_OK, "admin stop call");
  ASSERT_EQ(stop_resp.status, EIPC_OK, "stop reply status");
  ASSERT_EQ(stop_resp.data[0], 0x55AA, "stop reply magic");
  ipc_close(admin_cap);

  int srv_st = 0;
  wait(&srv_st);
  ASSERT_EQ(srv_st, 0, "server exit status");
  printf("OK\n");
}

// 4. Test 3-tier chained microkernel RPC: App -> FS Server -> Disk Driver
static void
test_chained_three_tier_rpc(void)
{
  printf("[4/15] testing 3-tier chained RPC (App -> FS -> Disk)... ");

  int fs_ep = ipc_ep_create();
  int disk_ep = ipc_ep_create();
  int fs_client_cap = ipc_cap_mint(fs_ep, CAP_W, 0x2001);
  int disk_pin = ipc_cap_mint(disk_ep, CAP_W, 0);

  struct cap_grant_spec disk_spec = { disk_ep, CAP_R, 0 };
  int disk_recv = -1;
  if(fork_with_caps(&disk_spec, 1, &disk_recv) == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    ASSERT_EQ(ipc_recv(disk_recv, &req), EIPC_OK, "disk recv");
    ASSERT_EQ(req.badge, 0x3001, "disk verified FS badge");
    ASSERT_EQ(req.tag, 0xD15C, "disk read opcode");

    memset(&rep, 0, sizeof(rep));
    rep.status = EIPC_OK;
    rep.data[0] = req.data[0] * 4096 + 0xABCD;
    ASSERT_EQ(ipc_reply(0, &rep), EIPC_INVAL, "zero rcvid rejected");
    ASSERT_EQ(ipc_reply(req.rcvid, 0), EIPC_INVAL, "null reply rejected");
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "disk reply");
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_DEAD, "duplicate reply with spent rcvid");
    ipc_close(disk_recv);
    exit(0);
  }

  struct cap_grant_spec fs_specs[2] = {
    { fs_ep,   CAP_R, 0 },
    { disk_ep, CAP_W, 0x3001 },
  };
  int fs_slots[2];
  if(fork_with_caps(fs_specs, 2, fs_slots) == 0){
    int fs_recv = fs_slots[0];
    int disk_cli = fs_slots[1];
    struct ipc_request_msg app_req, disk_req;
    struct ipc_reply_msg disk_resp, app_rep;
    ASSERT_EQ(ipc_recv(fs_recv, &app_req), EIPC_OK, "fs recv from app");
    ASSERT_EQ(app_req.badge, 0x2001, "fs verified App badge");

    memset(&disk_req, 0, sizeof(disk_req));
    disk_req.tag = 0xD15C;
    disk_req.data[0] = app_req.data[0] + 10;
    ASSERT_EQ(ipc_call(disk_cli, &disk_req, &disk_resp), EIPC_OK, "fs -> disk call");
    ASSERT_EQ(disk_resp.status, EIPC_OK, "disk reply status");

    memset(&app_rep, 0, sizeof(app_rep));
    app_rep.status = EIPC_OK;
    app_rep.data[0] = disk_resp.data[0] + 1;
    ASSERT_EQ(ipc_reply(app_req.rcvid, &app_rep), EIPC_OK, "fs -> app reply");

    ipc_close(disk_cli);
    ipc_close(fs_recv);
    exit(0);
  }

  ipc_close(disk_pin);
  ipc_close(fs_ep);
  ipc_close(disk_ep);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 1;
  req.data[0] = 5;
  ASSERT_EQ(ipc_call(fs_client_cap, &req, &resp), EIPC_OK, "app -> fs call");
  ASSERT_EQ(resp.status, EIPC_OK, "app reply status");
  ASSERT_EQ(resp.data[0], 15 * 4096 + 0xABCD + 1, "end-to-end 3-tier result");
  ipc_close(fs_client_cap);

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "tier child 1");
  wait(&st);
  ASSERT_EQ(st, 0, "tier child 2");
  printf("OK\n");
}

// 5. Test kill() unlink safety & server crash recovery
static void
test_kill_and_crash_recovery(void)
{
  printf("[5/15] testing kill() queue unlink & server crash recovery... ");

  int ep = ipc_ep_create();
  int rcap = ipc_cap_mint(ep, CAP_R, 0);
  int send_cap = ipc_cap_mint(ep, CAP_W, 0x88);
  ipc_close(ep);

  int victim = fork();
  if(victim == 0){
    struct ipc_request_msg m;
    memset(&m, 0, sizeof(m));
    m.tag = 0xBAD;
    ipc_send(send_cap, &m);
    exit(0);
  }

  pause(2);
  ASSERT_EQ(kill(victim), 0, "kill blocked sender");
  int st = 0;
  wait(&st);

  int healthy = fork();
  if(healthy == 0){
    struct ipc_request_msg m;
    memset(&m, 0, sizeof(m));
    m.tag = 0x600D;
    ASSERT_EQ(ipc_send(send_cap, &m), EIPC_OK, "healthy send after kill");
    ipc_close(send_cap);
    exit(0);
  }
  ipc_close(send_cap);

  struct ipc_request_msg rmsg;
  ASSERT_EQ(ipc_recv(rcap, &rmsg), EIPC_OK, "recv after victim killed");
  ASSERT_EQ(rmsg.tag, 0x600D, "received healthy message");
  wait(&st);
  ASSERT_EQ(st, 0, "healthy sender exit");
  ipc_close(rcap);

  // Part B: Server crashes mid-RPC while client is in BLOCKED_REPLY
  int crash_ep = ipc_ep_create();
  int crash_cli = ipc_cap_mint(crash_ep, CAP_W, 0x99);
  struct cap_grant_spec cspec = { crash_ep, CAP_R, 0 };
  int crash_srv = -1;
  if(fork_with_caps(&cspec, 1, &crash_srv) == 0){
    struct ipc_request_msg req;
    ASSERT_EQ(ipc_recv(crash_srv, &req), EIPC_OK, "crashing server recv");
    exit(1);
  }
  ipc_close(crash_ep);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 123;
  ASSERT_EQ(ipc_call(crash_cli, &req, &resp), EIPC_DEAD, "client detects dead server");
  ipc_close(crash_cli);
  wait(&st);
  printf("OK\n");
}

// 6. Test asynchronous notifications (coalescing & wakeup)
static void
test_async_notifications(void)
{
  printf("[6/15] testing async notifications (coalescing & wakeup)... ");

  int ep = ipc_ep_create();
  int rcap = ipc_cap_mint(ep, CAP_R, 0);
  int notify_cap = ipc_cap_mint(ep, CAP_N, 0);
  int write_only = ipc_cap_mint(ep, CAP_W, 0);
  ipc_close(ep);

  struct ipc_request_msg dummy_req;
  struct ipc_reply_msg dummy_resp;
  memset(&dummy_req, 0, sizeof(dummy_req));
  memset(&dummy_resp, 0, sizeof(dummy_resp));
  dummy_req.tag = 1;
  ASSERT_EQ(ipc_send(notify_cap, &dummy_req), EIPC_PERM, "CAP_N cannot ipc_send");
  ASSERT_EQ(ipc_call(notify_cap, &dummy_req, &dummy_resp), EIPC_PERM, "CAP_N cannot ipc_call");
  ASSERT_EQ(ipc_recv(notify_cap, &dummy_req), EIPC_PERM, "CAP_N cannot ipc_recv");
  ASSERT_EQ(ipc_notify(write_only, 1ULL), EIPC_PERM, "CAP_W cannot ipc_notify");
  ASSERT_EQ(ipc_close(write_only), EIPC_OK, "close write_only");

  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 0)), EIPC_OK, "notify bit 0");
  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 3)), EIPC_OK, "notify bit 3");
  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 7)), EIPC_OK, "notify bit 7");

  struct ipc_request_msg msg;
  ASSERT_EQ(ipc_recv(rcap, &msg), EIPC_OK, "recv coalesced notify");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "tag is IPC_TAG_NOTIFY");
  ASSERT_EQ(msg.badge, 0, "badge is zero on notify");
  ASSERT_EQ(msg.notify, (1ULL << 0) | (1ULL << 3) | (1ULL << 7), "merged bitmask");

  int pid = fork();
  if(pid == 0){
    pause(2);
    ASSERT_EQ(ipc_notify(notify_cap, 0xF00DULL), EIPC_OK, "child notify wakeup");
    ipc_close(notify_cap);
    exit(0);
  }
  ipc_close(notify_cap);

  ASSERT_EQ(ipc_recv(rcap, &msg), EIPC_OK, "woken by child notify");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "wakeup notify tag");
  ASSERT_EQ(msg.badge, 0, "wakeup notify badge is zero");
  ASSERT_EQ(msg.notify, 0xF00DULL, "wakeup notify bits");
  ipc_close(rcap);

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "notify child exit");
  printf("OK\n");
}

// 7. Test multi-caller rcvid (out-of-order, ABA & 18-caller fan-in)
static void
test_deferred_multi_reply_and_aba(void)
{
  printf("[7/15] testing multi-caller rcvid (out-of-order, ABA & 18-caller fan-in)... ");

  int ep = ipc_ep_create();
  int rcap = ipc_cap_mint(ep, CAP_R, 0);
  for(int i = 0; i < 3; i++){
    int ccap = ipc_cap_mint(ep, CAP_W, 0x500 + i);
    if(fork() == 0){
      struct ipc_request_msg req;
      struct ipc_reply_msg resp;
      memset(&req, 0, sizeof(req));
      req.tag = 10 + i;
      req.data[0] = 100 + i;
      ASSERT_EQ(ipc_call(ccap, &req, &resp), EIPC_OK, "deferred client call");
      ASSERT_EQ(resp.status, EIPC_OK, "deferred reply status");
      ASSERT_EQ(resp.data[0], (uint64)(100 + i) * 10, "out-of-order reply matched right client");
      ipc_close(ccap);
      exit(0);
    }
    ipc_close(ccap);
  }

  struct ipc_request_msg reqs[3];
  struct ipc_reply_msg rep;
  for(int i = 0; i < 3; i++)
    ASSERT_EQ(ipc_recv(rcap, &reqs[i]), EIPC_OK, "recv without replying previous");
  for(int i = 2; i >= 0; i--){
    memset(&rep, 0, sizeof(rep));
    rep.status = EIPC_OK;
    rep.data[0] = reqs[i].data[0] * 10;
    ASSERT_EQ(ipc_reply(reqs[i].rcvid, &rep), EIPC_OK, "reverse-order ipc_reply");
  }
  for(int i = 0; i < 3; i++){
    int st = 0;
    wait(&st);
    ASSERT_EQ(st, 0, "deferred client exit");
  }

  // Part B: ABA generation check when a BLOCKED_REPLY client is killed and slot is reused
  int ccap = ipc_cap_mint(ep, CAP_W, 0x700);
  int victim = fork();
  if(victim == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    req.tag = 1;
    ipc_call(ccap, &req, &resp);
    exit(0);
  }

  struct ipc_request_msg vreq;
  ASSERT_EQ(ipc_recv(rcap, &vreq), EIPC_OK, "recv victim call");
  uint64 stale_rcvid = vreq.rcvid;

  ASSERT_EQ(kill(victim), 0, "kill BLOCKED_REPLY victim");
  wait(0);

  int newcomer = fork();
  if(newcomer == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    req.tag = 2;
    req.data[0] = 0xCAFE;
    ASSERT_EQ(ipc_call(ccap, &req, &resp), EIPC_OK, "newcomer ipc_call");
    ASSERT_EQ(resp.status, EIPC_OK, "newcomer reply status");
    ASSERT_EQ(resp.data[0], 0xCAFE + 1, "newcomer got its own reply");
    ipc_close(ccap);
    exit(0);
  }
  ipc_close(ccap);

  struct ipc_request_msg nreq;
  ASSERT_EQ(ipc_recv(rcap, &nreq), EIPC_OK, "recv newcomer call");
  memset(&rep, 0, sizeof(rep));
  rep.status = -99;
  rep.data[0] = 0xBADBAD;
  ASSERT_EQ(ipc_reply(stale_rcvid, &rep), EIPC_DEAD, "stale rcvid rejected by gen check");

  rep.status = EIPC_OK;
  rep.data[0] = nreq.data[0] + 1;
  ASSERT_EQ(ipc_reply(nreq.rcvid, &rep), EIPC_OK, "valid newcomer rcvid reply");
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "newcomer exit");
  ipc_close(rcap);
  ipc_close(ep);

  // Part C: 18 concurrent deferred callers queued in sendq + Priority-1 async notify
  const int NCONC = 18;
  int fan_ep = ipc_ep_create();
  int gate_ep = ipc_ep_create();
  int gate_n = ipc_cap_mint(gate_ep, CAP_N, 0);
  int fan_n = ipc_cap_mint(fan_ep, CAP_N, 0);

  struct cap_grant_spec fan_specs[2] = {
    { fan_ep,  CAP_R, 0 },
    { gate_ep, CAP_R, 0 },
  };
  int fan_slots[2];
  if(fork_with_caps(fan_specs, 2, fan_slots) == 0){
    int srv_r = fan_slots[0];
    int gate_r = fan_slots[1];
    uint64 rcvids[18];
    uint64 vals[18];
    struct ipc_request_msg m;
    struct ipc_reply_msg r;

    // Wait until parent has queued all 18 callers and posted notify 0x42.
    ASSERT_EQ(ipc_recv(gate_r, &m), EIPC_OK, "fan-in server gate start");
    ipc_close(gate_r);

    ASSERT_EQ(ipc_recv(srv_r, &m), EIPC_OK, "recv notify ahead of sendq");
    ASSERT_EQ(m.tag, IPC_TAG_NOTIFY, "received notify first");
    ASSERT_EQ(m.notify, 0x42, "notify bitmask preserved");
    ASSERT_EQ(m.rcvid, 0, "notify rcvid is 0");

    for(int i = 0; i < NCONC; i++){
      ASSERT_EQ(ipc_recv(srv_r, &m), EIPC_OK, "accept concurrent caller");
      rcvids[i] = m.rcvid;
      vals[i] = m.data[0];
    }
    for(int i = 0; i < NCONC; i++){
      memset(&r, 0, sizeof(r));
      r.status = EIPC_OK;
      r.data[0] = vals[i] + 1000;
      ASSERT_EQ(ipc_reply(rcvids[i], &r), EIPC_OK, "reply concurrent caller");
    }
    ipc_close(srv_r);
    exit(0);
  }
  ipc_close(gate_ep);

  for(int i = 0; i < NCONC; i++){
    int wcap = ipc_cap_mint(fan_ep, CAP_W, 0x800 + i);
    if(fork() == 0){
      ipc_close(gate_n);
      ipc_close(fan_n);
      struct ipc_request_msg req;
      struct ipc_reply_msg resp;
      memset(&req, 0, sizeof(req));
      req.tag = 77;
      req.data[0] = i;
      ASSERT_EQ(ipc_call(wcap, &req, &resp), EIPC_OK, "concurrent client call");
      ASSERT_EQ(resp.status, EIPC_OK, "concurrent reply status");
      ASSERT_EQ(resp.data[0], (uint64)i + 1000, "concurrent client result");
      ipc_close(wcap);
      exit(0);
    }
    ipc_close(wcap);
  }
  ipc_close(fan_ep);

  pause(3);
  ASSERT_EQ(ipc_notify(fan_n, 0x42), EIPC_OK, "post notify while sendq populated");
  ipc_close(fan_n);
  ASSERT_EQ(ipc_notify(gate_n, 1ULL), EIPC_OK, "release fan-in server");
  ipc_close(gate_n);

  for(int i = 0; i < NCONC + 1; i++){
    wait(&st);
    ASSERT_EQ(st, 0, "concurrent fan-in child exit");
  }
  printf("OK\n");
}

// 8. Test default-deny hardware IRQ authorization & RPC benchmark
static void
test_irq_routing_and_bench(void)
{
  printf("[8/15] testing default-deny hardware IRQ authorization & RPC benchmark... ");

  int ep_raw = ipc_ep_create();
  int ep = ipc_cap_mint(ep_raw, CAP_R, 0);
  int ep_w = ipc_cap_mint(ep_raw, CAP_W, 0);
  ipc_close(ep_raw);

  // Unprivileged processes cannot grant any IRQ (valid, service-owned, or invalid).
  ASSERT_EQ(irq_grant(getpid(), -1), -1, "unprivileged irq_grant(-1) denied");
  ASSERT_EQ(irq_grant(getpid(), 0), -1, "unprivileged irq_grant(0) denied");
  ASSERT_EQ(irq_grant(getpid(), UART0_IRQ), -1, "unprivileged irq_grant(UART0_IRQ) denied");
  ASSERT_EQ(irq_grant(getpid(), VIRTIO0_IRQ), -1, "unprivileged irq_grant(VIRTIO0_IRQ) denied");
  ASSERT_EQ(irq_grant(getpid(), 15), -1, "unprivileged irq_grant(15) denied");
  ASSERT_EQ(irq_grant(getpid(), NIRQ), -1, "unprivileged irq_grant(NIRQ) denied");

  // Invalid IRQ numbers (0, -1, NIRQ), bad capabilities, and zero notify bits must fail.
  int bad_irqs[3] = { -1, 0, NIRQ };
  for(int i = 0; i < 3; i++){
    int irq = bad_irqs[i];
    ASSERT_EQ(irq_bind(irq, ep, 1ULL), EIPC_INVAL, "irq_bind invalid irq rejected");
    ASSERT_EQ(irq_enable(irq, ep), EIPC_INVAL, "irq_enable invalid irq rejected");
    ASSERT_EQ(irq_ack(irq, ep), EIPC_INVAL, "irq_ack invalid irq rejected");
    ASSERT_EQ(irq_disable(irq, ep), EIPC_INVAL, "irq_disable invalid irq rejected");
    ASSERT_EQ(irq_unbind(irq, ep), EIPC_INVAL, "irq_unbind invalid irq rejected");
  }
  ASSERT_EQ(irq_bind(15, -1, 1ULL), EIPC_INVAL, "irq_bind bad cap rejected");
  ASSERT_EQ(irq_bind(15, ep_w, 1ULL), EIPC_PERM, "irq_bind non-CAP_R cap rejected");
  ASSERT_EQ(irq_bind(15, ep, 0ULL), EIPC_INVAL, "irq_bind zero bit rejected");

  // Active service-owned hardware IRQs (UART0_IRQ, VIRTIO0_IRQ) cannot be hijacked or manipulated.
  int svc_irqs[2] = { UART0_IRQ, VIRTIO0_IRQ };
  for(int i = 0; i < 2; i++){
    int irq = svc_irqs[i];
    ASSERT_EQ(irq_bind(irq, ep, 1ULL), EIPC_BUSY, "active driver IRQ bind rejected");
    ASSERT_EQ(irq_enable(irq, ep), EIPC_PERM, "active driver IRQ enable denied");
    ASSERT_EQ(irq_ack(irq, ep), EIPC_PERM, "active driver IRQ ack denied");
    ASSERT_EQ(irq_disable(irq, ep), EIPC_PERM, "active driver IRQ disable denied");
    ASSERT_EQ(irq_unbind(irq, ep), EIPC_PERM, "active driver IRQ unbind denied");
  }

  // Unbound hardware IRQs remain strictly default-deny for unprivileged processes.
  int ungranted_irqs[2] = { 15, NIRQ - 1 };
  for(int i = 0; i < 2; i++){
    int irq = ungranted_irqs[i];
    ASSERT_EQ(irq_bind(irq, ep, (1ULL << i)), EIPC_PERM, "ungranted hw IRQ bind denied");
    ASSERT_EQ(irq_enable(irq, ep), EIPC_INVAL, "unbound hw IRQ enable rejected");
    ASSERT_EQ(irq_ack(irq, ep), EIPC_INVAL, "unbound hw IRQ ack rejected");
    ASSERT_EQ(irq_disable(irq, ep), EIPC_INVAL, "unbound hw IRQ disable rejected");
    ASSERT_EQ(irq_unbind(irq, ep), EIPC_INVAL, "unbound hw IRQ unbind rejected");
  }

  ASSERT_EQ(ipc_close(ep_w), EIPC_OK, "close ep_w");
  ASSERT_EQ(ipc_close(ep), EIPC_OK, "close ep");

  // Isolated CAP_R with zero send_refs and zero ksources_refs returns EIPC_DEAD immediately.
  int ep2_raw = ipc_ep_create();
  int ep2 = ipc_cap_mint(ep2_raw, CAP_R, 0);
  ipc_close(ep2_raw);
  struct ipc_request_msg msg;
  ASSERT_EQ(ipc_recv(ep2, &msg), EIPC_DEAD, "isolated CAP_R EOF with zero senders/ksources");
  ipc_close(ep2);
  printf("OK\n");

  const int BENCH_N = 2000;
  int bench_ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(bench_ep, CAP_W, 1);
  struct cap_grant_spec bspec = { bench_ep, CAP_R, 0 };
  int bench_srv = -1;
  if(fork_with_caps(&bspec, 1, &bench_srv) == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    memset(&rep, 0, sizeof(rep));
    uint64 prev_rcvid = 0;
    for(int i = 0; i < BENCH_N; i++){
      ipc_reply_recv(bench_srv, prev_rcvid, prev_rcvid ? &rep : 0, &req);
      rep.status = EIPC_OK;
      rep.data[0] = req.data[0] + 1;
      prev_rcvid = req.rcvid;
    }
    ipc_reply(prev_rcvid, &rep);
    ipc_close(bench_srv);
    exit(0);
  }
  ipc_close(bench_ep);

  int t0 = uptime();
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  for(int i = 0; i < BENCH_N; i++){
    req.data[0] = i;
    ipc_call(cli_cap, &req, &resp);
  }
  int ipc_ticks = uptime() - t0;
  ipc_close(cli_cap);
  wait(0);

  int p2c[2], c2p[2];
  pipe(p2c);
  pipe(c2p);
  int ppid = fork();
  if(ppid == 0){
    close(p2c[1]);
    close(c2p[0]);
    struct ipc_request_msg rbuf;
    struct ipc_reply_msg wbuf;
    memset(&wbuf, 0, sizeof(wbuf));
    for(int i = 0; i < BENCH_N; i++){
      int got = 0;
      while(got < (int)sizeof(rbuf)){
        int n = read(p2c[0], (char *)&rbuf + got, sizeof(rbuf) - got);
        if(n <= 0)
          exit(1);
        got += n;
      }
      ASSERT_EQ(write(c2p[1], &wbuf, sizeof(wbuf)), (int)sizeof(wbuf), "pipe child write");
    }
    close(p2c[0]);
    close(c2p[1]);
    exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  int t1 = uptime();
  struct ipc_request_msg wbuf;
  struct ipc_reply_msg rbuf;
  memset(&wbuf, 0, sizeof(wbuf));
  for(int i = 0; i < BENCH_N; i++){
    ASSERT_EQ(write(p2c[1], &wbuf, sizeof(wbuf)), (int)sizeof(wbuf), "pipe parent write");
    int got = 0;
    while(got < (int)sizeof(rbuf)){
      int n = read(c2p[0], (char *)&rbuf + got, sizeof(rbuf) - got);
      if(n <= 0)
        break;
      got += n;
    }
    ASSERT_EQ(got, (int)sizeof(rbuf), "pipe parent read");
  }
  int pipe_ticks = uptime() - t1;
  close(p2c[1]);
  close(c2p[0]);
  wait(0);

  printf("benchmark (%d round-trips, %dB req / %dB resp): ipc_call=%d ticks, pipe=%d ticks\n",
         BENCH_N, (int)sizeof(struct ipc_request_msg), (int)sizeof(struct ipc_reply_msg),
         ipc_ticks, pipe_ticks);
}

// 9. Test ipc_call_grant multi-slot grants, unaligned cross-page streaming, & nested FS staging
static void
test_call_grant_multi_slot_and_fs_pipeline(void)
{
  printf("[9/15] testing ipc_call_grant multi-slot grants & nested FS read pipeline... ");

  const uint LEN = 8192 + 373;
  int ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(ep, CAP_W, 0xABCD);
  struct cap_grant_spec gspec = { ep, CAP_R, 0 };
  int srv_cap = -1;
  if(fork_with_caps(&gspec, 1, &srv_cap) == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    ASSERT_EQ(ipc_recv(srv_cap, &req), EIPC_OK, "multi-grant srv recv");
    ASSERT_EQ(req.badge, 0xABCD, "multi-grant badge");
    ASSERT_EQ(req.grant_len[0], LEN, "slot 0 len");
    ASSERT_EQ(req.grant_flags[0], IPC_GRANT_R, "slot 0 flags");
    ASSERT_EQ(req.grant_len[1], 0, "slot 1 sparse len");
    ASSERT_EQ(req.grant_flags[1], IPC_GRANT_NONE, "slot 1 sparse flags");
    ASSERT_EQ(req.grant_len[2], LEN, "slot 2 len");
    ASSERT_EQ(req.grant_flags[2], IPC_GRANT_W, "slot 2 flags");
    ASSERT_EQ(req.grant_len[3], 64, "slot 3 len");
    ASSERT_EQ(req.grant_flags[3], IPC_GRANT_R | IPC_GRANT_W, "slot 3 RW flags");

    uchar *chunk = (uchar *)sbrk(4096);
    uint64 checksum = 0;
    for(uint off = 0; off < LEN; ){
      uint n = LEN - off;
      if(n > 1000)
        n = 1000;
      ASSERT_EQ(ipc_grant_read(req.rcvid, 0, chunk, off, n), EIPC_OK, "chunk read slot 0");
      for(uint i = 0; i < n; i++){
        checksum += chunk[i];
        chunk[i] ^= 0x5A;
      }
      ASSERT_EQ(ipc_grant_write(req.rcvid, 2, off, chunk, n), EIPC_OK, "chunk write slot 2");
      off += n;
    }

    uchar rw[64];
    ASSERT_EQ(ipc_grant_read(req.rcvid, 3, rw, 0, 64), EIPC_OK, "read slot 3");
    for(int i = 0; i < 64; i++)
      rw[i] = (uchar)(rw[i] + 3);
    ASSERT_EQ(ipc_grant_write(req.rcvid, 3, 0, rw, 64), EIPC_OK, "write slot 3");

    memset(&rep, 0, sizeof(rep));
    rep.status = (int)LEN;
    rep.data[0] = checksum;
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "multi-grant reply");
    ipc_close(srv_cap);
    exit(0);
  }
  ipc_close(ep);

  char *raw_in = sbrk(LEN + 128);
  char *raw_out = sbrk(LEN + 128);
  uchar *in_buf = (uchar *)(raw_in + 37);
  uchar *out_buf = (uchar *)(raw_out + 91);
  uchar rw_buf[64];

  uint64 expected_sum = 0;
  for(uint i = 0; i < LEN; i++){
    in_buf[i] = (uchar)((i * 31 + 17) & 0xFF);
    expected_sum += in_buf[i];
    out_buf[i] = 0;
  }
  for(int i = 0; i < 64; i++)
    rw_buf[i] = (uchar)i;

  struct ipc_grant grants[4] = {
    [0] = { .va = (uint64)in_buf,  .len = LEN, .flags = IPC_GRANT_R },
    [1] = { .va = 0,               .len = 0,   .flags = IPC_GRANT_NONE },
    [2] = { .va = (uint64)out_buf, .len = LEN, .flags = IPC_GRANT_W },
    [3] = { .va = (uint64)rw_buf,  .len = 64,  .flags = IPC_GRANT_R | IPC_GRANT_W },
  };
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 0x100;

  ASSERT_EQ(ipc_call_grant(cli_cap, &req, &resp, grants, 4), EIPC_OK, "client ipc_call_grant");
  ASSERT_EQ(resp.status, (int)LEN, "reply byte count");
  ASSERT_EQ(resp.data[0], expected_sum, "inline uint64 scalar checksum");

  for(uint i = 0; i < LEN; i++)
    ASSERT_EQ(out_buf[i], (uchar)(in_buf[i] ^ 0x5A), "transformed byte mismatch");
  for(int i = 0; i < 64; i++)
    ASSERT_EQ(rw_buf[i], (uchar)(i + 3), "rw slot mismatch");

  sbrk(-(int)(2 * (LEN + 128)));
  ipc_close(cli_cap);
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "multi-grant srv exit");

  // Nested 2-hop FS read simulation (App -> vfsd [4KB stage + f->off] -> ext2d) with short EOF
  int vfs_ep = ipc_ep_create();
  int ext2_ep = ipc_ep_create();
  int vfs_cli = ipc_cap_mint(vfs_ep, CAP_W, 1);
  int ext2_pin = ipc_cap_mint(ext2_ep, CAP_W, 0);

  struct cap_grant_spec ext2_spec = { ext2_ep, CAP_R, 0 };
  int ext2_srv = -1;
  if(fork_with_caps(&ext2_spec, 1, &ext2_srv) == 0){
    const uint FILE_SZ = 5000;
    uchar *disk_blk = (uchar *)sbrk(4096);
    for(;;){
      struct ipc_request_msg ereq;
      struct ipc_reply_msg erep;
      if(ipc_recv(ext2_srv, &ereq) != EIPC_OK)
        break;
      if(ereq.tag == 99){
        memset(&erep, 0, sizeof(erep));
        ipc_reply(ereq.rcvid, &erep);
        break;
      }
      uint off = (uint)ereq.data[0];
      uint req_n = ereq.grant_len[0];
      uint avail = (off < FILE_SZ) ? (FILE_SZ - off) : 0;
      uint n = (req_n < avail) ? req_n : avail;
      for(uint i = 0; i < n; i++)
        disk_blk[i] = (uchar)(((off + i) * 7 + 3) & 0xFF);
      if(n > 0)
        ASSERT_EQ(ipc_grant_write(ereq.rcvid, 0, 0, disk_blk, n), EIPC_OK, "ext2d write vfsd");
      memset(&erep, 0, sizeof(erep));
      erep.status = (int)n;
      ASSERT_EQ(ipc_reply(ereq.rcvid, &erep), EIPC_OK, "ext2d reply vfsd");
    }
    ipc_close(ext2_srv);
    exit(0);
  }

  struct cap_grant_spec vfs_specs[2] = {
    { vfs_ep,  CAP_R, 0 },
    { ext2_ep, CAP_W, 2 },
  };
  int vfs_slots[2];
  if(fork_with_caps(vfs_specs, 2, vfs_slots) == 0){
    int vfs_srv = vfs_slots[0];
    int ext2_cli = vfs_slots[1];
    uint64 f_off = 0;
    uchar *stage = (uchar *)sbrk(4096);
    struct ipc_request_msg vreq, ereq;
    struct ipc_reply_msg vrep, eresp;

    ASSERT_EQ(ipc_recv(vfs_srv, &vreq), EIPC_OK, "vfsd recv read");
    uint want = vreq.grant_len[0];
    uint done = 0;
    while(done < want){
      uint chunk_n = want - done;
      if(chunk_n > 4096)
        chunk_n = 4096;
      struct ipc_grant sgrant = { .va = (uint64)stage, .len = chunk_n, .flags = IPC_GRANT_W };
      memset(&ereq, 0, sizeof(ereq));
      ereq.tag = 1;
      ereq.data[0] = f_off;
      ASSERT_EQ(ipc_call_grant(ext2_cli, &ereq, &eresp, &sgrant, 1), EIPC_OK, "vfsd->ext2d call_grant");
      if(eresp.status <= 0)
        break;
      uint got = (uint)eresp.status;
      ASSERT_EQ(ipc_grant_write(vreq.rcvid, 0, done, stage, got), EIPC_OK, "vfsd->app grant_write");
      f_off += got;
      done += got;
      if(got < chunk_n)
        break;
    }
    memset(&vrep, 0, sizeof(vrep));
    vrep.status = (int)done;
    vrep.data[0] = f_off;
    ASSERT_EQ(ipc_reply(vreq.rcvid, &vrep), EIPC_OK, "vfsd reply app");

    memset(&ereq, 0, sizeof(ereq));
    ereq.tag = 99;
    ipc_call(ext2_cli, &ereq, &eresp);
    ipc_close(ext2_cli);
    ipc_close(vfs_srv);
    exit(0);
  }

  ipc_close(ext2_pin);
  ipc_close(vfs_ep);
  ipc_close(ext2_ep);
  uchar *app_buf = (uchar *)sbrk(8192);
  memset(app_buf, 0xEE, 8192);
  struct ipc_grant agrant = { .va = (uint64)app_buf, .len = 8192, .flags = IPC_GRANT_W };
  memset(&req, 0, sizeof(req));
  req.tag = 1;
  ASSERT_EQ(ipc_call_grant(vfs_cli, &req, &resp, &agrant, 1), EIPC_OK, "app->vfsd read");
  ASSERT_EQ(resp.status, 5000, "EOF short read byte count");
  ASSERT_EQ(resp.data[0], 5000, "vfsd f->off updated accurately after short read");
  for(uint i = 0; i < 5000; i++)
    ASSERT_EQ(app_buf[i], (uchar)((i * 7 + 3) & 0xFF), "nested FS byte content");
  ASSERT_EQ(app_buf[5000], 0xEE, "bytes past EOF untouched");

  sbrk(-8192);
  ipc_close(vfs_cli);
  wait(&st); ASSERT_EQ(st, 0, "tier child 1");
  wait(&st); ASSERT_EQ(st, 0, "tier child 2");
  printf("OK\n");
}

static char cow_shared_page[4096] __attribute__((aligned(4096)));

// 10. Test ipc_grant_copy safety: permissions, bounds, .text protection, lazy sbrk, COW, & kill race
static void
test_ipc_grant_safety_cow_lazy_and_kill(void)
{
  printf("[10/15] testing ipc_grant guards, lazy sbrk, COW split & kill race... ");

  int ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(ep, CAP_W, 1);
  struct cap_grant_spec sspec = { ep, CAP_R, 0 };
  int srv_cap = -1;
  if(fork_with_caps(&sspec, 1, &srv_cap) == 0){
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    uchar tmp[64];
    memset(tmp, 0x77, sizeof(tmp));

    ASSERT_EQ(ipc_recv(srv_cap, &m), EIPC_OK, "case1 recv");
    ASSERT_EQ(m.grant_len[0], 0, "forged grant_len wiped by kernel");
    ASSERT_EQ(m.grant_flags[0], 0, "forged grant_flags wiped by kernel");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, tmp, 8), EIPC_PERM, "ungranted slot rejected");
    memset(&r, 0, sizeof(r));
    ipc_reply(m.rcvid, &r);

    ASSERT_EQ(ipc_recv(srv_cap, &m), EIPC_OK, "case2 recv");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, tmp, 8), EIPC_PERM, "write to R-only slot rejected");
    ASSERT_EQ(ipc_grant_read(m.rcvid, 1, tmp, 0, 8), EIPC_PERM, "read from W-only slot rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 29, tmp, 4), EIPC_INVAL, "past-end write rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, ~0ULL, tmp, 1), EIPC_INVAL, "u64 overflow offset rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 32, tmp, 0), EIPC_OK, "zero-len at boundary allowed");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 2, 0, tmp, 16), EIPC_INVAL, "write over read-only .text rejected");
    ipc_reply(m.rcvid, &r);

    ASSERT_EQ(ipc_recv(srv_cap, &m), EIPC_OK, "case3 recv");
    uchar *pat = (uchar *)sbrk(4096);
    memset(pat, 0xA5, 4096);
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, pat, 4096), EIPC_OK, "write into lazy sbrk page");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 0, pat, 4096), EIPC_OK, "write into COW shared page");
    ipc_reply(m.rcvid, &r);

    ipc_close(srv_cap);
    exit(0);
  }
  ipc_close(ep);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 1;
  req.grant_len[0] = 4096;
  req.grant_flags[0] = IPC_GRANT_W;
  ASSERT_EQ(ipc_call(cli_cap, &req, &resp), EIPC_OK, "case1 call");
  ASSERT_EQ(ipc_call_grant(cli_cap, &req, &resp, 0, 1), EIPC_INVAL, "null grants with ngrants=1 rejected");
  ASSERT_EQ(ipc_call_grant(cli_cap, &req, &resp, (struct ipc_grant *)&req, NIPC_GRANTS + 1),
            EIPC_INVAL, "ngrants > NIPC_GRANTS rejected");

  uchar rbuf[32], wbuf[32];
  uint64 text_va = (uint64)test_cap_permissions_and_badge;
  uint64 text_head = *(volatile uint64 *)text_va;
  struct ipc_grant c2_grants[3] = {
    [0] = { .va = (uint64)rbuf, .len = 32, .flags = IPC_GRANT_R },
    [1] = { .va = (uint64)wbuf, .len = 32, .flags = IPC_GRANT_W },
    [2] = { .va = text_va,      .len = 32, .flags = IPC_GRANT_W },
  };
  ASSERT_EQ(ipc_call_grant(cli_cap, &req, &resp, c2_grants, 3), EIPC_OK, "case2 call_grant");
  ASSERT_EQ(*(volatile uint64 *)text_va, text_head, ".text remained intact");

  memset(cow_shared_page, 0x3C, sizeof(cow_shared_page));
  int cpid = fork();
  if(cpid == 0){
    char *lazy = sbrklazy(4096);
    struct ipc_grant c3_grants[2] = {
      [0] = { .va = (uint64)lazy,            .len = 4096, .flags = IPC_GRANT_W },
      [1] = { .va = (uint64)cow_shared_page, .len = 4096, .flags = IPC_GRANT_W },
    };
    ASSERT_EQ(ipc_call_grant(cli_cap, &req, &resp, c3_grants, 2), EIPC_OK, "case3 child call_grant");
    for(int i = 0; i < 4096; i++){
      ASSERT_EQ((uchar)lazy[i], 0xA5, "lazy page filled by ipc_grant_write");
      ASSERT_EQ((uchar)cow_shared_page[i], 0xA5, "child COW page updated");
    }
    ipc_close(cli_cap);
    exit(0);
  }
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "case3 child exit");
  for(int i = 0; i < 4096; i++)
    ASSERT_EQ((uchar)cow_shared_page[i], 0x3C, "parent COW page isolated from ipc_grant_write");

  ipc_close(cli_cap);
  wait(&st);
  ASSERT_EQ(st, 0, "safety srv exit");

  int race_ep = ipc_ep_create();
  int race_cli = ipc_cap_mint(race_ep, CAP_W, 9);
  struct cap_grant_spec rspec = { race_ep, CAP_R, 0 };
  int race_srv_cap = -1;
  if(fork_with_caps(&rspec, 1, &race_srv_cap) == 0){
    uchar *page = (uchar *)sbrk(4096);
    memset(page, 0x55, 4096);
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    memset(&r, 0, sizeof(r));
    while(ipc_recv(race_srv_cap, &m) == EIPC_OK){
      if(m.tag == 99){
        ipc_reply(m.rcvid, &r);
        break;
      }
      int dead = 0;
      for(int pass = 0; pass < 16 && !dead; pass++){
        for(uint off = 0; off < m.grant_len[0]; off += 4096){
          int rc = ipc_grant_write(m.rcvid, 0, off, page, 4096);
          if(rc == EIPC_DEAD){
            dead = 1;
            break;
          }
          ASSERT_EQ(rc, EIPC_OK, "race ipc_grant_write");
        }
      }
      ipc_reply(m.rcvid, &r);
    }
    ipc_close(race_srv_cap);
    exit(0);
  }
  ipc_close(race_ep);

  for(int iter = 0; iter < 16; iter++){
    int v = fork();
    if(v == 0){
      char *big = sbrklazy(65536);
      struct ipc_grant g = { .va = (uint64)big, .len = 65536, .flags = IPC_GRANT_W };
      struct ipc_request_msg vreq;
      struct ipc_reply_msg vresp;
      memset(&vreq, 0, sizeof(vreq));
      vreq.tag = 1;
      ipc_call_grant(race_cli, &vreq, &vresp, &g, 1);
      exit(0);
    }
    if(iter & 1)
      pause(1);
    kill(v);
    wait(0);
  }

  memset(&req, 0, sizeof(req));
  req.tag = 99;
  ASSERT_EQ(ipc_call(race_cli, &req, &resp), EIPC_OK, "race srv still alive after kills");
  ipc_close(race_cli);
  wait(&st);
  ASSERT_EQ(st, 0, "race srv exit");
  printf("OK\n");
}

// 11. Test CAP_GRANT_W port liveness across zero-client windows, pipe EOF when
//     grant_w_refs == 0, early crash EIPC_DEAD & notify reset
static void
test_cap_grant_rw_supervisor_isolation(void)
{
  printf("[11/15] testing CAP_GRANT_W port liveness, zero-client survival & notify reset... ");

  int factory = ipc_ep_create();
  ASSERT_EQ(factory >= 0, 1, "create factory");

  int gw_cap = ipc_cap_mint(factory, CAP_GRANT_W, 0);
  ASSERT_EQ(gw_cap >= 0, 1, "mint pure CAP_GRANT_W");
  ASSERT_EQ(ipc_cap_mint(gw_cap, CAP_R, 0), EIPC_PERM, "GRANT_W cannot mint CAP_R");
  ASSERT_EQ(ipc_cap_mint(gw_cap, CAP_GRANT_R, 0), EIPC_PERM, "GRANT_W cannot mint CAP_GRANT_R");
  int gw_sub = ipc_cap_mint(gw_cap, CAP_W, 0x55AAULL);
  ASSERT_EQ(gw_sub >= 0, 1, "GRANT_W can mint CAP_W");
  ASSERT_EQ(ipc_close(gw_sub), EIPC_OK, "close gw_sub");
  ASSERT_EQ(ipc_close(gw_cap), EIPC_OK, "close gw_cap");

  int gr_cap = ipc_cap_mint(factory, CAP_GRANT_R, 0);
  ASSERT_EQ(gr_cap >= 0, 1, "mint pure CAP_GRANT_R");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_W, 0), EIPC_PERM, "GRANT_R cannot mint CAP_W");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_N, 0), EIPC_PERM, "GRANT_R cannot mint CAP_N");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_GRANT_W, 0), EIPC_PERM, "GRANT_R cannot mint CAP_GRANT_W");
  int gr_sub = ipc_cap_mint(gr_cap, CAP_R, 0);
  ASSERT_EQ(gr_sub >= 0, 1, "GRANT_R can mint CAP_R");
  ASSERT_EQ(ipc_cap_mint(factory, CAP_R, 0), EIPC_BUSY, "duplicate CAP_R via factory rejected");
  ASSERT_EQ(ipc_close(gr_sub), EIPC_OK, "close gr_sub");
  ASSERT_EQ(ipc_close(gr_cap), EIPC_OK, "close gr_cap");

  struct ipc_request_msg req, msg;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&msg, 0, sizeof(msg));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x101;

  int cli = ipc_cap_mint(factory, CAP_W, 0x1234ULL);
  ASSERT_EQ(cli >= 0, 1, "factory mints CAP_W");
  ASSERT_EQ(ipc_send(cli, &req), EIPC_DEAD, "send EIPC_DEAD with no receiver");
  ASSERT_EQ(ipc_call(cli, &req, &resp), EIPC_DEAD, "call EIPC_DEAD with no receiver");
  ASSERT_EQ(ipc_notify(cli, 0x1ULL), EIPC_PERM, "CAP_W without CAP_N cannot notify");
  ASSERT_EQ(ipc_close(cli), EIPC_OK, "close cli");

  int ncap = ipc_cap_mint(factory, CAP_N, 0);
  ASSERT_EQ(ncap >= 0, 1, "factory mints CAP_N");
  ASSERT_EQ(ipc_notify(ncap, 0x1ULL), EIPC_DEAD, "notify EIPC_DEAD with no receiver");
  ASSERT_EQ(ipc_send(ncap, &req), EIPC_PERM, "CAP_N cannot send");
  ASSERT_EQ(ipc_call(ncap, &req, &resp), EIPC_PERM, "CAP_N cannot call");
  ASSERT_EQ(ipc_close(ncap), EIPC_OK, "close ncap");

  // Part A: Pipe-style EOF when grant_w_refs == 0 (even while CAP_GRANT_R stays open).
  int gr_eof = ipc_cap_mint(factory, CAP_GRANT_R, 0);
  int srv_eof = ipc_cap_mint(factory, CAP_R, 0);
  int wn_cap = ipc_cap_mint(factory, CAP_W | CAP_N, 0);
  int n_only = ipc_cap_mint(factory, CAP_N, 0);
  ASSERT_EQ(gr_eof >= 0 && srv_eof >= 0 && wn_cap >= 0 && n_only >= 0, 1,
            "mint pipe-EOF test caps");
  ASSERT_EQ(ipc_close(factory), EIPC_OK, "close factory dropping grant_w_refs to 0");
  ASSERT_EQ(ipc_close(wn_cap), EIPC_OK, "close CAP_W|CAP_N");

  int pid_n = fork();
  if(pid_n == 0){
    pause(1);
    ASSERT_EQ(ipc_notify(n_only, 0x55ULL), EIPC_OK, "CAP_N-only child notify");
    pause(1);
    ipc_close(n_only);
    exit(0);
  }
  ASSERT_EQ(ipc_close(n_only), EIPC_OK, "parent close n_only");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_OK, "recv woken by CAP_N-only child");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "CAP_N-only notify tag");
  ASSERT_EQ(msg.notify, 0x55ULL, "CAP_N-only notify bits");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_DEAD,
            "recv wakes EIPC_DEAD when last CAP_N closes with grant_w_refs==0");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_DEAD,
            "recv returns immediate EIPC_DEAD while only CAP_GRANT_R remains");
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "CAP_N-only child exit");
  ASSERT_EQ(ipc_close(srv_eof), EIPC_OK, "close srv_eof");
  ASSERT_EQ(ipc_close(gr_eof), EIPC_OK, "close gr_eof");

  // Part B: Resident service port stays blocked in ipc_recv() across zero-client
  // windows (send_refs == 0) while any CAP_GRANT_W authority remains open, and
  // wakes with EIPC_DEAD immediately once the last CAP_GRANT_W also closes.
  int port_sup = ipc_ep_create();
  ASSERT_EQ(port_sup >= 0, 1, "create pure control-plane port_sup");
  struct cap_grant_spec pspec = { port_sup, CAP_R, 0 };
  int port_srv = -1;
  if(fork_with_caps(&pspec, 1, &port_srv) == 0){
    int seen = 0;
    for(;;){
      struct ipc_request_msg m;
      struct ipc_reply_msg r;
      memset(&m, 0, sizeof(m));
      memset(&r, 0, sizeof(r));
      int rc = ipc_recv(port_srv, &m);
      if(rc == EIPC_DEAD)
        break;
      ASSERT_EQ(rc, EIPC_OK, "port_srv recv across zero-client window");
      seen++;
      if(m.tag == IPC_TAG_NOTIFY){
        ASSERT_EQ(m.notify, 0x88ULL, "port_srv notify across zero-client window");
        continue;
      }
      r.status = seen * 11;
      r.data[0] = m.badge;
      ASSERT_EQ(ipc_reply(m.rcvid, &r), EIPC_OK, "port_srv reply");
    }
    ASSERT_EQ(seen, 4, "port_srv served all 4 events before final CAP_GRANT_W close");
    ASSERT_EQ(ipc_close(port_srv), EIPC_OK, "close port_srv");
    exit(0);
  }

  // Window 1: zero CAP_W/CAP_N exist at boot; server must stay blocked in ipc_recv().
  pause(2);
  int cli1 = ipc_cap_mint(port_sup, CAP_W, 0x101ULL);
  ASSERT_EQ(cli1 >= 0, 1, "mint cli1 after boot zero-client window");
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0xA1;
  ASSERT_EQ(ipc_call(cli1, &req, &resp), EIPC_OK, "cli1 call after boot zero-client window");
  ASSERT_EQ(resp.status, 11, "cli1 reply status");
  ASSERT_EQ(resp.data[0], 0x101ULL, "cli1 badge");
  ASSERT_EQ(ipc_close(cli1), EIPC_OK, "close cli1 dropping send_refs to 0");

  // Window 2: last CAP_W closed while grant_w_refs == 1; server must survive disconnect!
  pause(2);
  int cli2 = ipc_cap_mint(port_sup, CAP_W, 0x202ULL);
  ASSERT_EQ(cli2 >= 0, 1, "mint cli2 after zero-client disconnect window");
  req.tag = 0xA2;
  ASSERT_EQ(ipc_call(cli2, &req, &resp), EIPC_OK, "cli2 call after disconnect window");
  ASSERT_EQ(resp.status, 22, "cli2 reply status");
  ASSERT_EQ(resp.data[0], 0x202ULL, "cli2 badge");
  ASSERT_EQ(ipc_close(cli2), EIPC_OK, "close cli2 dropping send_refs to 0");

  // Window 3: ephemeral CAP_N notification across zero-client window.
  pause(1);
  int ncap2 = ipc_cap_mint(port_sup, CAP_N, 0);
  ASSERT_EQ(ncap2 >= 0, 1, "mint ephemeral ncap2");
  ASSERT_EQ(ipc_notify(ncap2, 0x88ULL), EIPC_OK, "notify across zero-client window");
  ASSERT_EQ(ipc_close(ncap2), EIPC_OK, "close ncap2 dropping send_refs to 0");

  // Window 4: delegated scoped CAP_GRANT_W keeps port alive after port_sup closes,
  // and closing the final CAP_GRANT_W wakes BLOCKED_RECV server with EIPC_DEAD.
  int scoped_broker = ipc_cap_mint(port_sup, CAP_GRANT_W, 0x303ULL);
  ASSERT_EQ(scoped_broker >= 0, 1, "mint delegated scoped CAP_GRANT_W");
  ASSERT_EQ(ipc_close(port_sup), EIPC_OK, "close port_sup leaving scoped_broker");
  pause(1);
  int cli3 = ipc_cap_mint(scoped_broker, CAP_W, 0x303ULL);
  ASSERT_EQ(cli3 >= 0, 1, "mint cli3 from surviving scoped_broker");
  req.tag = 0xA3;
  ASSERT_EQ(ipc_call(cli3, &req, &resp), EIPC_OK, "cli3 call via surviving scoped_broker");
  ASSERT_EQ(resp.status, 44, "cli3 reply status");
  ASSERT_EQ(resp.data[0], 0x303ULL, "cli3 badge");
  ASSERT_EQ(ipc_close(cli3), EIPC_OK, "close cli3 dropping send_refs to 0");
  pause(1);
  ASSERT_EQ(ipc_close(scoped_broker), EIPC_OK,
            "close last CAP_GRANT_W wakes blocked server with EIPC_DEAD");
  wait(&st);
  ASSERT_EQ(st, 0, "port_srv exited cleanly on EIPC_DEAD");

  // Part C: Pure control-plane supervisor (CAP_GRANT_R | CAP_GRANT_W, zero permanent
  // CAP_W) early-crash EIPC_DEAD & stale notify_pending reset across restart.
  int sup = ipc_ep_create();
  ASSERT_EQ(sup >= 0, 1, "create pure control-plane supervisor ep");
  ASSERT_EQ(ipc_recv(sup, &msg), EIPC_PERM, "pure supervisor cap cannot recv");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_PERM, "pure supervisor cap cannot call directly");

  int ping_cap = ipc_cap_mint(sup, CAP_W, 0);
  ASSERT_EQ(ping_cap >= 0, 1, "mint ephemeral ping CAP_W");
  ASSERT_EQ(ipc_call(ping_cap, &req, &resp), EIPC_DEAD, "ping call EIPC_DEAD with no server");

  // Early-crash test: child receives sole CAP_R via ipc_grant_cap and exits without ipc_recv().
  struct cap_grant_spec espec = { sup, CAP_R, 0 };
  int early_srv = -1;
  if(fork_with_caps(&espec, 1, &early_srv) == 0){
    pause(2);
    exit(0);
  }
  ASSERT_EQ(ipc_call(ping_cap, &req, &resp), EIPC_DEAD,
            "sendq waiter wakes EIPC_DEAD on early server death");
  ASSERT_EQ(ipc_close(ping_cap), EIPC_OK, "close ephemeral ping_cap");
  wait(&st);
  ASSERT_EQ(st, 0, "early-death child exit");

  // Stale notify_pending must be cleared when sole CAP_R closes.
  int srv_stale = ipc_cap_mint(sup, CAP_R, 0);
  int n_stale = ipc_cap_mint(sup, CAP_N, 0);
  ASSERT_EQ(srv_stale >= 0 && n_stale >= 0, 1, "mint stale caps");
  ASSERT_EQ(ipc_notify(n_stale, 0xBEEFULL), EIPC_OK, "queue notification on live receiver");
  ASSERT_EQ(ipc_close(n_stale), EIPC_OK, "close n_stale");
  ASSERT_EQ(ipc_close(srv_stale), EIPC_OK, "close sole CAP_R clears notify_pending");

  // Respawn fresh server on the same endpoint while send_refs == 0, then ping via minted CAP_W.
  int srv2 = -1;
  if(fork_with_caps(&espec, 1, &srv2) == 0){
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    memset(&m, 0, sizeof(m));
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(ipc_recv(srv2, &m), EIPC_OK, "restarted srv2 recv with zero permanent CAP_W");
    ASSERT_EQ(m.tag, 0x777ULL, "no stale notify leaked across restart");
    r.status = 42;
    ASSERT_EQ(ipc_reply(m.rcvid, &r), EIPC_OK, "restarted srv2 reply");
    ipc_close(srv2);
    exit(0);
  }
  pause(1);
  int ping2 = ipc_cap_mint(sup, CAP_W, 0);
  ASSERT_EQ(ping2 >= 0, 1, "mint ephemeral ping2 CAP_W");
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x777ULL;
  ASSERT_EQ(ipc_call(ping2, &req, &resp), EIPC_OK, "ephemeral ping to restarted server");
  ASSERT_EQ(resp.status, 42, "restarted server reply status");
  wait(&st);
  ASSERT_EQ(st, 0, "srv2 exit");

  ASSERT_EQ(ipc_call(ping2, &req, &resp), EIPC_DEAD, "EIPC_DEAD again after srv2 exits");
  ASSERT_EQ(ipc_close(ping2), EIPC_OK, "close ping2");
  ASSERT_EQ(ipc_close(sup), EIPC_OK, "close sup");
  printf("OK\n");
}

// 12. Test ipc_grant_cap opt-in, max_caps quota, unique CAP_R enforcement & badge stamping
static void
test_ipc_grant_cap_zero_temp_cap_r(void)
{
  printf("[12/15] testing ipc_grant_cap opt-in, unique CAP_R & badge monotonicity... ");

  int raw = ipc_ep_create();
  int sup = ipc_cap_mint(raw, CAP_W | CAP_GRANT_R | CAP_GRANT_W, 0);
  int gr_only = ipc_cap_mint(raw, CAP_GRANT_R, 0);
  int gw_only = ipc_cap_mint(raw, CAP_GRANT_W, 0);
  int scoped_gw = ipc_cap_mint(raw, CAP_GRANT_W, 0x1111ULL);
  ASSERT_EQ(ipc_close(raw), EIPC_OK, "close raw target ep");

  int boot_raw = ipc_ep_create();
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ASSERT_EQ(ipc_close(boot_raw), EIPC_OK, "close raw boot ep");

  int echo_raw = ipc_ep_create();
  int echo_srv = ipc_cap_mint(echo_raw, CAP_R, 0);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x555;
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target receiver==0 before fork");
  ASSERT_EQ(ipc_call_caps(sup, &req, &resp, -1), EIPC_INVAL, "negative max_caps rejected");
  ASSERT_EQ(ipc_call_caps(sup, &req, &resp, NOIPC + 1), EIPC_INVAL, "excessive max_caps rejected");

  int pid = fork();
  if(pid == 0){
    struct ipc_request_msg hreq;
    struct ipc_reply_msg hresp;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hresp, 0, sizeof(hresp));

    hreq.tag = 1;
    ASSERT_EQ(ipc_call(boot_cli, &hreq, &hresp), EIPC_OK, "plain ipc_call handshake");
    ASSERT_EQ(hresp.status, 0, "plain ipc_call status");

    hreq.tag = 2;
    ASSERT_EQ(ipc_call_caps(boot_cli, &hreq, &hresp, 2), EIPC_OK, "child ipc_call_caps handshake");
    ASSERT_EQ(hresp.status, 0, "child handshake status");
    ipc_close(boot_cli);

    int srv_slot = (int)hresp.data[0];
    int cli_slot = (int)hresp.data[1];

    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    memset(&m, 0, sizeof(m));
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(ipc_recv(srv_slot, &m), EIPC_OK, "child recv on granted CAP_R");
    ASSERT_EQ(m.tag, 0x777ULL, "child recv tag matches");
    ASSERT_EQ(ipc_recv(cli_slot, &m), EIPC_PERM, "granted CAP_W cannot recv");
    r.status = 99;
    ASSERT_EQ(ipc_reply(m.rcvid, &r), EIPC_OK, "child reply via granted CAP_R");

    struct ipc_request_msg ping;
    memset(&ping, 0, sizeof(ping));
    ping.tag = 0x888ULL;
    ping.badge = 0xDEADULL;
    ASSERT_EQ(ipc_send(cli_slot, &ping), EIPC_OK, "child send on granted badged CAP_W");

    ASSERT_EQ(ipc_close(cli_slot), EIPC_OK, "child close granted CAP_W");
    ASSERT_EQ(ipc_close(srv_slot), EIPC_OK, "child close granted CAP_R");
    exit(0);
  }

  ASSERT_EQ(ipc_close(boot_cli), EIPC_OK, "parent close boot_cli");

  struct ipc_request_msg hreq;
  struct ipc_reply_msg hresp;
  memset(&hreq, 0, sizeof(hreq));
  ASSERT_EQ(ipc_recv(boot_srv, &hreq), EIPC_OK, "parent recv plain call");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0), EIPC_PERM, "plain ipc_call rejects grant_cap");
  memset(&hresp, 0, sizeof(hresp));
  ASSERT_EQ(ipc_reply(hreq.rcvid, &hresp), EIPC_OK, "parent reply plain call");

  memset(&hreq, 0, sizeof(hreq));
  ASSERT_EQ(ipc_recv(boot_srv, &hreq), EIPC_OK, "parent recv opt-in handshake");
  ASSERT_EQ(hreq.sender_pid, pid, "handshake sender_pid matches child");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target receiver==0 until ipc_grant_cap");

  ASSERT_EQ(ipc_grant_cap(0, sup, CAP_R, 0), EIPC_INVAL, "grant_cap rcvid=0 rejected");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, 0, 0), EIPC_INVAL, "grant_cap rights=0 rejected");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, gw_only, CAP_R, 0), EIPC_PERM, "GRANT_W cannot grant_cap CAP_R");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, gr_only, CAP_W, 0), EIPC_PERM, "GRANT_R cannot grant_cap CAP_W");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, scoped_gw, CAP_W, 0x2222ULL), EIPC_PERM, "grant_cap badge forgery rejected");

  int srv_slot = ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0);
  ASSERT_EQ(srv_slot >= 0, 1, "grant_cap installs CAP_R directly into child");
  // Second CAP_R on already-occupied endpoint must fail with EIPC_BUSY while quota remains!
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0), EIPC_BUSY, "grant_cap second CAP_R rejected EIPC_BUSY");
  ASSERT_EQ(ipc_cap_mint(sup, CAP_R, 0), EIPC_BUSY, "mint second CAP_R rejected EIPC_BUSY");

  int cli_slot = ipc_grant_cap(hreq.rcvid, echo_raw, CAP_W, 0xCAFEULL);
  ASSERT_EQ(cli_slot >= 0, 1, "grant_cap installs badged CAP_W directly into child");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, echo_raw, CAP_W, 0), EIPC_PERM, "grant_cap beyond max_caps rejected");

  memset(&hresp, 0, sizeof(hresp));
  hresp.status = 0;
  hresp.data[0] = (uint64)srv_slot;
  hresp.data[1] = (uint64)cli_slot;
  ASSERT_EQ(ipc_reply(hreq.rcvid, &hresp), EIPC_OK, "parent reply handshake");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, echo_raw, CAP_W, 0), EIPC_DEAD, "spent rcvid rejected by grant_cap");
  ASSERT_EQ(ipc_close(boot_srv), EIPC_OK, "parent close boot_srv");

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x777ULL;
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_OK, "RPC to child via granted CAP_R");
  ASSERT_EQ(resp.status, 99, "child reply status");

  struct ipc_request_msg em;
  memset(&em, 0, sizeof(em));
  ASSERT_EQ(ipc_recv(echo_srv, &em), EIPC_OK, "parent recv badged ping from child");
  ASSERT_EQ(em.tag, 0x888ULL, "badged ping tag");
  ASSERT_EQ(em.badge, 0xCAFEULL, "granted CAP_W unforgeable badge stamped");
  ASSERT_EQ(ipc_close(echo_srv), EIPC_OK, "close echo_srv");
  ASSERT_EQ(ipc_close(echo_raw), EIPC_OK, "close echo_raw");

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "child exit");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target receiver==0 again after child exits");

  ASSERT_EQ(ipc_close(scoped_gw), EIPC_OK, "close scoped_gw");
  ASSERT_EQ(ipc_close(gr_only), EIPC_OK, "close gr_only");
  ASSERT_EQ(ipc_close(gw_only), EIPC_OK, "close gw_only");
  ASSERT_EQ(ipc_close(sup), EIPC_OK, "close sup");
  printf("OK\n");
}

// 13. Regression test for AUD-02 (same-endpoint restart receiver_epoch ABA) &
//     AUD-07 (kexec cancels BLOCKED_REPLY callers and advances receiver_epoch)
static void
test_aud02_restart_epoch_aba(void)
{
  printf("[13/15] testing AUD-02 restart receiver_epoch ABA & kexec teardown... ");

  // Part A: Tight SMP race between worker closing sole CAP_R and supervisor
  // minting successor CAP_R + delivering notifications on the SAME ep.
  int ep = ipc_ep_create();
  int sup_n = ipc_cap_mint(ep, CAP_N, 0);

  int cmd_raw = ipc_ep_create();
  int cmd_srv = ipc_cap_mint(cmd_raw, CAP_R, 0);
  int cmd_cli = ipc_cap_mint(cmd_raw, CAP_W, 0);
  ipc_close(cmd_raw);

  int done_raw = ipc_ep_create();
  int done_srv = ipc_cap_mint(done_raw, CAP_R, 0);
  int done_cli = ipc_cap_mint(done_raw, CAP_W, 0);
  ipc_close(done_raw);

  const int ITERS = 120;
  int wpid = fork();
  if(wpid == 0){
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    for(int iter = 0; iter < ITERS; iter++){
      memset(&m, 0, sizeof(m));
      memset(&r, 0, sizeof(r));
      m.tag = (uint64)iter;
      if(ipc_call_caps(cmd_cli, &m, &r, 1) != EIPC_OK)
        break;
      int srv1 = r.status;
      ASSERT_EQ(srv1 >= 0, 1, "worker granted srv1");

      // Notify parent that srv1 is installed, then race ipc_close(srv1)!
      ASSERT_EQ(ipc_send(done_cli, &m), EIPC_OK, "worker signal ready");
      if((iter & 3) == 0)
        for(volatile int k = 0; k < 150; k++) ;
      ASSERT_EQ(ipc_close(srv1), EIPC_OK, "worker close srv1");
      ASSERT_EQ(ipc_send(done_cli, &m), EIPC_OK, "worker signal closed");
    }
    ipc_close(cmd_cli);
    ipc_close(done_cli);
    exit(0);
  }
  ipc_close(cmd_cli);
  ipc_close(done_cli);

  struct ipc_request_msg m;
  struct ipc_reply_msg r;
  for(int iter = 0; iter < ITERS; iter++){
    ASSERT_EQ(ipc_recv(cmd_srv, &m), EIPC_OK, "parent recv cap request");
    int gslot = ipc_grant_cap(m.rcvid, ep, CAP_R, 0);
    ASSERT_EQ(gslot >= 0, 1, "parent grant srv1 CAP_R");
    memset(&r, 0, sizeof(r));
    r.status = gslot;
    ASSERT_EQ(ipc_reply(m.rcvid, &r), EIPC_OK, "parent reply srv1");

    ASSERT_EQ(ipc_recv(done_srv, &m), EIPC_OK, "parent wait srv1 ready");
    // Spin until the exact moment worker's ipc_close(srv1) clears ep->receiver = 0
    // (while worker may still be racing in teardown).
    while(ipc_notify(sup_n, 1ULL) != EIPC_DEAD)
      ;

    int srv2 = ipc_cap_mint(ep, CAP_R, 0);
    ASSERT_EQ(srv2 >= 0, 1, "parent mint successor srv2 on same ep");
    ASSERT_EQ(ipc_notify(sup_n, 2ULL), EIPC_OK, "notify successor srv2 on same ep");

    // Wait until worker's ipc_close(srv1) has fully returned.
    ASSERT_EQ(ipc_recv(done_srv, &m), EIPC_OK, "parent wait worker close complete");

    ASSERT_EQ(ipc_recv(srv2, &m), EIPC_OK, "recv notification on surviving srv2");
    ASSERT_EQ(m.tag, IPC_TAG_NOTIFY, "srv2 notify tag");
    ASSERT_EQ(m.notify, 2ULL, "srv2 notify bit");
    ASSERT_EQ(ipc_close(srv2), EIPC_OK, "parent close srv2");
  }

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "AUD-02 worker clean exit");
  ipc_close(cmd_srv);
  ipc_close(done_srv);
  ipc_close(sup_n);
  ipc_close(ep);

  // Part B: Server holding CAP_R + unanswered BLOCKED_REPLY caller calls
  // exec("echo"): caller must wake with EIPC_DEAD, and once the exec'd child
  // exits, the endpoint cleanly accepts a new CAP_R receiver generation.
  int exec_ep = ipc_ep_create();
  int exec_cli = ipc_cap_mint(exec_ep, CAP_W, 0);
  struct cap_grant_spec xspec = { exec_ep, CAP_R, 0 };
  int xsrv = -1;
  if(fork_with_caps(&xspec, 1, &xsrv) == 0){
    struct ipc_request_msg xreq;
    ASSERT_EQ(ipc_recv(xsrv, &xreq), EIPC_OK, "pre-exec accept caller into BLOCKED_REPLY");
    // Replace image via exec() WITHOUT replying or closing xsrv!
    close(1);
    char *eargv[] = { "echo", 0 };
    exec("echo", eargv);
    exit(2);
  }

  memset(&m, 0, sizeof(m));
  memset(&r, 0, sizeof(r));
  m.tag = 0x999;
  ASSERT_EQ(ipc_call(exec_cli, &m, &r), EIPC_DEAD, "kexec cancels orphan BLOCKED_REPLY caller");
  wait(&st);
  ASSERT_EQ(st, 0, "exec server clean exit");

  int probe_r = ipc_cap_mint(exec_ep, CAP_R, 0);
  ASSERT_EQ(probe_r >= 0, 1, "mint successor CAP_R after exec child exit");
  ipc_close(exec_cli);
  ipc_close(exec_ep);
  ASSERT_EQ(ipc_recv(probe_r, &m), EIPC_DEAD, "successor CAP_R clean EOF");
  ipc_close(probe_r);

  printf("OK\n");
}

#define TOPO_CHECK(cond, code) do { if(!(cond)) exit(code); } while(0)

// 14. Test process-bound dependency topology tiers (proc_set_tier/proc_get_tier
//     monotonicity & parent bootstrap gate, EIPC_TOPO truncation on self/lateral/
//     upward/user-callback calls, CAP_N upward notification freedom, live vfsd
//     tier=110 boundary, and kernel ipc_kcall / wait() enforcement)
static void
test_ipc_topology_tier_truncation(void)
{
  printf("[14/15] testing IPC dependency topology tier truncation... ");

  // Ordinary user processes start untiered (PROC_TIER_FREE == 0) and are
  // restricted to write-once assignment within [1, PROC_TIER_USER_MAX] (1..99).
  ASSERT_EQ(proc_get_tier(), PROC_TIER_FREE, "user process default tier == 0");

  // Untiered self-call on an endpoint owned by the caller must fail with
  // EIPC_BUSY instead of blocking forever on its own receive queue.
  int self_ep = ipc_ep_create();
  ASSERT_EQ(self_ep >= 0, 1, "self-call endpoint create");
  int self_r = ipc_cap_mint(self_ep, CAP_R, 0);
  ASSERT_EQ(self_r >= 0, 1, "self-call mint CAP_R");
  int self_w = ipc_cap_mint(self_ep, CAP_W, 0);
  ASSERT_EQ(self_w >= 0, 1, "self-call mint CAP_W");
  struct ipc_request_msg self_req;
  struct ipc_reply_msg self_rep;
  memset(&self_req, 0, sizeof(self_req));
  memset(&self_rep, 0, sizeof(self_rep));
  ASSERT_EQ(ipc_send(self_w, &self_req), EIPC_BUSY, "untiered self-send rejected EIPC_BUSY");
  ASSERT_EQ(ipc_call(self_w, &self_req, &self_rep), EIPC_BUSY, "untiered self-call rejected EIPC_BUSY");
  ASSERT_EQ(ipc_close(self_w), EIPC_OK, "self-call close CAP_W");
  ASSERT_EQ(ipc_close(self_r), EIPC_OK, "self-call close CAP_R");
  ASSERT_EQ(ipc_close(self_ep), EIPC_OK, "self-call close factory");
  ASSERT_EQ(ipc_close(self_w), EIPC_INVAL, "self-call CAP_W slot released");
  ASSERT_EQ(ipc_close(self_r), EIPC_INVAL, "self-call CAP_R slot released");
  ASSERT_EQ(ipc_close(self_ep), EIPC_INVAL, "self-call factory slot released");

  ASSERT_EQ(proc_set_tier(0, PROC_TIER_FREE), -1, "tier == 0 rejected");
  ASSERT_EQ(proc_set_tier(0, -1), -1, "negative proc tier rejected");
  ASSERT_EQ(proc_set_tier(0, PROC_TIER_MAX + 1), -1, "overflow proc tier rejected");
  ASSERT_EQ(proc_set_tier(0, PROC_TIER_SVC_MIN), -1, "user setting service tier 100 rejected");
  ASSERT_EQ(proc_set_tier(0, 110), -1, "user setting vfsd tier 110 rejected");
  ASSERT_EQ(proc_set_tier(0, PROC_TIER_MAX), -1, "user setting max service tier rejected");
  ASSERT_EQ(proc_set_tier(-5, 10), -1, "negative pid rejected");
  ASSERT_EQ(proc_set_tier(1, 10), -1, "setting init (non-child) tier rejected");

  // Remote proc_set_tier(child_pid, tier) must ONLY succeed while child is frozen
  // in BLOCKED_REPLY on parent (rejected when child is running/sleeping elsewhere).
  int free_child = fork();
  ASSERT_EQ(free_child >= 0, 1, "fork free_child");
  if(free_child == 0){
    pause(3);
    exit(0);
  }
  pause(1);
  ASSERT_EQ(proc_set_tier(free_child, 15), -1, "remote set_tier on non-BLOCKED_REPLY child rejected");
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "free_child clean exit");

  // Build 3-layer process DAG:
  //   Untiered Client (parent, tier 0) -> Mid (tier 15) -> Leaf (tier 25),
  //   plus Sibling (tier 15) and Dead endpoint (no receiver).
  int mid_ep = ipc_ep_create();
  int sib_ep = ipc_ep_create();
  int leaf_ep = ipc_ep_create();
  int dead_ep = ipc_ep_create();
  int up_ep = ipc_ep_create();

  int up_recv = ipc_cap_mint(up_ep, CAP_R, 0);
  ASSERT_EQ(up_recv >= 0, 1, "parent mint untiered up_recv");
  int mid_cli = ipc_cap_mint(mid_ep, CAP_W, 0x15);
  int sib_pin = ipc_cap_mint(sib_ep, CAP_W, 0);
  int leaf_pin = ipc_cap_mint(leaf_ep, CAP_W, 0);

  // Spawn Sibling process at tier 15 (stays alive until sib_pin closes -> EIPC_DEAD).
  struct cap_grant_spec sib_spec = { sib_ep, CAP_R, 0 };
  int sib_r = -1;
  if(fork_with_caps_tiered(&sib_spec, 1, &sib_r, 15) == 0){
    TOPO_CHECK(proc_get_tier() == 15, 10);
    // Write-once: neither same-tier, raising, nor lowering is allowed once set!
    TOPO_CHECK(proc_set_tier(0, 15) == -1, 11);
    TOPO_CHECK(proc_set_tier(0, 20) == -1, 12);
    TOPO_CHECK(proc_set_tier(0, 14) == -1, 13);
    struct ipc_request_msg sreq;
    int rc = ipc_recv(sib_r, &sreq);
    TOPO_CHECK(rc == EIPC_DEAD, 14);
    ipc_close(sib_r);
    exit(0);
  }

  // Spawn Leaf process at tier 25: tests upward truncation (25->15, 25->untiered(0)),
  // EIPC_DEAD precedence on dead_ep, and legal upward CAP_N notification.
  struct cap_grant_spec leaf_specs[5] = {
    { leaf_ep, CAP_R, 0 },
    { mid_ep,  CAP_W, 0x2515 },
    { up_ep,   CAP_W, 0x2500 },
    { up_ep,   CAP_N, 0 },
    { dead_ep, CAP_W, 0 },
  };
  int leaf_slots[5];
  if(fork_with_caps_tiered(leaf_specs, 5, leaf_slots, 25) == 0){
    TOPO_CHECK(proc_get_tier() == 25, 20);
    TOPO_CHECK(proc_set_tier(0, 25) == -1, 21);
    TOPO_CHECK(proc_set_tier(0, 30) == -1, 22);
    TOPO_CHECK(proc_set_tier(0, 15) == -1, 23);

    struct ipc_request_msg lreq, bad_req;
    struct ipc_reply_msg bad_rep, lrep;
    TOPO_CHECK(ipc_recv(leaf_slots[0], &lreq) == EIPC_OK, 24);
    TOPO_CHECK(lreq.tag == 0x1525, 25);

    memset(&bad_req, 0, sizeof(bad_req));
    memset(&bad_rep, 0, sizeof(bad_rep));
    bad_req.tag = 0xBAD1;
    // Upward blocking calls/sends from tier 25 -> tier 15 must truncate with EIPC_TOPO.
    TOPO_CHECK(ipc_call(leaf_slots[1], &bad_req, &bad_rep) == EIPC_TOPO, 26);
    TOPO_CHECK(ipc_send(leaf_slots[1], &bad_req) == EIPC_TOPO, 27);
    // Upward blocking call/send to untiered parent process (tier 0) must also truncate!
    TOPO_CHECK(ipc_call(leaf_slots[2], &bad_req, &bad_rep) == EIPC_TOPO, 28);
    TOPO_CHECK(ipc_send(leaf_slots[2], &bad_req) == EIPC_TOPO, 29);
    // Endpoint with no CAP_R receiver must still return EIPC_DEAD before EIPC_TOPO.
    TOPO_CHECK(ipc_call(leaf_slots[4], &bad_req, &bad_rep) == EIPC_DEAD, 30);
    // Upward non-blocking ipc_notify (CAP_N) must succeed!
    TOPO_CHECK(ipc_notify(leaf_slots[3], 0xA5ULL) == EIPC_OK, 31);

    memset(&lrep, 0, sizeof(lrep));
    lrep.status = 0;
    lrep.data[0] = lreq.data[0] + 0x2500;
    TOPO_CHECK(ipc_reply(lreq.rcvid, &lrep) == EIPC_OK, 32);

    for(int i = 0; i < 5; i++)
      ipc_close(leaf_slots[i]);
    exit(0);
  }

  // Spawn Mid process at tier 15: tests self-call (15->15), lateral sibling call
  // (15->15) across ipc_call/ipc_call_grant/ipc_call_caps/ipc_send, upward call
  // to untiered parent (15->0), and valid downward call (15->25).
  struct cap_grant_spec mid_specs[5] = {
    { mid_ep,  CAP_R, 0 },
    { mid_ep,  CAP_W, 0 },
    { sib_ep,  CAP_W, 0 },
    { up_ep,   CAP_W, 0 },
    { leaf_ep, CAP_W, 0x1525 },
  };
  int mid_slots[5];
  if(fork_with_caps_tiered(mid_specs, 5, mid_slots, 15) == 0){
    TOPO_CHECK(proc_get_tier() == 15, 40);

    struct ipc_request_msg mreq, dreq;
    struct ipc_reply_msg drep, mrep;
    TOPO_CHECK(ipc_recv(mid_slots[0], &mreq) == EIPC_OK, 42);

    memset(&dreq, 0, sizeof(dreq));
    memset(&drep, 0, sizeof(drep));
    dreq.tag = 0xBAD2;
    uint64 dummy_word = 0x1234;
    struct ipc_grant g = { (uint64)&dummy_word, sizeof(dummy_word), IPC_GRANT_R };

    // Self-call (15 -> 15) truncated.
    TOPO_CHECK(ipc_call(mid_slots[1], &dreq, &drep) == EIPC_TOPO, 43);
    TOPO_CHECK(ipc_send(mid_slots[1], &dreq) == EIPC_TOPO, 44);
    // Lateral sibling call (15 -> 15) truncated across all blocking send variants.
    TOPO_CHECK(ipc_call(mid_slots[2], &dreq, &drep) == EIPC_TOPO, 45);
    TOPO_CHECK(ipc_call_grant(mid_slots[2], &dreq, &drep, &g, 1) == EIPC_TOPO, 46);
    TOPO_CHECK(ipc_call_caps(mid_slots[2], &dreq, &drep, 1) == EIPC_TOPO, 47);
    TOPO_CHECK(ipc_send(mid_slots[2], &dreq) == EIPC_TOPO, 48);
    // Upward call to untiered parent process (15 -> 0) truncated.
    TOPO_CHECK(ipc_call(mid_slots[3], &dreq, &drep) == EIPC_TOPO, 49);
    TOPO_CHECK(ipc_send(mid_slots[3], &dreq) == EIPC_TOPO, 50);

    // Valid downward call (15 -> 25) succeeds.
    dreq.tag = 0x1525;
    dreq.data[0] = mreq.data[0] + 0x150;
    TOPO_CHECK(ipc_call(mid_slots[4], &dreq, &drep) == EIPC_OK, 52);
    TOPO_CHECK(drep.status == 0, 53);

    memset(&mrep, 0, sizeof(mrep));
    mrep.status = 0;
    mrep.data[0] = drep.data[0] + 1;
    TOPO_CHECK(ipc_reply(mreq.rcvid, &mrep) == EIPC_OK, 54);

    for(int i = 0; i < 5; i++)
      ipc_close(mid_slots[i]);
    exit(0);
  }

  ipc_close(mid_ep);
  ipc_close(sib_ep);
  ipc_close(leaf_ep);
  ipc_close(dead_ep);
  ipc_close(up_ep);
  ipc_close(leaf_pin);

  struct ipc_request_msg creq, nmsg;
  struct ipc_reply_msg cresp;
  memset(&creq, 0, sizeof(creq));
  memset(&cresp, 0, sizeof(cresp));
  creq.tag = 0x0115;
  creq.data[0] = 7;
  ASSERT_EQ(ipc_call(mid_cli, &creq, &cresp), EIPC_OK, "client (0) -> mid (15) -> leaf (25)");
  ASSERT_EQ(cresp.status, 0, "3-layer DAG status");
  ASSERT_EQ(cresp.data[0], 7 + 0x150 + 0x2500 + 1, "3-layer DAG payload");

  memset(&nmsg, 0, sizeof(nmsg));
  ASSERT_EQ(ipc_recv(up_recv, &nmsg), EIPC_OK, "parent recv upward CAP_N notify from leaf");
  ASSERT_EQ(nmsg.tag, IPC_TAG_NOTIFY, "upward notify tag");
  ASSERT_EQ(nmsg.notify, 0xA5ULL, "upward notify bitmask");

  ipc_close(mid_cli);
  ipc_close(sib_pin);
  ipc_close(up_recv);

  for(int i = 0; i < 3; i++){
    wait(&st);
    ASSERT_EQ(st, 0, "DAG child clean exit");
  }

  // Verify write-once immutability across fork(), user domain ceiling (99 < vfsd 110),
  // parent remote bootstrap domain gate (< 100), and upward wait() rejection.
  int boot_gate_raw = ipc_ep_create();
  int boot_gate_srv = ipc_cap_mint(boot_gate_raw, CAP_R, 0);
  int boot_gate_cli = ipc_cap_mint(boot_gate_raw, CAP_W, 0);
  ipc_close(boot_gate_raw);
  int bg_pid = fork();
  ASSERT_EQ(bg_pid >= 0, 1, "fork boot_gate child");
  if(bg_pid == 0){
    ipc_close(boot_gate_srv);
    struct ipc_request_msg hreq;
    struct ipc_reply_msg hrep;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hrep, 0, sizeof(hrep));
    hreq.tag = 1;
    TOPO_CHECK(ipc_call(boot_gate_cli, &hreq, &hrep) == EIPC_OK, 58);
    ipc_close(boot_gate_cli);
    TOPO_CHECK(proc_get_tier() == PROC_TIER_USER_MAX, 59);
    TOPO_CHECK(proc_set_tier(0, PROC_TIER_USER_MAX) == -1, 60);
    exit(0);
  }
  ipc_close(boot_gate_cli);
  struct ipc_request_msg bg_req;
  struct ipc_reply_msg bg_rep;
  memset(&bg_req, 0, sizeof(bg_req));
  memset(&bg_rep, 0, sizeof(bg_rep));
  ASSERT_EQ(ipc_recv(boot_gate_srv, &bg_req), EIPC_OK, "recv boot_gate handshake");
  // Non-init parent cannot assign service tier >= 100 even to BLOCKED_REPLY child!
  ASSERT_EQ(proc_set_tier(bg_pid, PROC_TIER_SVC_MIN), -1, "remote service tier 100 rejected");
  ASSERT_EQ(proc_set_tier(bg_pid, PROC_TIER_USER_MAX), 0, "remote user max tier 99 allowed once");
  ASSERT_EQ(proc_set_tier(bg_pid, PROC_TIER_USER_MAX), -1, "second remote set_tier rejected (write-once)");
  ASSERT_EQ(ipc_reply(bg_req.rcvid, &bg_rep), EIPC_OK, "reply boot_gate handshake");
  ipc_close(boot_gate_srv);
  wait(&st);
  ASSERT_EQ(st, 0, "boot_gate child clean exit");

  int p1 = fork();
  ASSERT_EQ(p1 >= 0, 1, "fork user ceiling & upward-wait probe");
  if(p1 == 0){
    TOPO_CHECK(proc_get_tier() == PROC_TIER_FREE, 61);
    // Fork an untiered live child (tier 0) BEFORE locking p1 itself to tier 99!
    int p_up = fork();
    TOPO_CHECK(p_up >= 0, 62);
    if(p_up == 0){
      pause(3);
      exit(0);
    }

    TOPO_CHECK(proc_set_tier(0, PROC_TIER_USER_MAX) == 0, 63);
    TOPO_CHECK(proc_get_tier() == PROC_TIER_USER_MAX, 64);
    // Write-once: cannot re-set or alter after locking!
    TOPO_CHECK(proc_set_tier(0, PROC_TIER_USER_MAX) == -1, 65);
    TOPO_CHECK(proc_set_tier(0, 50) == -1, 66);
    // Upward wait() on live tier-0 child while p1 is tier 99 must fail (-1)!
    int gst = 0;
    TOPO_CHECK(wait(&gst) == -1, 67);

    // At max user tier 99 (< vfsd 110), VFS IPC, fork(), and disk exec() still work,
    // and forked grandchild inherits locked tier 99!
    struct ipc_request_msg vreq;
    struct ipc_reply_msg vrep;
    memset(&vreq, 0, sizeof(vreq));
    memset(&vrep, 0, sizeof(vrep));
    vreq.tag = VFS_OP_PING;
    TOPO_CHECK(ipc_call(vfs_cap(), &vreq, &vrep) == EIPC_OK && vrep.status == 0, 68);

    int p2 = fork();
    TOPO_CHECK(p2 >= 0, 69);
    if(p2 == 0){
      TOPO_CHECK(proc_get_tier() == PROC_TIER_USER_MAX, 70);
      TOPO_CHECK(proc_set_tier(0, PROC_TIER_USER_MAX) == -1, 71);
      TOPO_CHECK(proc_set_tier(0, 10) == -1, 72);
      close(1);
      char *eargv[] = { "echo", 0 };
      exec("echo", eargv);
      exit(73);
    }
    // Wait until p_up (tier 0) has also exited to ZOMBIE so non-blocking reaping succeeds.
    pause(4);
    int reaped = 0;
    for(int i = 0; i < 2; i++){
      int w = wait(&gst);
      TOPO_CHECK(w > 0 && gst == 0, 74);
      reaped++;
    }
    TOPO_CHECK(reaped == 2, 75);
    exit(0);
  }
  wait(&st);
  ASSERT_EQ(st, 0, "write-once user ceiling & service domain isolation");

  // Verify that promoting a BLOCKED_REPLY child to tier > 0 blocks the parent
  // from starting 2-hop/N-hop blocking IPC, wait(), or locking its own tier
  // until the parent replies to that child.
  int inv_raw = ipc_ep_create();
  int inv_srv = ipc_cap_mint(inv_raw, CAP_R, 0);
  int inv_cli = ipc_cap_mint(inv_raw, CAP_W, 0);
  ipc_close(inv_raw);
  int inv_child = fork();
  ASSERT_EQ(inv_child >= 0, 1, "fork inverted-wait child");
  if(inv_child == 0){
    ipc_close(inv_srv);
    struct ipc_request_msg hreq;
    struct ipc_reply_msg hrep;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hrep, 0, sizeof(hrep));
    hreq.tag = 0x42;
    TOPO_CHECK(ipc_call(inv_cli, &hreq, &hrep) == EIPC_OK && hrep.status == 7, 76);
    ipc_close(inv_cli);
    exit(0);
  }
  ipc_close(inv_cli);
  struct ipc_request_msg ireq;
  struct ipc_reply_msg irep;
  memset(&ireq, 0, sizeof(ireq));
  memset(&irep, 0, sizeof(irep));
  ASSERT_EQ(ipc_recv(inv_srv, &ireq), EIPC_OK, "recv inverted-wait handshake");
  ASSERT_EQ(proc_set_tier(inv_child, 20), 0, "promote BLOCKED_REPLY child to tier 20");
  // While inv_child(20) is blocked on us, any blocking call, wait, or self-tier must fail.
  struct ipc_request_msg ping_req;
  struct ipc_reply_msg ping_rep;
  memset(&ping_req, 0, sizeof(ping_req));
  memset(&ping_rep, 0, sizeof(ping_rep));
  ping_req.tag = VFS_OP_PING;
  ASSERT_EQ(ipc_call(vfs_cap(), &ping_req, &ping_rep), EIPC_TOPO, "blocking call rejected while holding tiered child");
  ASSERT_EQ(wait(&st), -1, "wait() rejected while holding tiered child");
  ASSERT_EQ(proc_set_tier(0, 10), -1, "self set_tier rejected while holding tiered child");
  // Once we reply, out-degree restriction clears immediately.
  irep.status = 7;
  ASSERT_EQ(ipc_reply(ireq.rcvid, &irep), EIPC_OK, "reply clears inverted-wait guard");
  ipc_close(inv_srv);
  ASSERT_EQ(ipc_call(vfs_cap(), &ping_req, &ping_rep), EIPC_OK, "blocking call succeeds after reply");
  ASSERT_EQ(wait(&st), inv_child, "reap inverted-wait child");
  ASSERT_EQ(st, 0, "inverted-wait child clean exit");

  printf("OK\n");
}

static void
test_audit_p1_regressions(void)
{
  printf("[15b] testing fork/grant lock order and reply_recv validation... ");

  // 1. Stress concurrent fork() against ipc_grant_cap() with forged rcvids on
  //    a shared endpoint (regression for C-01 p->lock <-> ep->lock AB-BA deadlock).
  int ep = ipc_ep_create();
  ASSERT_EQ(ep >= 0, 1, "C-01 ep create");
  int cli_w = ipc_cap_mint(ep, CAP_W, 0);
  ASSERT_EQ(cli_w >= 0, 1, "C-01 mint CAP_W");

  int spammer = fork();
  ASSERT_EQ(spammer >= 0, 1, "C-01 fork spammer");
  if(spammer == 0){
    ipc_close(cli_w);
    // Child only inherited CAP_W if any; create its own factory to spam ipc_grant_cap.
    int lep = ipc_ep_create();
    for(int round = 0; round < 16; round++){
      for(uint64 idx = 0; idx < 64; idx++){
        uint64 forged = (1ULL << 7) | idx;
        (void)ipc_grant_cap(forged, lep, CAP_W, 0);
      }
    }
    ipc_close(lep);
    exit(0);
  }

  int spammer_reaped = 0;
  for(int i = 0; i < 24; i++){
    int p = fork();
    ASSERT_EQ(p >= 0, 1, "C-01 fork worker");
    if(p == 0){
      ipc_close(cli_w);
      exit(0);
    }
    // Also spam ipc_grant_cap on the shared ep while child forks/exits.
    for(uint64 idx = 0; idx < 16; idx++)
      (void)ipc_grant_cap((1ULL << 7) | idx, ep, CAP_W, 0);
    for(;;){
      int st = -1;
      int w = wait(&st);
      ASSERT_EQ(st, 0, "C-01 child exit");
      if(w == p)
        break;
      ASSERT_EQ(w, spammer, "C-01 unexpected child pid");
      spammer_reaped = 1;
    }
  }
  if(!spammer_reaped){
    int sst = -1;
    ASSERT_EQ(wait(&sst), spammer, "C-01 reap spammer");
    ASSERT_EQ(sst, 0, "C-01 spammer exit");
  }

  // 2. ipc_reply_recv(..., unext_req == 0) must fail BEFORE delivering reply
  //    so the caller remains BLOCKED_REPLY and receives the real follow-up reply.
  int rr_srv = ipc_cap_mint(ep, CAP_R, 0);
  ASSERT_EQ(rr_srv >= 0, 1, "L-03 mint CAP_R");
  int cpid = fork();
  ASSERT_EQ(cpid >= 0, 1, "L-03 fork caller");
  if(cpid == 0){
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.tag = 0x55;
    int rc = ipc_call(cli_w, &req, &rep);
    if(rc != EIPC_OK || rep.status != 0x1234)
      exit(1);
    exit(0);
  }

  struct ipc_request_msg req;
  struct ipc_reply_msg bad_rep, good_rep;
  memset(&req, 0, sizeof(req));
  memset(&bad_rep, 0, sizeof(bad_rep));
  memset(&good_rep, 0, sizeof(good_rep));
  ASSERT_EQ(ipc_recv(rr_srv, &req), EIPC_OK, "L-03 recv caller");
  bad_rep.status = 0xbad;
  ASSERT_EQ(ipc_reply_recv(rr_srv, req.rcvid, &bad_rep, 0), EIPC_INVAL,
            "L-03 reply_recv NULL unext_req rejected");
  good_rep.status = 0x1234;
  ASSERT_EQ(ipc_reply(req.rcvid, &good_rep), EIPC_OK,
            "L-03 caller still waiting after failed reply_recv");
  int cst = -1;
  ASSERT_EQ(wait(&cst), cpid, "L-03 reap caller");
  ASSERT_EQ(cst, 0, "L-03 caller saw good_rep only");

  ipc_close(rr_srv);
  ipc_close(cli_w);
  ipc_close(ep);
  printf("OK\n");
}

// 15. Test per-process capability name table, uniqueness, bounds & fork/execve inheritance
static int
run_exec_cap_probe(void)
{
  if(getenv("PATH") != 0)
    return 10;
  int vcap = ipc_cap_find(CAP_NAME_VFSD);
  if(vcap < 0 || vfs_cap() != vcap)
    return 11;

  // Inherited CAP_R/CAP_GRANT_* from parent must still be absent after fork+execve.
  if(ipc_cap_find("probe.parent.ctl") != EIPC_NOENT ||
     ipc_cap_find("probe.parent.r") != EIPC_NOENT)
    return 12;

  int wslot = ipc_cap_find("probe.exec.w");
  int nslot = ipc_cap_find("probe.exec.n");
  int rslot = ipc_cap_find("probe.exec.r");
  if(wslot < 0 || nslot < 0 || rslot < 0 ||
     wslot == nslot || wslot == rslot || nslot == rslot)
    return 13;

  char nbuf[NCAPNAME];
  memset(nbuf, 0x7f, sizeof(nbuf));
  if(ipc_cap_get_name(rslot, nbuf, sizeof(nbuf)) != 12 ||
     strcmp(nbuf, "probe.exec.r") != 0)
    return 14;

  if(ipc_notify(nslot, 0x5AULL) != EIPC_OK)
    return 15;

  struct ipc_request_msg m;
  memset(&m, 0, sizeof(m));
  m.tag = 0xE7ECULL;
  m.data[0] = (uint64)(((uint32)wslot << 8) | (uint32)nslot);
  if(ipc_send(wslot, &m) != EIPC_OK)
    return 16;

  ipc_close(rslot);
  ipc_close(nslot);
  ipc_close(wslot);
  return 0;
}

static void
test_cap_name_table_and_inheritance(void)
{
  printf("[15/15] testing capability name table & fork/exec inheritance... ");

  // Verify CAP_NAME_VFSD is resolved dynamically (no hardcoded slot 15 needed).
  int vslot = ipc_cap_find(CAP_NAME_VFSD);
  ASSERT_EQ(vslot >= 0 && vslot < NOIPC, 1, "find CAP_NAME_VFSD");
  ASSERT_EQ(vfs_cap(), vslot, "ulib vfs_cap matches ipc_cap_find");

  char nbuf[NCAPNAME + 4];
  memset(nbuf, 'X', sizeof(nbuf));
  ASSERT_EQ(ipc_cap_get_name(vslot, nbuf, NCAPNAME), 4, "get CAP_NAME_VFSD len");
  ASSERT_EQ(strcmp(nbuf, CAP_NAME_VFSD), 0, "get CAP_NAME_VFSD value");

  // Pad lower slots so test capabilities land on non-trivial indices.
  int pad0 = ipc_ep_create();
  int pad1 = ipc_ep_create();
  int ep_a = ipc_ep_create();
  int ep_b = ipc_ep_create();
  ASSERT_EQ(pad0 >= 0 && pad1 >= 0 && ep_a >= 0 && ep_b >= 0, 1, "create eps");
  ASSERT_EQ(ipc_close(pad0), EIPC_OK, "close pad0");

  // Freshly created capability starts unnamed ("").
  memset(nbuf, 'Z', sizeof(nbuf));
  ASSERT_EQ(ipc_cap_get_name(ep_a, nbuf, sizeof(nbuf)), 0, "fresh cap unnamed len");
  ASSERT_EQ(nbuf[0], '\0', "fresh cap unnamed NUL");

  // Invalid indices, NULL (VA 0 readable .text trap!), empty search, bad VA, and length bounds.
  ASSERT_EQ(ipc_cap_find((const char *)0), EIPC_INVAL, "find NULL rejected");
  ASSERT_EQ(ipc_cap_find(""), EIPC_INVAL, "find empty string rejected");
  ASSERT_EQ(ipc_cap_find((const char *)0xffffffffffff0000ULL), EIPC_INVAL, "find bad high VA");
  ASSERT_EQ(ipc_cap_find("no.such.cap"), EIPC_NOENT, "find missing returns EIPC_NOENT");

  ASSERT_EQ(ipc_cap_set_name(-1, "bad"), EIPC_INVAL, "set_name negative slot");
  ASSERT_EQ(ipc_cap_set_name(NOIPC, "bad"), EIPC_INVAL, "set_name OOB slot");
  ASSERT_EQ(ipc_cap_set_name(pad0, "bad"), EIPC_INVAL, "set_name closed slot");
  ASSERT_EQ(ipc_cap_get_name(-1, nbuf, NCAPNAME), EIPC_INVAL, "get_name negative slot");
  ASSERT_EQ(ipc_cap_get_name(pad0, nbuf, NCAPNAME), EIPC_INVAL, "get_name closed slot");
  ASSERT_EQ(ipc_cap_get_name(ep_a, (char *)0, NCAPNAME), EIPC_INVAL, "get_name NULL buf");
  ASSERT_EQ(ipc_cap_get_name(ep_a, nbuf, 0), EIPC_INVAL, "get_name zero len");
  ASSERT_EQ(ipc_cap_get_name(ep_a, (char *)0x4, NCAPNAME), EIPC_INVAL, "get_name .text RO VA");

  // Exact max length (NCAPNAME - 1 chars) succeeds; NCAPNAME chars without NUL fails cleanly.
  char max_name[NCAPNAME];
  char over_name[NCAPNAME + 2];
  for(int i = 0; i < NCAPNAME - 1; i++)
    max_name[i] = 'a' + (i % 26);
  max_name[NCAPNAME - 1] = '\0';
  for(int i = 0; i < NCAPNAME + 1; i++)
    over_name[i] = 'k';
  over_name[NCAPNAME + 1] = '\0';

  ASSERT_EQ(ipc_cap_set_name(ep_a, over_name), EIPC_INVAL, "set_name overlong rejected");
  ASSERT_EQ(ipc_cap_find(over_name), EIPC_INVAL, "find overlong rejected");
  ASSERT_EQ(ipc_cap_set_name(ep_a, max_name), EIPC_OK, "set_name max valid length");
  ASSERT_EQ(ipc_cap_find(max_name), ep_a, "find max valid length");
  ASSERT_EQ(ipc_cap_get_name(ep_a, nbuf, NCAPNAME - 1), EIPC_NOSPACE, "get_name short buf");
  ASSERT_EQ(ipc_cap_get_name(ep_a, nbuf, NCAPNAME), NCAPNAME - 1, "get_name exact buf");
  ASSERT_EQ(strcmp(nbuf, max_name), 0, "get_name max string match");

  // Bad user pointer on set_name must fail without clobbering existing name.
  ASSERT_EQ(ipc_cap_set_name(ep_a, (const char *)0xffffffffffff0000ULL), EIPC_INVAL,
            "set_name bad ptr rejected");
  ASSERT_EQ(ipc_cap_find(max_name), ep_a, "existing name preserved after bad set_name");

  // Uniqueness, idempotent self-set, rename, clear ("" and NULL), and close reuse.
  ASSERT_EQ(ipc_cap_set_name(ep_a, "alpha.cap"), EIPC_OK, "rename ep_a to alpha.cap");
  ASSERT_EQ(ipc_cap_find(max_name), EIPC_NOENT, "old name released after rename");
  ASSERT_EQ(ipc_cap_find("alpha.cap"), ep_a, "find alpha.cap");
  ASSERT_EQ(ipc_cap_set_name(ep_a, "alpha.cap"), EIPC_OK, "idempotent self set_name");
  ASSERT_EQ(ipc_cap_set_name(ep_b, "alpha.cap"), EIPC_BUSY, "duplicate name rejected");
  ASSERT_EQ(ipc_cap_set_name(ep_b, CAP_NAME_VFSD), EIPC_BUSY, "cannot shadow CAP_NAME_VFSD");

  ASSERT_EQ(ipc_cap_set_name(ep_a, ""), EIPC_OK, "clear name via empty string");
  ASSERT_EQ(ipc_cap_find("alpha.cap"), EIPC_NOENT, "cleared name not found");
  ASSERT_EQ(ipc_cap_set_name(ep_b, "alpha.cap"), EIPC_OK, "reuse cleared name on ep_b");
  ASSERT_EQ(ipc_cap_find("alpha.cap"), ep_b, "alpha.cap now points to ep_b");

  ASSERT_EQ(ipc_cap_set_name(ep_b, (const char *)0), EIPC_OK, "clear name via NULL");
  ASSERT_EQ(ipc_cap_get_name(ep_b, nbuf, sizeof(nbuf)), 0, "NULL-cleared len is 0");
  ASSERT_EQ(ipc_cap_set_name(ep_b, "ep.temp"), EIPC_OK, "label ep_b before close");
  ASSERT_EQ(ipc_close(ep_b), EIPC_OK, "close named ep_b");
  ASSERT_EQ(ipc_cap_find("ep.temp"), EIPC_NOENT, "closed slot name gone");
  ASSERT_EQ(ipc_cap_set_name(ep_a, "ep.temp"), EIPC_OK, "reuse closed slot name");

  // Verify ipc_grant_cap installs an unnamed slot in caller (never leaks granter's label),
  // and verify fork() + execve(..., empty_envp) preserve CAP_W/CAP_N names while stripping
  // parent CAP_R / CAP_GRANT_* names.
  int srv_r = ipc_cap_mint(ep_a, CAP_R, 0);
  int cli_w = ipc_cap_mint(ep_a, CAP_W, 0x77ULL);
  int cli_n = ipc_cap_mint(ep_a, CAP_N, 0);
  ASSERT_EQ(srv_r >= 0 && cli_w >= 0 && cli_n >= 0, 1, "mint r/w/n on ep_a");
  ASSERT_EQ(ipc_cap_set_name(ep_a, "probe.parent.ctl"), EIPC_OK, "name parent ctl");
  ASSERT_EQ(ipc_cap_set_name(srv_r, "probe.parent.r"), EIPC_OK, "name parent r");
  ASSERT_EQ(ipc_cap_set_name(cli_w, "probe.exec.w"), EIPC_OK, "name inheritable w");
  ASSERT_EQ(ipc_cap_set_name(cli_n, "probe.exec.n"), EIPC_OK, "name inheritable n");

  int pid = fork();
  ASSERT_EQ(pid >= 0, 1, "fork for cap name inheritance");
  if(pid == 0){
    if(ipc_cap_find("probe.parent.ctl") != EIPC_NOENT ||
       ipc_cap_find("probe.parent.r") != EIPC_NOENT)
      exit(1);
    if(ipc_cap_find("probe.exec.w") != cli_w ||
       ipc_cap_find("probe.exec.n") != cli_n)
      exit(2);

    // Child can reuse parent's stripped CAP_R name and also create a retained CAP_R across execve.
    int local_ep = ipc_ep_create();
    int local_r = (local_ep >= 0) ? ipc_cap_mint(local_ep, CAP_R, 0) : -1;
    if(local_ep < 0 || local_r < 0)
      exit(3);
    if(ipc_cap_set_name(local_ep, "probe.parent.r") != EIPC_OK)
      exit(4);
    ipc_close(local_ep);
    if(ipc_cap_set_name(local_r, "probe.exec.r") != EIPC_OK)
      exit(5);

    // Also test ipc_grant_cap from parent arrives unnamed ("") before execve.
    struct ipc_request_msg greq;
    struct ipc_reply_msg grep;
    memset(&greq, 0, sizeof(greq));
    memset(&grep, 0, sizeof(grep));
    greq.tag = 0xC0DEULL;
    if(ipc_call_caps(cli_w, &greq, &grep, 1) != EIPC_OK || grep.status < 0)
      exit(6);
    int gslot = grep.status;
    char gname[NCAPNAME];
    if(ipc_cap_get_name(gslot, gname, sizeof(gname)) != 0 || gname[0] != '\0')
      exit(7);
    ipc_close(gslot);

    char *pargv[] = { "ipctest", "--exec-cap-probe", 0 };
    char *empty_envp[] = { 0 };
    execve("ipctest", pargv, empty_envp);
    execve("/ipctest", pargv, empty_envp);
    exit(8);
  }

  // Parent serves child's pre-exec grant_cap request, then receives post-exec notify + send!
  struct ipc_request_msg req;
  struct ipc_reply_msg rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  ASSERT_EQ(ipc_recv(srv_r, &req), EIPC_OK, "parent recv pre-exec grant req");
  ASSERT_EQ(req.tag, 0xC0DEULL, "pre-exec grant tag");
  ASSERT_EQ(req.badge, 0x77ULL, "pre-exec badged CAP_W");
  int granted = ipc_grant_cap(req.rcvid, ep_a, CAP_W, 0x88ULL);
  ASSERT_EQ(granted >= 0, 1, "parent grant_cap from named ep_a");
  rep.status = granted;
  ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "parent reply grant slot");

  int got_notify = 0, got_msg = 0;
  for(int k = 0; k < 2; k++){
    memset(&req, 0, sizeof(req));
    ASSERT_EQ(ipc_recv(srv_r, &req), EIPC_OK, "parent recv post-exec event");
    if(req.tag == IPC_TAG_NOTIFY){
      ASSERT_EQ(req.notify, 0x5AULL, "post-exec CAP_N bits");
      got_notify = 1;
    } else {
      ASSERT_EQ(req.tag, 0xE7ECULL, "post-exec CAP_W tag");
      ASSERT_EQ(req.badge, 0x77ULL, "post-exec CAP_W badge");
      ASSERT_EQ(req.data[0], (uint64)(((uint32)cli_w << 8) | (uint32)cli_n),
                "post-exec slots preserved");
      got_msg = 1;
    }
  }
  ASSERT_EQ(got_notify && got_msg, 1, "received both post-exec notify and send");

  int st = -1;
  ASSERT_EQ(wait(&st), pid, "wait cap-name child");
  ASSERT_EQ(st, 0, "cap-name fork+execve probe status");

  ASSERT_EQ(ipc_close(cli_n), EIPC_OK, "close cli_n");
  ASSERT_EQ(ipc_close(cli_w), EIPC_OK, "close cli_w");
  ASSERT_EQ(ipc_close(srv_r), EIPC_OK, "close srv_r");
  ASSERT_EQ(ipc_close(ep_a), EIPC_OK, "close ep_a");
  ASSERT_EQ(ipc_close(pad1), EIPC_OK, "close pad1");

  printf("OK\n");
}

static int
run_exec_async_probe(void)
{
  int srv_w = ipc_cap_find("probe.async.w");
  if(srv_w < 0)
    return 10;
  // Post-exec image must have zero stale AsyncCall quota held from pre-exec image:
  // verify we can submit a full NIPC_ASYNC_PER_PROC batch cleanly and reap it.
  int rep_ep = ipc_ep_create();
  if(rep_ep < 0)
    return 11;
  int rep_r = ipc_cap_mint(rep_ep, CAP_R, 0);
  ipc_close(rep_ep);
  if(rep_r < 0)
    return 12;

  struct ipc_request_msg req;
  memset(&req, 0, sizeof(req));
  req.tag = 0x5555ULL;
  for(int i = 0; i < NIPC_ASYNC_PER_PROC; i++){
    req.data[0] = (uint64)i;
    if(ipc_acall(srv_w, rep_r, 0x9000ULL + (uint64)i, &req, 0, 0) != EIPC_OK)
      return 20 + i;
  }
  int got = 0;
  while(got < NIPC_ASYNC_PER_PROC){
    struct ipc_request_msg ev;
    if(ipc_recv(rep_r, &ev) != EIPC_OK)
      return 40;
    if(ev.tag == IPC_TAG_NOTIFY && (ev.notify & IPC_NOTIFY_ASYNC)){
      struct ipc_async_done done[4];
      int n = ipc_areap(rep_r, done, 4);
      if(n < 0)
        return 41;
      for(int k = 0; k < n; k++){
        if(done[k].ipc_ret != EIPC_OK || done[k].reply.status != 77)
          return 42;
      }
      got += n;
    }
  }
  ipc_close(rep_r);
  ipc_close(srv_w);
  return 0;
}

static uchar acall_in_buf[NIPC_ASYNC_PER_PROC][256];
static uchar acall_out_buf[NIPC_ASYNC_PER_PROC][256];
static uchar acall_cow_page[4096] __attribute__((aligned(4096)));

// 16. Test kernel AsyncCall primitive (ipc_acall / ipc_areap):
//   - Concurrent 16x out-of-order replies + bidirectional grants + CAP_R-only reply_ep
//   - Partial ipc_areap() level-triggered re-arm + ipc_grant_cap rejection on async rcvid
//   - Lazy sbrk + concurrent sbrk(+/-) stress with in-flight grant copies
//   - Concurrent fork() + COW same-page write isolation during in-flight IPC_GRANT_W
//   - Caller exec() & kill() drain of queued/in-service/grant-copying async slots (zero leak)
//   - Server crash 1:1 EIPC_DEAD completion for both queued & in-service slots
//   - Permissions, EIPC_TOPO, self-call, quota EIPC_BUSY, and reply_cap close while inflight
static void
test_async_call_primitive(void)
{
  printf("[16/16] testing AsyncCall (ipc_acall/ipc_areap) & grant safety... ");

  // --- Part A: 16 concurrent calls, out-of-order replies, bidirectional grants,
  //             CAP_R-only reply_ep (no CAP_W/N/GRANT_W), partial reap re-arm,
  //             quota EIPC_BUSY, self-call EIPC_BUSY, bad args, ipc_grant_cap reject ---
  int srv_ep = ipc_ep_create();
  ASSERT_EQ(srv_ep >= 0, 1, "acall srv_ep create");
  int srv_w = ipc_cap_mint(srv_ep, CAP_W, 0xA51CULL);
  ASSERT_EQ(srv_w >= 0, 1, "acall srv_w mint");

  struct cap_grant_spec srv_spec[2] = {
    { srv_ep, CAP_R, 0 },
    { srv_ep, CAP_GRANT_W, 0 },
  };
  int child_slots[2];
  int spid = fork_with_caps(srv_spec, 2, child_slots);
  if(spid == 0){
    int rcap = child_slots[0];
    int gwcap = child_slots[1];
    struct ipc_request_msg reqs[NIPC_ASYNC_PER_PROC];
    uchar tmp[256];

    // Receive all NIPC_ASYNC_PER_PROC requests before replying to any (proves non-blocking!)
    for(int i = 0; i < NIPC_ASYNC_PER_PROC; i++){
      ASSERT_EQ(ipc_recv(rcap, &reqs[i]), EIPC_OK, "acall srv recv batch");
      ASSERT_EQ(reqs[i].badge, 0xA51CULL, "acall srv badge");
      ASSERT_EQ(reqs[i].rcvid != 0, 1, "acall srv rcvid non-zero");
      ASSERT_EQ(reqs[i].grant_len[0], 256, "acall grant[0] len");
      ASSERT_EQ(reqs[i].grant_flags[0], IPC_GRANT_R, "acall grant[0] flags");
      ASSERT_EQ(reqs[i].grant_len[1], 256, "acall grant[1] len");
      ASSERT_EQ(reqs[i].grant_flags[1], IPC_GRANT_W, "acall grant[1] flags");
    }

    // ipc_grant_cap MUST reject async rcvid with EIPC_INVAL
    ASSERT_EQ(ipc_grant_cap(reqs[0].rcvid, gwcap, CAP_W, 1), EIPC_INVAL,
              "ipc_grant_cap rejects async rcvid");

    // Reply in reverse order (out-of-order) after bidirectional grant transform
    for(int i = NIPC_ASYNC_PER_PROC - 1; i >= 0; i--){
      int idx = (int)reqs[i].data[0];
      ASSERT_EQ(ipc_grant_read(reqs[i].rcvid, 0, tmp, 0, 256), EIPC_OK,
                "acall srv grant_read");
      for(int b = 0; b < 256; b++)
        tmp[b] ^= (uchar)(0x5A + idx);
      ASSERT_EQ(ipc_grant_write(reqs[i].rcvid, 1, 0, tmp, 256), EIPC_OK,
                "acall srv grant_write");
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = 100 + idx;
      rep.data[0] = reqs[i].data[0] * 3 + 7;
      ASSERT_EQ(ipc_reply(reqs[i].rcvid, &rep), EIPC_OK, "acall srv reply");
    }

    // Next phase: hold 1 in-service request while another queues, then exit without replying!
    struct ipc_request_msg held;
    ASSERT_EQ(ipc_recv(rcap, &held), EIPC_OK, "acall srv recv crash-test #1");
    // Pause briefly so caller finishes queueing the rest before server crashes
    pause(2);
    ipc_close(gwcap);
    ipc_close(rcap);
    exit(0);
  }
  ASSERT_EQ(ipc_close(srv_ep), EIPC_OK, "acall close srv_ep");

  // Create CAP_R-only reply_ep (closing factory immediately so NO CAP_W/N/GRANT_W exists!)
  int rep_ep = ipc_ep_create();
  ASSERT_EQ(rep_ep >= 0, 1, "acall rep_ep create");
  int rep_r = ipc_cap_mint(rep_ep, CAP_R, 0);
  int rep_w = ipc_cap_mint(rep_ep, CAP_W, 0);
  ASSERT_EQ(ipc_close(rep_ep), EIPC_OK, "acall close rep_ep factory");
  ASSERT_EQ(rep_r >= 0 && rep_w >= 0, 1, "acall mint rep_r/rep_w");

  // Permission & validation checks
  struct ipc_request_msg badreq;
  memset(&badreq, 0, sizeof(badreq));
  badreq.tag = 1;
  ASSERT_EQ(ipc_acall(srv_w, rep_w, 1, &badreq, 0, 0), EIPC_PERM,
            "acall non-CAP_R reply_cap rejected");
  ASSERT_EQ(ipc_acall(rep_r, rep_r, 1, &badreq, 0, 0), EIPC_PERM,
            "acall non-CAP_W target_cap rejected");
  ASSERT_EQ(ipc_acall(rep_w, rep_r, 1, &badreq, 0, 0), EIPC_BUSY,
            "acall self-call target==reply rejected");
  ASSERT_EQ(ipc_acall(srv_w, rep_r, 1, 0, 0, 0), EIPC_INVAL,
            "acall NULL req rejected");
  badreq.tag = IPC_TAG_NOTIFY;
  ASSERT_EQ(ipc_acall(srv_w, rep_r, 1, &badreq, 0, 0), EIPC_INVAL,
            "acall IPC_TAG_NOTIFY rejected");
  struct ipc_async_done dummy_done;
  ASSERT_EQ(ipc_areap(rep_w, &dummy_done, 1), EIPC_PERM,
            "areap non-CAP_R rejected");
  ASSERT_EQ(ipc_areap(rep_r, 0, 1), EIPC_INVAL, "areap NULL out rejected");
  ASSERT_EQ(ipc_areap(rep_r, &dummy_done, 0), EIPC_INVAL, "areap max_n<=0 rejected");
  ASSERT_EQ(ipc_areap(rep_r, &dummy_done, 1), 0, "areap empty returns 0");

  // Close rep_w so rep_r truly has ZERO CAP_W / CAP_N / CAP_GRANT_W producers!
  ASSERT_EQ(ipc_close(rep_w), EIPC_OK, "acall close rep_w");

  // Submit full NIPC_ASYNC_PER_PROC batch
  for(int i = 0; i < NIPC_ASYNC_PER_PROC; i++){
    for(int b = 0; b < 256; b++){
      acall_in_buf[i][b] = (uchar)((i * 19 + b) & 0xff);
      acall_out_buf[i][b] = 0;
    }
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 0x100 + (uint64)i;
    req.data[0] = (uint64)i;
    struct ipc_grant gs[2];
    gs[0].va = (uint64)acall_in_buf[i];
    gs[0].len = 256;
    gs[0].flags = IPC_GRANT_R;
    gs[1].va = (uint64)acall_out_buf[i];
    gs[1].len = 256;
    gs[1].flags = IPC_GRANT_W;
    ASSERT_EQ(ipc_acall(srv_w, rep_r, 0x1000ULL + (uint64)i, &req, gs, 2),
              EIPC_OK, "acall submit batch item");
  }

  // Exceeding per-proc quota MUST fail with EIPC_BUSY
  badreq.tag = 0x200;
  ASSERT_EQ(ipc_acall(srv_w, rep_r, 0xDEADULL, &badreq, 0, 0), EIPC_BUSY,
            "acall over NIPC_ASYNC_PER_PROC returns EIPC_BUSY");

  // Reap in small chunks (max_n = 3) to verify level-triggered IPC_NOTIFY_ASYNC re-arm!
  int seen[NIPC_ASYNC_PER_PROC];
  memset(seen, 0, sizeof(seen));
  int reaped_total = 0;
  while(reaped_total < NIPC_ASYNC_PER_PROC){
    struct ipc_request_msg ev;
    memset(&ev, 0, sizeof(ev));
    ASSERT_EQ(ipc_recv(rep_r, &ev), EIPC_OK, "acall recv notify on CAP_R-only ep");
    ASSERT_EQ(ev.tag, IPC_TAG_NOTIFY, "acall event is notify");
    ASSERT_EQ((ev.notify & IPC_NOTIFY_ASYNC) != 0, 1, "acall IPC_NOTIFY_ASYNC set");

    struct ipc_async_done done[3];
    int n = ipc_areap(rep_r, done, 3);
    ASSERT_EQ(n > 0 && n <= 3, 1, "acall partial areap count");
    for(int k = 0; k < n; k++){
      int idx = (int)(done[k].cookie - 0x1000ULL);
      ASSERT_EQ(idx >= 0 && idx < NIPC_ASYNC_PER_PROC, 1, "acall cookie range");
      ASSERT_EQ(seen[idx], 0, "acall no duplicate completion");
      seen[idx] = 1;
      ASSERT_EQ(done[k].ipc_ret, EIPC_OK, "acall ipc_ret OK");
      ASSERT_EQ(done[k].reply.status, 100 + idx, "acall reply status");
      ASSERT_EQ(done[k].reply.data[0], (uint64)(idx * 3 + 7), "acall reply data");
      for(int b = 0; b < 256; b++){
        uchar exp = (uchar)(((idx * 19 + b) & 0xff) ^ (0x5A + idx));
        ASSERT_EQ(acall_out_buf[idx][b], exp, "acall grant writeback byte");
      }
    }
    reaped_total += n;
  }
  ASSERT_EQ(ipc_areap(rep_r, &dummy_done, 1), 0, "acall compq drained");

  // --- Part B: Server crash 1:1 EIPC_DEAD completion (both in-service & queued!) ---
  const int crash_n = 6;
  for(int i = 0; i < crash_n; i++){
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 0x300 + (uint64)i;
    ASSERT_EQ(ipc_acall(srv_w, rep_r, 0x2000ULL + (uint64)i, &req, 0, 0),
              EIPC_OK, "acall submit crash-test item");
  }
  int cseen[6];
  memset(cseen, 0, sizeof(cseen));
  int creaped = 0;
  while(creaped < crash_n){
    struct ipc_request_msg ev;
    ASSERT_EQ(ipc_recv(rep_r, &ev), EIPC_OK, "acall recv crash notify");
    ASSERT_EQ(ev.tag, IPC_TAG_NOTIFY, "acall crash event notify");
    struct ipc_async_done done[6];
    int n = ipc_areap(rep_r, done, 6);
    ASSERT_EQ(n > 0, 1, "acall crash areap > 0");
    for(int k = 0; k < n; k++){
      int idx = (int)(done[k].cookie - 0x2000ULL);
      ASSERT_EQ(idx >= 0 && idx < crash_n, 1, "acall crash cookie range");
      ASSERT_EQ(cseen[idx], 0, "acall crash no dup");
      cseen[idx] = 1;
      ASSERT_EQ(done[k].ipc_ret, EIPC_DEAD, "acall crash 1:1 EIPC_DEAD");
    }
    creaped += n;
  }
  int st = -1;
  ASSERT_EQ(wait(&st), spid, "wait acall server");
  ASSERT_EQ(st, 0, "acall server exit 0");
  ASSERT_EQ(ipc_close(srv_w), EIPC_OK, "close dead srv_w");
  ASSERT_EQ(ipc_close(rep_r), EIPC_OK, "close rep_r");

  // --- Part C: Lazy sbrk + concurrent sbrk(+/-) stress + fork()/COW isolation ---
  int mm_ep = ipc_ep_create();
  ASSERT_EQ(mm_ep >= 0, 1, "mm_ep create");
  int mm_w = ipc_cap_mint(mm_ep, CAP_W, 0);
  struct cap_grant_spec mm_spec[1] = { { mm_ep, CAP_R, 0 } };
  int mm_cslot[1];
  int mm_pid = fork_with_caps(mm_spec, 1, mm_cslot);
  if(mm_pid == 0){
    int rcap = mm_cslot[0];
    static uchar ktmp[4096];
    for(;;){
      struct ipc_request_msg req;
      int rc = ipc_recv(rcap, &req);
      if(rc == EIPC_DEAD)
        break;
      ASSERT_EQ(rc, EIPC_OK, "mm srv recv");
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      if(req.tag == 1){
        // Lazy sbrk cross-page copy stress
        uint32 len = req.grant_len[0];
        if(len > sizeof(ktmp))
          len = sizeof(ktmp);
        memset(ktmp, (int)(0xC0 + (req.data[0] & 0x1f)), len);
        rep.status = ipc_grant_write(req.rcvid, 0, 0, ktmp, len);
      } else if(req.tag == 2){
        // COW test: delay briefly so caller forks & writes same page, then write first half
        pause(2);
        memset(ktmp, 0x7E, 1024);
        rep.status = ipc_grant_write(req.rcvid, 0, 0, ktmp, 1024);
      } else if(req.tag == 3){
        // Busy grant copy loop for kill/exec drain test
        memset(ktmp, 0x42, 4096);
        for(int it = 0; it < 200; it++){
          int grc = ipc_grant_write(req.rcvid, 0, 0, ktmp, 4096);
          if(grc != EIPC_OK)
            break;
        }
        rep.status = 0;
      } else if(req.tag == 0x5555ULL){
        rep.status = 77;
      } else if(req.tag == 0x6666ULL){
        // Reply after short pause (for reply_cap close while inflight test)
        pause(2);
        rep.status = 88;
      }
      (void)ipc_reply(req.rcvid, &rep);
    }
    ipc_close(rcap);
    exit(0);
  }
  ASSERT_EQ(ipc_close(mm_ep), EIPC_OK, "close mm_ep");

  int r2_ep = ipc_ep_create();
  int r2_r = ipc_cap_mint(r2_ep, CAP_R, 0);
  ipc_close(r2_ep);
  ASSERT_EQ(r2_r >= 0, 1, "r2_r mint");

  // C1: Cross-page lazy sbrk buffer + concurrent sbrk(+/-) churn
  char *lazy_base = sbrklazy(3 * 4096);
  ASSERT_EQ(lazy_base != SBRK_ERROR, 1, "sbrklazy 3 pages");
  for(int i = 0; i < 8; i++){
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 1;
    req.data[0] = (uint64)i;
    struct ipc_grant g;
    g.va = (uint64)(lazy_base + 512); // straddles page 0 -> page 1
    g.len = 4096;
    g.flags = IPC_GRANT_W;
    ASSERT_EQ(ipc_acall(mm_w, r2_r, 0x3000ULL + (uint64)i, &req, &g, 1),
              EIPC_OK, "acall lazy sbrk submit");
  }
  // Concurrently churn heap above lazy_base while server is faulting/writing it
  for(int k = 0; k < 16; k++){
    char *extra = sbrk(4096);
    if(extra != SBRK_ERROR){
      extra[0] = (char)k;
      (void)sbrk(-4096);
    }
  }
  int got_lazy = 0;
  while(got_lazy < 8){
    struct ipc_request_msg ev;
    ASSERT_EQ(ipc_recv(r2_r, &ev), EIPC_OK, "acall lazy recv");
    struct ipc_async_done done[8];
    int n = ipc_areap(r2_r, done, 8);
    ASSERT_EQ(n > 0, 1, "acall lazy areap");
    for(int k = 0; k < n; k++){
      ASSERT_EQ(done[k].ipc_ret, EIPC_OK, "acall lazy ipc_ret");
      ASSERT_EQ(done[k].reply.status, EIPC_OK, "acall lazy copy OK");
    }
    got_lazy += n;
  }
  ASSERT_EQ(sbrk(-(3 * 4096)) != SBRK_ERROR, 1, "release lazy sbrk");

  // C2: In-flight IPC_GRANT_W during fork() + same-page COW write
  memset(acall_cow_page, 0x11, sizeof(acall_cow_page));
  {
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 2;
    struct ipc_grant g;
    g.va = (uint64)acall_cow_page;
    g.len = 1024;
    g.flags = IPC_GRANT_W;
    ASSERT_EQ(ipc_acall(mm_w, r2_r, 0x4000ULL, &req, &g, 1), EIPC_OK, "acall cow submit");

    int cpid = fork();
    ASSERT_EQ(cpid >= 0, 1, "acall cow fork");
    if(cpid == 0){
      // Child writes second half of the same page and verifies first half stays 0x11 (COW isolated!)
      acall_cow_page[2048] = 0x33;
      pause(4);
      for(int b = 0; b < 1024; b++){
        if(acall_cow_page[b] != 0x11)
          exit(10);
      }
      if(acall_cow_page[2048] != 0x33)
        exit(11);
      exit(0);
    }
    // Parent also writes second half of the same page concurrently while server writes first half!
    acall_cow_page[2048] = 0x22;

    struct ipc_request_msg ev;
    ASSERT_EQ(ipc_recv(r2_r, &ev), EIPC_OK, "acall cow recv");
    struct ipc_async_done done;
    ASSERT_EQ(ipc_areap(r2_r, &done, 1), 1, "acall cow areap");
    ASSERT_EQ(done.ipc_ret, EIPC_OK, "acall cow ipc_ret");
    ASSERT_EQ(done.reply.status, EIPC_OK, "acall cow reply OK");
    for(int b = 0; b < 1024; b++)
      ASSERT_EQ(acall_cow_page[b], 0x7E, "acall cow parent received server writeback");
    ASSERT_EQ(acall_cow_page[2048], 0x22, "acall cow parent adjacent byte preserved");

    int cst = -1;
    ASSERT_EQ(wait(&cst), cpid, "wait cow child");
    ASSERT_EQ(cst, 0, "cow child unaffected by parent async grant write");
  }

  // C3: Caller killed while async grant copy is active + queued slots -> clean drain, no leak
  {
    int kpid = fork();
    ASSERT_EQ(kpid >= 0, 1, "acall kill-drain fork");
    if(kpid == 0){
      int kr_ep = ipc_ep_create();
      int kr = ipc_cap_mint(kr_ep, CAP_R, 0);
      ipc_close(kr_ep);
      struct ipc_request_msg req;
      memset(&req, 0, sizeof(req));
      req.tag = 3;
      struct ipc_grant g;
      g.va = (uint64)acall_cow_page;
      g.len = 4096;
      g.flags = IPC_GRANT_W;
      for(int i = 0; i < 6; i++)
        (void)ipc_acall(mm_w, kr, 0x5000ULL + (uint64)i, &req, &g, 1);
      pause(100);
      exit(0);
    }
    pause(1);
    ASSERT_EQ(kill(kpid), 0, "kill acall drain child");
    int kst = -1;
    ASSERT_EQ(wait(&kst), kpid, "wait killed acall child");
  }

  // C4: Caller calls exec() with in-service & queued async slots -> clean drain & zero quota leak!
  {
    int epid = fork();
    ASSERT_EQ(epid >= 0, 1, "acall exec-drain fork");
    if(epid == 0){
      ASSERT_EQ(ipc_cap_set_name(mm_w, "probe.async.w"), EIPC_OK, "name probe.async.w");
      int er_ep = ipc_ep_create();
      int er = ipc_cap_mint(er_ep, CAP_R, 0);
      ipc_close(er_ep);
      struct ipc_request_msg req;
      memset(&req, 0, sizeof(req));
      req.tag = 3;
      struct ipc_grant g;
      g.va = (uint64)acall_cow_page;
      g.len = 4096;
      g.flags = IPC_GRANT_W;
      for(int i = 0; i < 6; i++)
        ASSERT_EQ(ipc_acall(mm_w, er, 0x6000ULL + (uint64)i, &req, &g, 1), EIPC_OK,
                  "pre-exec acall submit");
      char *pargv[] = { "ipctest", "--exec-async-probe", 0 };
      exec("ipctest", pargv);
      exec("/ipctest", pargv);
      exit(99);
    }
    int est = -1;
    ASSERT_EQ(wait(&est), epid, "wait exec-async child");
    ASSERT_EQ(est, 0, "exec-async child drained cleanly with zero quota leak");
  }

  // C5: Close reply_cap while async calls are in flight -> slots cleanly reclaimed on reply!
  {
    int tmp_ep = ipc_ep_create();
    int tmp_r = ipc_cap_mint(tmp_ep, CAP_R, 0);
    ipc_close(tmp_ep);
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 0x6666ULL;
    for(int i = 0; i < 4; i++)
      ASSERT_EQ(ipc_acall(mm_w, tmp_r, 0x7000ULL + (uint64)i, &req, 0, 0),
                EIPC_OK, "acall before reply_cap close");
    ASSERT_EQ(ipc_close(tmp_r), EIPC_OK, "close reply_cap while inflight");
    // Closing reply_cap must immediately cancel & reclaim all bound AsyncCall slots
    // so full NIPC_ASYNC_PER_PROC quota is available right away without waiting!
    req.tag = 0x5555ULL;
    for(int i = 0; i < NIPC_ASYNC_PER_PROC; i++)
      ASSERT_EQ(ipc_acall(mm_w, r2_r, 0x8000ULL + (uint64)i, &req, 0, 0),
                EIPC_OK, "full quota after reply_cap close");
    int got = 0;
    while(got < NIPC_ASYNC_PER_PROC){
      struct ipc_request_msg ev;
      ASSERT_EQ(ipc_recv(r2_r, &ev), EIPC_OK, "reap full quota notify");
      struct ipc_async_done done[8];
      int n = ipc_areap(r2_r, done, 8);
      ASSERT_EQ(n > 0, 1, "reap full quota count");
      got += n;
    }
  }

  ASSERT_EQ(ipc_close(r2_r), EIPC_OK, "close r2_r");
  ASSERT_EQ(ipc_close(mm_w), EIPC_OK, "close mm_w");
  int mst = -1;
  ASSERT_EQ(wait(&mst), mm_pid, "wait mm srv");
  ASSERT_EQ(mst, 0, "mm srv exit 0");

  // --- Part D: Topology tier EIPC_TOPO enforcement on ipc_acall ---
  int t_ep = ipc_ep_create();
  int t_w = ipc_cap_mint(t_ep, CAP_W, 0);
  struct cap_grant_spec t_spec[1] = { { t_ep, CAP_R, 0 } };
  int t_cslot[1];
  int t_srv = fork_with_caps_tiered(t_spec, 1, t_cslot, 20);
  if(t_srv == 0){
    struct ipc_request_msg req;
    while(ipc_recv(t_cslot[0], &req) == EIPC_OK){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = 0;
      (void)ipc_reply(req.rcvid, &rep);
    }
    ipc_close(t_cslot[0]);
    exit(0);
  }
  ipc_close(t_ep);

  int t_cli = fork();
  ASSERT_EQ(t_cli >= 0, 1, "acall topo child fork");
  if(t_cli == 0){
    if(proc_set_tier(0, 20) != 0) // same tier as target (20 >= 20 -> EIPC_TOPO!)
      exit(1);
    int cr_ep = ipc_ep_create();
    int cr = ipc_cap_mint(cr_ep, CAP_R, 0);
    ipc_close(cr_ep);
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = 1;
    if(ipc_acall(t_w, cr, 1, &req, 0, 0) != EIPC_TOPO)
      exit(2);
    ipc_close(cr);
    ipc_close(t_w);
    exit(0);
  }
  int tst = -1;
  ASSERT_EQ(wait(&tst), t_cli, "wait topo acall child");
  ASSERT_EQ(tst, 0, "same-tier ipc_acall rejected with EIPC_TOPO");

  ipc_close(t_w);
  ASSERT_EQ(wait(&tst), t_srv, "wait topo acall srv");
  ASSERT_EQ(tst, 0, "topo acall srv exit 0");

  printf("OK\n");
}

int
main(int argc, char *argv[])
{
  if(argc >= 2 && strcmp(argv[1], "--exec-cap-probe") == 0)
    exit(run_exec_cap_probe());
  if(argc >= 2 && strcmp(argv[1], "--exec-async-probe") == 0)
    exit(run_exec_async_probe());

  printf("=== xv6 Microkernel IPC Test Suite ===\n");
  test_cap_permissions_and_badge();
  test_sync_send_recv_eof();
  test_concurrent_rpc();
  test_chained_three_tier_rpc();
  test_kill_and_crash_recovery();
  test_async_notifications();
  test_deferred_multi_reply_and_aba();
  test_irq_routing_and_bench();
  test_call_grant_multi_slot_and_fs_pipeline();
  test_ipc_grant_safety_cow_lazy_and_kill();
  test_cap_grant_rw_supervisor_isolation();
  test_ipc_grant_cap_zero_temp_cap_r();
  test_aud02_restart_epoch_aba();
  test_ipc_topology_tier_truncation();
  test_cap_name_table_and_inheritance();
  test_audit_p1_regressions();
  test_async_call_primitive();
  printf("=== ALL IPC TESTS PASSED! ===\n");
  exit(0);
}

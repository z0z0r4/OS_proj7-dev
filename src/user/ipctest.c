#include "kernel/types.h"
#include "kernel/memlayout.h"
#include "kernel/ipc.h"
#include "kernel/irq.h"
#include "user/user.h"

#define ASSERT_EQ(actual, expected, msg) do { \
  long _a = (long)(actual); \
  long _e = (long)(expected); \
  if(_a != _e) { \
    printf("FAIL [%s:%d] %s: got %ld, expected %ld\n", __FILE__, __LINE__, msg, _a, _e); \
    exit(1); \
  } \
} while(0)

// 1. Test capability rights enforcement and unforgeable badge stamping
static void
test_cap_permissions_and_badge(void)
{
  printf("[1/13] testing capability rights & unforgeable badges... ");

  int master = ipc_ep_create();
  if(master < 0){
    printf("FAIL: ipc_ep_create returned %d\n", master);
    exit(1);
  }

  // Mint send-only capability with badge 0xCAFE1234
  int send_only = ipc_cap_mint(master, CAP_W, 0xCAFE1234ULL);
  if(send_only < 0){
    printf("FAIL: ipc_cap_mint failed %d\n", send_only);
    exit(1);
  }

  struct ipc_request_msg m;
  memset(&m, 0, sizeof(m));

  // send_only lacks CAP_R and CAP_GRANT_R / CAP_GRANT_W
  ASSERT_EQ(ipc_recv(send_only, &m), EIPC_PERM, "recv on CAP_W-only cap");
  ASSERT_EQ(ipc_cap_mint(send_only, CAP_W, 1), EIPC_PERM, "mint without CAP_GRANT_W");

  // Mint recv+grant_r capability, verify it cannot escalate to CAP_W or CAP_GRANT_W
  int rg_cap = ipc_cap_mint(master, CAP_R | CAP_GRANT_R, 0);
  ASSERT_EQ(ipc_cap_mint(rg_cap, CAP_W, 0), EIPC_PERM, "privilege escalation blocked");
  ASSERT_EQ(ipc_cap_mint(rg_cap, CAP_GRANT_W, 0), EIPC_PERM, "grant_w escalation blocked");
  ASSERT_EQ(ipc_close(rg_cap), EIPC_OK, "close rg_cap");

  int pid = fork();
  if(pid == 0){
    ipc_close(master);
    struct ipc_request_msg req;
    memset(&req, 0, sizeof(req));
    req.tag = IPC_TAG_NOTIFY;
    ASSERT_EQ(ipc_send(send_only, &req), EIPC_INVAL, "spoofed IPC_TAG_NOTIFY rejected");

    req.tag = 42;
    req.badge = 0xDEADBEEFULL; // Attempt to forge badge!
    req.notify = 0xFEEDFACEULL; // Attempt to forge notify bits!
    req.data[0] = 999;
    ASSERT_EQ(ipc_send(send_only, &req), EIPC_OK, "child ipc_send");
    ipc_close(send_only);
    exit(0);
  }

  ipc_close(send_only);
  ASSERT_EQ(ipc_recv(master, &m), EIPC_OK, "parent ipc_recv");
  ASSERT_EQ(m.tag, 42, "received tag");
  ASSERT_EQ(m.badge, 0xCAFE1234ULL, "kernel overwrote forged badge");
  ASSERT_EQ(m.notify, 0, "kernel cleared forged notify field");
  ASSERT_EQ(m.data[0], 999, "received payload");

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "child exit status");
  ASSERT_EQ(ipc_close(master), EIPC_OK, "close master");
  printf("OK\n");
}

// 2. Test synchronous rendezvous (both slow/fast paths) & sender EOF
static void
test_sync_send_recv_eof(void)
{
  printf("[2/13] testing sync send/recv & no-sender EOF... ");

  int master = ipc_ep_create();
  int recv_only = ipc_cap_mint(master, CAP_R, 0);
  int send_only = ipc_cap_mint(master, CAP_W, 0x77);
  ipc_close(master); // Drop master so send_refs == 1 (send_only), recv_refs == 1 (recv_only)

  int pid = fork();
  if(pid == 0){
    ipc_close(recv_only);
    struct ipc_request_msg msg;
    memset(&msg, 0, sizeof(msg));

    // Message 1: receiver likely already waiting (fast path)
    pause(2);
    msg.tag = 1;
    msg.data[0] = 0xAAAA;
    ASSERT_EQ(ipc_send(send_only, &msg), EIPC_OK, "send 1");

    // Message 2: sender sends immediately (slow path)
    msg.tag = 2;
    msg.data[0] = 0xBBBB;
    ASSERT_EQ(ipc_send(send_only, &msg), EIPC_OK, "send 2");

    // Closing last CAP_W should trigger EIPC_DEAD (EOF) on receiver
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

  // Next recv must observe EIPC_DEAD once child closes last CAP_W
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
  printf("[3/13] testing 4-client concurrent RPC (ipc_call + ipc_reply_recv)... ");

  const int NCLIENTS = 4;
  const int NITER = 150;
  const uint64 OP_ADD_MUL = 10;
  const uint64 OP_STOP = 99;

  int srv_ep = ipc_ep_create();
  int srv_recv = ipc_cap_mint(srv_ep, CAP_R, 0);

  // Fork server process
  int srv_pid = fork();
  if(srv_pid == 0){
    ipc_close(srv_ep);
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    uint64 prev_rcvid = 0;
    for(;;){
      int rc = ipc_reply_recv(srv_recv, prev_rcvid, prev_rcvid ? &rep : 0, &req);
      if(rc < 0){
        printf("server reply_recv error: %d\n", rc);
        exit(1);
      }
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
  ipc_close(srv_recv);

  // Fork 4 concurrent clients, each stamped with its own unforgeable badge
  for(int c = 0; c < NCLIENTS; c++){
    uint64 badge = 100 + c;
    int cli_cap = ipc_cap_mint(srv_ep, CAP_W, badge);
    int pid = fork();
    if(pid == 0){
      ipc_close(srv_ep);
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

  // Send shutdown RPC to server
  int admin_cap = ipc_cap_mint(srv_ep, CAP_W, 1);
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
  printf("[4/13] testing 3-tier chained RPC (App -> FS -> Disk)... ");

  int fs_ep = ipc_ep_create();
  int disk_ep = ipc_ep_create();

  int fs_client_cap = ipc_cap_mint(fs_ep, CAP_W, 0x2001);
  int disk_client_cap = ipc_cap_mint(disk_ep, CAP_W, 0x3001);

  // Tier 3: Disk Driver Server
  int disk_pid = fork();
  if(disk_pid == 0){
    ipc_close(fs_ep);
    ipc_close(fs_client_cap);
    ipc_close(disk_client_cap);

    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    ASSERT_EQ(ipc_recv(disk_ep, &req), EIPC_OK, "disk recv");
    ASSERT_EQ(req.badge, 0x3001, "disk verified FS badge");
    ASSERT_EQ(req.tag, 0xD15C, "disk read opcode");

    memset(&rep, 0, sizeof(rep));
    rep.status = EIPC_OK;
    rep.data[0] = req.data[0] * 4096 + 0xABCD; // Simulated block data
    ASSERT_EQ(ipc_reply(0, &rep), EIPC_INVAL, "zero rcvid rejected");
    ASSERT_EQ(ipc_reply(req.rcvid, 0), EIPC_INVAL, "null reply rejected");
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "disk reply");
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_DEAD, "duplicate reply with spent rcvid");
    ipc_close(disk_ep);
    exit(0);
  }

  // Tier 2: FS Server (receives call from App, makes nested ipc_call to Disk, replies to App)
  int fs_pid = fork();
  if(fs_pid == 0){
    ipc_close(fs_client_cap);
    ipc_close(disk_ep);

    struct ipc_request_msg app_req, disk_req;
    struct ipc_reply_msg disk_resp, app_rep;
    ASSERT_EQ(ipc_recv(fs_ep, &app_req), EIPC_OK, "fs recv from app");
    ASSERT_EQ(app_req.badge, 0x2001, "fs verified App badge");

    // While App is still waiting in BLOCKED_REPLY on FS, FS calls Disk Driver!
    memset(&disk_req, 0, sizeof(disk_req));
    disk_req.tag = 0xD15C;
    disk_req.data[0] = app_req.data[0] + 10; // Translate inode -> blockno
    ASSERT_EQ(ipc_call(disk_client_cap, &disk_req, &disk_resp), EIPC_OK, "fs -> disk call");
    ASSERT_EQ(disk_resp.status, EIPC_OK, "disk reply status");

    memset(&app_rep, 0, sizeof(app_rep));
    app_rep.status = EIPC_OK;
    app_rep.data[0] = disk_resp.data[0] + 1;
    ASSERT_EQ(ipc_reply(app_req.rcvid, &app_rep), EIPC_OK, "fs -> app reply");

    ipc_close(disk_client_cap);
    ipc_close(fs_ep);
    exit(0);
  }

  // Tier 1: User Application
  ipc_close(fs_ep);
  ipc_close(disk_ep);
  ipc_close(disk_client_cap);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 1;
  req.data[0] = 5; // Inode 5 -> block 15 -> 15*4096 + 0xABCD + 1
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
  printf("[5/13] testing kill() queue unlink & server crash recovery... ");

  // Part A: Kill a client blocked in BLOCKED_SEND, verify endpoint stays healthy
  int ep = ipc_ep_create();
  int send_cap = ipc_cap_mint(ep, CAP_W, 0x88);

  int victim = fork();
  if(victim == 0){
    ipc_close(ep);
    struct ipc_request_msg m;
    memset(&m, 0, sizeof(m));
    m.tag = 0xBAD;
    ipc_send(send_cap, &m); // Will block in BLOCKED_SEND
    exit(0);
  }

  pause(2); // Let victim enter BLOCKED_SEND on ep->sendq
  ASSERT_EQ(kill(victim), 0, "kill blocked sender");
  int st = 0;
  wait(&st);

  // Now send a valid message from another child and verify queue wasn't corrupted
  int healthy = fork();
  if(healthy == 0){
    ipc_close(ep);
    struct ipc_request_msg m;
    memset(&m, 0, sizeof(m));
    m.tag = 0x600D;
    ASSERT_EQ(ipc_send(send_cap, &m), EIPC_OK, "healthy send after kill");
    ipc_close(send_cap);
    exit(0);
  }
  ipc_close(send_cap);

  struct ipc_request_msg rmsg;
  ASSERT_EQ(ipc_recv(ep, &rmsg), EIPC_OK, "recv after victim killed");
  ASSERT_EQ(rmsg.tag, 0x600D, "received healthy message");
  wait(&st);
  ASSERT_EQ(st, 0, "healthy sender exit");
  ipc_close(ep);

  // Part B: Server crashes mid-RPC while client is in BLOCKED_REPLY
  int crash_ep = ipc_ep_create();
  int crash_cli = ipc_cap_mint(crash_ep, CAP_W, 0x99);

  int crashing_srv = fork();
  if(crashing_srv == 0){
    ipc_close(crash_cli);
    struct ipc_request_msg req;
    ASSERT_EQ(ipc_recv(crash_ep, &req), EIPC_OK, "crashing server recv");
    // Crash immediately WITHOUT replying!
    exit(1);
  }
  ipc_close(crash_ep);

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  req.tag = 123;
  // Client must wake up with EIPC_DEAD instead of hanging forever!
  ASSERT_EQ(ipc_call(crash_cli, &req, &resp), EIPC_DEAD, "client detects dead server");
  ipc_close(crash_cli);
  wait(&st);
  printf("OK\n");
}

// 6. Test asynchronous notifications (coalescing & wakeup)
static void
test_async_notifications(void)
{
  printf("[6/13] testing async notifications (coalescing & wakeup)... ");

  int ep = ipc_ep_create();
  int notify_cap = ipc_cap_mint(ep, CAP_N, 0);
  int write_only = ipc_cap_mint(ep, CAP_W, 0);

  // Strict orthogonality: CAP_N cannot send/call/recv; CAP_W cannot notify.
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

  // Coalesce multiple non-blocking notifications before recv
  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 0)), EIPC_OK, "notify bit 0");
  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 3)), EIPC_OK, "notify bit 3");
  ASSERT_EQ(ipc_notify(notify_cap, (1ULL << 7)), EIPC_OK, "notify bit 7");

  struct ipc_request_msg msg;
  ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "recv coalesced notify");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "tag is IPC_TAG_NOTIFY");
  ASSERT_EQ(msg.badge, 0, "badge is zero on notify");
  ASSERT_EQ(msg.notify, (1ULL << 0) | (1ULL << 3) | (1ULL << 7), "merged bitmask");

  // Test waking up a sleeping receiver via ipc_notify
  int pid = fork();
  if(pid == 0){
    ipc_close(ep);
    pause(2);
    ASSERT_EQ(ipc_notify(notify_cap, 0xF00DULL), EIPC_OK, "child notify wakeup");
    ipc_close(notify_cap);
    exit(0);
  }
  ipc_close(notify_cap);

  ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "woken by child notify");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "wakeup notify tag");
  ASSERT_EQ(msg.badge, 0, "wakeup notify badge is zero");
  ASSERT_EQ(msg.notify, 0xF00DULL, "wakeup notify bits");
  ipc_close(ep);

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "notify child exit");
  printf("OK\n");
}

// 7. Test multi-caller deferred replies (out-of-order, ABA safety, 18-caller fan-in & notify priority)
static void
test_deferred_multi_reply_and_aba(void)
{
  printf("[7/13] testing multi-caller rcvid (out-of-order, ABA & 18-caller fan-in)... ");

  // Part A: Receive 3 concurrent ipc_calls WITHOUT replying, then reply in reverse order
  int ep = ipc_ep_create();
  for(int i = 0; i < 3; i++){
    int ccap = ipc_cap_mint(ep, CAP_W, 0x500 + i);
    if(fork() == 0){
      ipc_close(ep);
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
  for(int i = 0; i < 3; i++){
    ASSERT_EQ(ipc_recv(ep, &reqs[i]), EIPC_OK, "recv without replying previous");
  }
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
    ipc_close(ep);
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    req.tag = 1;
    ipc_call(ccap, &req, &resp);
    exit(0);
  }

  struct ipc_request_msg vreq;
  ASSERT_EQ(ipc_recv(ep, &vreq), EIPC_OK, "recv victim call");
  uint64 stale_rcvid = vreq.rcvid;

  // Kill victim while it is in BLOCKED_REPLY (frees slot 0 on server)
  ASSERT_EQ(kill(victim), 0, "kill BLOCKED_REPLY victim");
  wait(0);

  // Spawn replacement client that reuses slot 0 with a higher generation
  int newcomer = fork();
  if(newcomer == 0){
    ipc_close(ep);
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    req.tag = 2;
    req.data[0] = 0xCAFE;
    ASSERT_EQ(ipc_call(ccap, &req, &resp), EIPC_OK, "newcomer ipc_call");
    ASSERT_EQ(resp.status, EIPC_OK, "newcomer reply status");
    ASSERT_EQ(resp.data[0], 0xCAFE + 1, "newcomer got its own reply, not stale reply");
    ipc_close(ccap);
    exit(0);
  }
  ipc_close(ccap);

  struct ipc_request_msg nreq;
  ASSERT_EQ(ipc_recv(ep, &nreq), EIPC_OK, "recv newcomer call");
  // Stale rcvid must fail with EIPC_DEAD and MUST NOT wake newcomer!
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

  // Part C: 18 concurrent deferred callers + Priority-1 async notify ahead of sendq
  const int NCONC = 18;
  for(int i = 0; i < NCONC; i++){
    int wcap = ipc_cap_mint(ep, CAP_W, 0x800 + i);
    if(fork() == 0){
      ipc_close(ep);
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

  // Let all 18 clients queue in sendq, then post an async notify before server receives
  pause(3);
  ASSERT_EQ(ipc_notify(ep, 0x42), EIPC_OK, "post notify while sendq populated");

  int srv_pid = fork();
  if(srv_pid == 0){
    uint64 rcvids[18];
    uint64 vals[18];
    struct ipc_request_msg m;
    struct ipc_reply_msg r;

    // Priority 1: pending async notification preempts queued sendq callers
    ASSERT_EQ(ipc_recv(ep, &m), EIPC_OK, "recv notify ahead of sendq");
    ASSERT_EQ(m.tag, IPC_TAG_NOTIFY, "received notify first");
    ASSERT_EQ(m.notify, 0x42, "notify bitmask preserved");
    ASSERT_EQ(m.rcvid, 0, "notify rcvid is 0");

    // Accept all 18 callers into BLOCKED_REPLY simultaneously without replying first
    for(int i = 0; i < NCONC; i++){
      ASSERT_EQ(ipc_recv(ep, &m), EIPC_OK, "accept concurrent caller");
      rcvids[i] = m.rcvid;
      vals[i] = m.data[0];
    }

    // Reply to all 18 pending callers
    for(int i = 0; i < NCONC; i++){
      memset(&r, 0, sizeof(r));
      r.status = EIPC_OK;
      r.data[0] = vals[i] + 1000;
      ASSERT_EQ(ipc_reply(rcvids[i], &r), EIPC_OK, "reply concurrent caller");
    }
    ipc_close(ep);
    exit(0);
  }
  ipc_close(ep);

  for(int i = 0; i < NCONC + 1; i++){
    wait(&st);
    ASSERT_EQ(st, 0, "concurrent fan-in child exit");
  }
  printf("OK\n");
}

// 8. Test orthogonal IRQ routing (bind/enable/ack/disable/unbind) & benchmark
static void
test_irq_routing_and_bench(void)
{
  printf("[8/13] testing IRQ bind/enable/ack/disable/unbind & RPC benchmark... ");

  int ep = ipc_ep_create();
  const uint64 TIMER_BIT = (1ULL << 16);
  const uint64 PROBE_BIT = (1ULL << 1);

  // 1. Bind starts disabled: ack before enable is rejected, and no ticks arrive
  ASSERT_EQ(irq_bind(IRQ_TIMER, ep, TIMER_BIT), EIPC_OK, "bind timer IRQ");
  ASSERT_EQ(irq_bind(IRQ_TIMER, ep, TIMER_BIT), EIPC_BUSY, "double bind rejected");
  ASSERT_EQ(irq_ack(IRQ_TIMER, ep), EIPC_INVAL, "ack while disabled rejected");

  pause(2);
  ASSERT_EQ(ipc_notify(ep, PROBE_BIT), EIPC_OK, "probe notify before enable");
  struct ipc_request_msg msg;
  ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "recv probe before enable");
  ASSERT_EQ(msg.badge, 0, "badge zero on probe notify");
  ASSERT_EQ(msg.notify, PROBE_BIT, "no timer IRQ delivered before irq_enable");

  // 2. Enable IRQ and receive + ack 3 real hardware timer interrupts
  ASSERT_EQ(irq_enable(IRQ_TIMER, ep), EIPC_OK, "enable timer IRQ");
  for(int i = 0; i < 3; i++){
    ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "recv timer IRQ notification");
    ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "ISR notification tag");
    ASSERT_EQ(msg.badge, 0, "ISR notification badge zero");
    ASSERT_EQ(msg.notify, TIMER_BIT, "ISR notification bit");
    ASSERT_EQ(irq_ack(IRQ_TIMER, ep), EIPC_OK, "ack timer IRQ");
  }

  // 3. Disable IRQ: drain any in-flight tick, then verify no new ticks arrive
  ASSERT_EQ(irq_disable(IRQ_TIMER, ep), EIPC_OK, "disable timer IRQ");
  ASSERT_EQ(ipc_notify(ep, PROBE_BIT), EIPC_OK, "drain notify after disable");
  ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "recv drain after disable");
  pause(2);
  ASSERT_EQ(ipc_notify(ep, PROBE_BIT), EIPC_OK, "probe notify while disabled");
  ASSERT_EQ(ipc_recv(ep, &msg), EIPC_OK, "recv probe while disabled");
  ASSERT_EQ(msg.notify, PROBE_BIT, "no timer IRQ delivered after irq_disable");

  // 4. Invalid cap (-1) and unauthorized endpoint checks
  ASSERT_EQ(irq_bind(IRQ_TIMER, -1, TIMER_BIT), EIPC_INVAL, "bind with -1 rejected");
  int other_ep = ipc_ep_create();
  ASSERT_EQ(irq_enable(IRQ_TIMER, other_ep), EIPC_PERM, "enable with wrong ep rejected");
  ASSERT_EQ(irq_disable(IRQ_TIMER, other_ep), EIPC_PERM, "disable with wrong ep rejected");
  ASSERT_EQ(irq_ack(IRQ_TIMER, other_ep), EIPC_PERM, "ack with wrong ep rejected");
  ASSERT_EQ(irq_unbind(IRQ_TIMER, other_ep), EIPC_PERM, "unbind with wrong ep rejected");
  // Kernel-owned UART0_IRQ cannot be hijacked
  ASSERT_EQ(irq_bind(UART0_IRQ, other_ep, 1), EIPC_BUSY, "kernel-owned IRQ protected");
  ipc_close(other_ep);

  // 5. Default-deny ungranted hardware IRQs and test auto-cleanup on close
  ASSERT_EQ(irq_unbind(IRQ_TIMER, ep), EIPC_OK, "unbind timer IRQ");
  ASSERT_EQ(irq_bind(15, ep, (1ULL << 15)), EIPC_PERM, "ungranted hw IRQ 15 denied");
  ASSERT_EQ(irq_bind(IRQ_TIMER, ep, TIMER_BIT), EIPC_OK, "re-bind timer IRQ for close test");
  ASSERT_EQ(irq_enable(IRQ_TIMER, ep), EIPC_OK, "enable timer IRQ for close test");
  ASSERT_EQ(ipc_close(ep), EIPC_OK, "close ep auto-disables & unbinds timer IRQ");

  // Re-binding IRQ_TIMER on a fresh endpoint must succeed if auto-unbind worked
  int ep2 = ipc_ep_create();
  ASSERT_EQ(irq_bind(IRQ_TIMER, ep2, TIMER_BIT), EIPC_OK, "re-bind timer IRQ after close");
  ASSERT_EQ(irq_unbind(IRQ_TIMER, ep2), EIPC_OK, "unbind timer IRQ");
  ipc_close(ep2);
  printf("OK\n");

  // Quick round-trip benchmark: 2000 RPCs vs 2000 pipe ping-pongs
  const int BENCH_N = 2000;
  int bench_ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(bench_ep, CAP_W, 1);
  int srv_pid = fork();
  if(srv_pid == 0){
    ipc_close(cli_cap);
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    memset(&rep, 0, sizeof(rep));
    uint64 prev_rcvid = 0;
    for(int i = 0; i < BENCH_N; i++){
      ipc_reply_recv(bench_ep, prev_rcvid, prev_rcvid ? &rep : 0, &req);
      rep.status = EIPC_OK;
      rep.data[0] = req.data[0] + 1;
      prev_rcvid = req.rcvid;
    }
    ipc_reply(prev_rcvid, &rep);
    ipc_close(bench_ep);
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
  printf("[9/13] testing ipc_call_grant multi-slot grants & nested FS read pipeline... ");

  const uint LEN = 8192 + 373; // Spans 3 pages at unaligned offsets
  int ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(ep, CAP_W, 0xABCD);

  int srv_pid = fork();
  if(srv_pid == 0){
    ipc_close(cli_cap);
    struct ipc_request_msg req;
    struct ipc_reply_msg rep;
    ASSERT_EQ(ipc_recv(ep, &req), EIPC_OK, "multi-grant srv recv");
    ASSERT_EQ(req.badge, 0xABCD, "multi-grant badge");
    ASSERT_EQ(req.grant_len[0], LEN, "slot 0 len");
    ASSERT_EQ(req.grant_flags[0], IPC_GRANT_R, "slot 0 flags");
    ASSERT_EQ(req.grant_len[1], 0, "slot 1 sparse len");
    ASSERT_EQ(req.grant_flags[1], IPC_GRANT_NONE, "slot 1 sparse flags");
    ASSERT_EQ(req.grant_len[2], LEN, "slot 2 len");
    ASSERT_EQ(req.grant_flags[2], IPC_GRANT_W, "slot 2 flags");
    ASSERT_EQ(req.grant_len[3], 64, "slot 3 len");
    ASSERT_EQ(req.grant_flags[3], IPC_GRANT_R | IPC_GRANT_W, "slot 3 RW flags");

    // Stream from caller grant[0] -> transform -> caller grant[2] in 1000-byte chunks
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

    // Read-modify-write slot 3 in place
    uchar rw[64];
    ASSERT_EQ(ipc_grant_read(req.rcvid, 3, rw, 0, 64), EIPC_OK, "read slot 3");
    for(int i = 0; i < 64; i++)
      rw[i] = (uchar)(rw[i] + 3);
    ASSERT_EQ(ipc_grant_write(req.rcvid, 3, 0, rw, 64), EIPC_OK, "write slot 3");

    memset(&rep, 0, sizeof(rep));
    rep.status = (int)LEN;
    rep.data[0] = checksum; // Inline scalar uint64 output
    ASSERT_EQ(ipc_reply(req.rcvid, &rep), EIPC_OK, "multi-grant reply");
    ipc_close(ep);
    exit(0);
  }
  ipc_close(ep);

  char *raw_in = sbrk(LEN + 128);
  char *raw_out = sbrk(LEN + 128);
  uchar *in_buf = (uchar *)(raw_in + 37);   // Unaligned start
  uchar *out_buf = (uchar *)(raw_out + 91); // Distinct unaligned start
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
  int ext2_cli = ipc_cap_mint(ext2_ep, CAP_W, 2);

  if(fork() == 0){
    // ext2d: holds a 5000-byte file; serves reads up to EOF
    ipc_close(vfs_ep); ipc_close(vfs_cli); ipc_close(ext2_cli);
    const uint FILE_SZ = 5000;
    uchar *disk_blk = (uchar *)sbrk(4096);
    for(;;){
      struct ipc_request_msg ereq;
      struct ipc_reply_msg erep;
      if(ipc_recv(ext2_ep, &ereq) != EIPC_OK)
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
    ipc_close(ext2_ep);
    exit(0);
  }

  if(fork() == 0){
    // vfsd: owns f_off, stages 4KB chunks from ext2d, writes caller grant, updates f_off
    ipc_close(vfs_cli); ipc_close(ext2_ep);
    uint64 f_off = 0;
    uchar *stage = (uchar *)sbrk(4096);
    struct ipc_request_msg vreq, ereq;
    struct ipc_reply_msg vrep, eresp;

    ASSERT_EQ(ipc_recv(vfs_ep, &vreq), EIPC_OK, "vfsd recv read");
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
        break; // Short read at EOF!
    }
    memset(&vrep, 0, sizeof(vrep));
    vrep.status = (int)done;
    vrep.data[0] = f_off; // Expose updated f_off so test verifies post-processing
    ASSERT_EQ(ipc_reply(vreq.rcvid, &vrep), EIPC_OK, "vfsd reply app");

    memset(&ereq, 0, sizeof(ereq));
    ereq.tag = 99;
    ipc_call(ext2_cli, &ereq, &eresp);
    ipc_close(ext2_cli);
    ipc_close(vfs_ep);
    exit(0);
  }

  ipc_close(vfs_ep); ipc_close(ext2_ep); ipc_close(ext2_cli);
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
  printf("[10/13] testing ipc_grant guards, lazy sbrk, COW split & kill race... ");

  int ep = ipc_ep_create();
  int cli_cap = ipc_cap_mint(ep, CAP_W, 1);

  int srv = fork();
  if(srv == 0){
    ipc_close(cli_cap);
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    uchar tmp[64];
    memset(tmp, 0x77, sizeof(tmp));

    // Case 1: Plain ipc_call attempting to forge grant_len/grant_flags
    ASSERT_EQ(ipc_recv(ep, &m), EIPC_OK, "case1 recv");
    ASSERT_EQ(m.grant_len[0], 0, "forged grant_len wiped by kernel");
    ASSERT_EQ(m.grant_flags[0], 0, "forged grant_flags wiped by kernel");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, tmp, 8), EIPC_PERM, "ungranted slot rejected");
    memset(&r, 0, sizeof(r));
    ipc_reply(m.rcvid, &r);

    // Case 2: Direction permission, bounds overflow, and read-only .text target
    ASSERT_EQ(ipc_recv(ep, &m), EIPC_OK, "case2 recv");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, tmp, 8), EIPC_PERM, "write to R-only slot rejected");
    ASSERT_EQ(ipc_grant_read(m.rcvid, 1, tmp, 0, 8), EIPC_PERM, "read from W-only slot rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 29, tmp, 4), EIPC_INVAL, "past-end write rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, ~0ULL, tmp, 1), EIPC_INVAL, "u64 overflow offset rejected");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 32, tmp, 0), EIPC_OK, "zero-len at boundary allowed");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 2, 0, tmp, 16), EIPC_INVAL, "write over read-only .text rejected");
    ipc_reply(m.rcvid, &r);

    // Case 3: Lazy sbrk & COW shared page target
    ASSERT_EQ(ipc_recv(ep, &m), EIPC_OK, "case3 recv");
    uchar *pat = (uchar *)sbrk(4096);
    memset(pat, 0xA5, 4096);
    ASSERT_EQ(ipc_grant_write(m.rcvid, 0, 0, pat, 4096), EIPC_OK, "write into lazy sbrk page");
    ASSERT_EQ(ipc_grant_write(m.rcvid, 1, 0, pat, 4096), EIPC_OK, "write into COW shared page");
    ipc_reply(m.rcvid, &r);

    ipc_close(ep);
    exit(0);
  }
  ipc_close(ep);

  // Client Case 1: forge grant_len / grant_flags on ipc_call, and reject invalid ngrants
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

  // Client Case 2: R-only slot 0, W-only slot 1, read-only .text slot 2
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

  // Client Case 3: fork child passes unmapped sbrklazy page + COW page inherited from parent
  memset(cow_shared_page, 0x3C, sizeof(cow_shared_page));
  int cpid = fork();
  if(cpid == 0){
    char *lazy = sbrklazy(4096); // Unmapped in child pagetable!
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

  // Case 4: Concurrent kill() race while server is actively copying 64 KiB into client
  int race_ep = ipc_ep_create();
  int race_cli = ipc_cap_mint(race_ep, CAP_W, 9);
  int race_srv = fork();
  if(race_srv == 0){
    ipc_close(race_cli);
    uchar *page = (uchar *)sbrk(4096);
    memset(page, 0x55, 4096);
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    memset(&r, 0, sizeof(r));
    while(ipc_recv(race_ep, &m) == EIPC_OK){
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
      ipc_reply(m.rcvid, &r); // May return EIPC_OK or EIPC_DEAD if killed
    }
    ipc_close(race_ep);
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

static void
test_cap_grant_rw_supervisor_isolation(void)
{
  printf("[11/13] testing CAP_GRANT_R/W zero-R/W refs, early crash EIPC_DEAD & notify reset... ");

  int raw = ipc_ep_create();
  if(raw < 0){
    printf("FAIL: ipc_ep_create failed %d\n", raw);
    exit(1);
  }

  // Directional attenuation: CAP_GRANT_W can mint W-side only; CAP_GRANT_R can mint R-side only.
  int gw_cap = ipc_cap_mint(raw, CAP_GRANT_W, 0);
  ASSERT_EQ(gw_cap >= 0, 1, "mint pure CAP_GRANT_W");
  ASSERT_EQ(ipc_cap_mint(gw_cap, CAP_R, 0), EIPC_PERM, "GRANT_W cannot mint CAP_R");
  ASSERT_EQ(ipc_cap_mint(gw_cap, CAP_GRANT_R, 0), EIPC_PERM, "GRANT_W cannot mint CAP_GRANT_R");
  int gw_sub = ipc_cap_mint(gw_cap, CAP_W, 0x55AAULL);
  ASSERT_EQ(gw_sub >= 0, 1, "GRANT_W can mint CAP_W");
  ASSERT_EQ(ipc_close(gw_sub), EIPC_OK, "close gw_sub");
  ASSERT_EQ(ipc_close(gw_cap), EIPC_OK, "close gw_cap");

  int gr_cap = ipc_cap_mint(raw, CAP_GRANT_R, 0);
  ASSERT_EQ(gr_cap >= 0, 1, "mint pure CAP_GRANT_R");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_W, 0), EIPC_PERM, "GRANT_R cannot mint CAP_W");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_N, 0), EIPC_PERM, "GRANT_R cannot mint CAP_N");
  ASSERT_EQ(ipc_cap_mint(gr_cap, CAP_GRANT_W, 0), EIPC_PERM, "GRANT_R cannot mint CAP_GRANT_W");
  int gr_sub = ipc_cap_mint(gr_cap, CAP_R, 0);
  ASSERT_EQ(gr_sub >= 0, 1, "GRANT_R can mint CAP_R");
  ASSERT_EQ(ipc_close(gr_sub), EIPC_OK, "close gr_sub");
  ASSERT_EQ(ipc_close(gr_cap), EIPC_OK, "close gr_cap");

  // Pure CAP_GRANT_R | CAP_GRANT_W holds neither CAP_R nor CAP_W and has 0 recv_refs / 0 send_refs.
  int factory = ipc_cap_mint(raw, CAP_GRANT_R | CAP_GRANT_W, 0);
  ASSERT_EQ(factory >= 0, 1, "mint pure CAP_GRANT_R|CAP_GRANT_W");
  ASSERT_EQ(ipc_close(raw), EIPC_OK, "close initial CAP_ALL");

  struct ipc_request_msg req, msg;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&msg, 0, sizeof(msg));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x101;

  ASSERT_EQ(ipc_recv(factory, &msg), EIPC_PERM, "pure GRANT_R|GRANT_W cannot recv");
  ASSERT_EQ(ipc_send(factory, &req), EIPC_PERM, "pure GRANT_R|GRANT_W cannot send");
  ASSERT_EQ(ipc_call(factory, &req, &resp), EIPC_PERM, "pure GRANT_R|GRANT_W cannot call");
  ASSERT_EQ(ipc_notify(factory, 1), EIPC_PERM, "pure GRANT_R|GRANT_W cannot notify");

  // Minting CAP_W / CAP_N from factory fails fast with EIPC_DEAD while no CAP_R exists.
  int cli = ipc_cap_mint(factory, CAP_W, 0x1234ULL);
  ASSERT_EQ(cli >= 0, 1, "factory mints CAP_W");
  ASSERT_EQ(ipc_send(cli, &req), EIPC_DEAD, "send EIPC_DEAD with only GRANT_R|GRANT_W");
  ASSERT_EQ(ipc_call(cli, &req, &resp), EIPC_DEAD, "call EIPC_DEAD with only GRANT_R|GRANT_W");
  ASSERT_EQ(ipc_notify(cli, 0x1ULL), EIPC_PERM, "CAP_W without CAP_N cannot notify");
  ASSERT_EQ(ipc_close(cli), EIPC_OK, "close cli");

  int ncap = ipc_cap_mint(factory, CAP_N, 0);
  ASSERT_EQ(ncap >= 0, 1, "factory mints CAP_N");
  ASSERT_EQ(ipc_notify(ncap, 0x1ULL), EIPC_DEAD, "notify EIPC_DEAD with only GRANT_R|GRANT_W");
  ASSERT_EQ(ipc_send(ncap, &req), EIPC_PERM, "CAP_N cannot send");
  ASSERT_EQ(ipc_call(ncap, &req, &resp), EIPC_PERM, "CAP_N cannot call");
  ASSERT_EQ(ipc_close(ncap), EIPC_OK, "close ncap");

  // Minting CAP_R from factory sees EIPC_DEAD immediately while no CAP_W/CAP_N exists.
  int srv_eof = ipc_cap_mint(factory, CAP_R, 0);
  ASSERT_EQ(srv_eof >= 0, 1, "factory mints CAP_R");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_DEAD, "recv EIPC_DEAD with only GRANT_R|GRANT_W");

  // Combined CAP_W | CAP_N counts once toward send_refs; closing it returns send_refs to 0.
  int wn_cap = ipc_cap_mint(factory, CAP_W | CAP_N, 0);
  ASSERT_EQ(wn_cap >= 0, 1, "factory mints CAP_W|CAP_N");
  ASSERT_EQ(ipc_close(wn_cap), EIPC_OK, "close CAP_W|CAP_N");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_DEAD, "recv EIPC_DEAD after closing CAP_W|CAP_N");

  // Pure CAP_N producer keeps send_refs == 1 while alive and triggers EIPC_DEAD on close.
  int n_only = ipc_cap_mint(factory, CAP_N, 0);
  ASSERT_EQ(n_only >= 0, 1, "factory mints CAP_N producer");
  int pid_n = fork();
  if(pid_n == 0){
    ipc_close(factory);
    ipc_close(srv_eof);
    pause(2);
    ASSERT_EQ(ipc_notify(n_only, 0x55ULL), EIPC_OK, "CAP_N-only child notify");
    pause(2);
    ipc_close(n_only);
    exit(0);
  }
  ASSERT_EQ(ipc_close(n_only), EIPC_OK, "parent close n_only");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_OK, "recv woken by CAP_N-only child");
  ASSERT_EQ(msg.tag, IPC_TAG_NOTIFY, "CAP_N-only notify tag");
  ASSERT_EQ(msg.notify, 0x55ULL, "CAP_N-only notify bits");
  ASSERT_EQ(ipc_recv(srv_eof, &msg), EIPC_DEAD, "recv EIPC_DEAD when last CAP_N closes");
  int st_n = 0;
  wait(&st_n);
  ASSERT_EQ(st_n, 0, "CAP_N-only child exit");
  ASSERT_EQ(ipc_close(srv_eof), EIPC_OK, "close srv_eof");

  // Supervisor pattern (CAP_W | CAP_GRANT_R | CAP_GRANT_W): recv_refs == 0 when no live server exists.
  int sup = ipc_cap_mint(factory, CAP_W | CAP_GRANT_R | CAP_GRANT_W, 0);
  ASSERT_EQ(sup >= 0, 1, "factory mints CAP_W|CAP_GRANT_R|CAP_GRANT_W");
  ASSERT_EQ(ipc_close(factory), EIPC_OK, "close factory");
  ASSERT_EQ(ipc_recv(sup, &msg), EIPC_PERM, "supervisor cap cannot recv");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "supervisor call EIPC_DEAD with no server");

  // Early-crash test: child holds CAP_R, pauses briefly, and exits without calling ipc_recv().
  // Parent blocked in sendq must wake immediately with EIPC_DEAD instead of deadlocking.
  int srv1 = ipc_cap_mint(sup, CAP_R, 0);
  ASSERT_EQ(srv1 >= 0, 1, "supervisor mints srv1 CAP_R");
  int pid1 = fork();
  if(pid1 == 0){
    ipc_close(sup);
    pause(2);
    exit(0);
  }
  ASSERT_EQ(ipc_close(srv1), EIPC_OK, "parent closes srv1");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "sendq waiter wakes EIPC_DEAD on early server death");
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "early-death child exit");

  // Stale notify_pending must be cleared when last CAP_R closes so restarted server
  // does not inherit stale notifications from the previous incarnation.
  int srv_stale = ipc_cap_mint(sup, CAP_R, 0);
  int n_stale = ipc_cap_mint(sup, CAP_N, 0);
  ASSERT_EQ(srv_stale >= 0, 1, "mint srv_stale");
  ASSERT_EQ(n_stale >= 0, 1, "mint n_stale");
  ASSERT_EQ(ipc_notify(n_stale, 0xBEEFULL), EIPC_OK, "queue notification on live receiver");
  ASSERT_EQ(ipc_close(n_stale), EIPC_OK, "close n_stale");
  ASSERT_EQ(ipc_close(srv_stale), EIPC_OK, "close last CAP_R clears notify_pending");

  // Respawn fresh server on the same endpoint via supervisor CAP_W | CAP_GRANT_R | CAP_GRANT_W.
  int srv2 = ipc_cap_mint(sup, CAP_R, 0);
  ASSERT_EQ(srv2 >= 0, 1, "supervisor mints srv2 CAP_R");
  int pid2 = fork();
  if(pid2 == 0){
    ipc_close(sup);
    struct ipc_request_msg m;
    struct ipc_reply_msg r;
    memset(&m, 0, sizeof(m));
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(ipc_recv(srv2, &m), EIPC_OK, "restarted srv2 recv");
    ASSERT_EQ(m.tag, 0x777ULL, "no stale notify leaked across restart");
    r.status = 42;
    ASSERT_EQ(ipc_reply(m.rcvid, &r), EIPC_OK, "restarted srv2 reply");
    ipc_close(srv2);
    exit(0);
  }
  ASSERT_EQ(ipc_close(srv2), EIPC_OK, "parent closes srv2");
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x777ULL;
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_OK, "supervisor call to restarted server");
  ASSERT_EQ(resp.status, 42, "restarted server reply status");
  wait(&st);
  ASSERT_EQ(st, 0, "srv2 exit");

  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "EIPC_DEAD again after srv2 exits");
  ASSERT_EQ(ipc_close(sup), EIPC_OK, "close sup");
  printf("OK\n");
}

static void
test_ipc_grant_cap_zero_temp_cap_r(void)
{
  printf("[12/13] testing ipc_grant_cap direct delivery without temporary CAP_R... ");

  // Target service endpoint held by supervisor as CAP_W | CAP_GRANT_R | CAP_GRANT_W (no CAP_R).
  int raw = ipc_ep_create();
  int sup = ipc_cap_mint(raw, CAP_W | CAP_GRANT_R | CAP_GRANT_W, 0);
  int gr_only = ipc_cap_mint(raw, CAP_GRANT_R, 0);
  int gw_only = ipc_cap_mint(raw, CAP_GRANT_W, 0);
  ASSERT_EQ(ipc_close(raw), EIPC_OK, "close raw target ep");

  // Private 1-shot bootstrap endpoint and an echo endpoint to verify badge stamping.
  int boot_raw = ipc_ep_create();
  int boot_srv = ipc_cap_mint(boot_raw, CAP_R, 0);
  int boot_cli = ipc_cap_mint(boot_raw, CAP_W, 0);
  ASSERT_EQ(ipc_close(boot_raw), EIPC_OK, "close raw boot ep");
  int echo_ep = ipc_ep_create();
  ASSERT_EQ(echo_ep >= 0, 1, "create echo_ep");

  // Target endpoint has recv_refs == 0 before fork and throughout child startup.
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x555;
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target recv_refs==0 before fork");
  ASSERT_EQ(ipc_call_caps(sup, &req, &resp, -1), EIPC_INVAL, "negative max_caps rejected");
  ASSERT_EQ(ipc_call_caps(sup, &req, &resp, NOIPC + 1), EIPC_INVAL, "excessive max_caps rejected");

  int pid = fork();
  if(pid == 0){
    ipc_close(sup);
    ipc_close(gr_only);
    ipc_close(gw_only);
    ipc_close(boot_srv);
    ipc_close(echo_ep);

    struct ipc_request_msg hreq;
    struct ipc_reply_msg hresp;
    memset(&hreq, 0, sizeof(hreq));
    memset(&hresp, 0, sizeof(hresp));

    // Phase 1: plain ipc_call() does NOT opt in to receiving capabilities.
    hreq.tag = 1;
    ASSERT_EQ(ipc_call(boot_cli, &hreq, &hresp), EIPC_OK, "plain ipc_call handshake");
    ASSERT_EQ(hresp.status, 0, "plain ipc_call status");

    // Phase 2: ipc_call_caps() opts in to receiving at most 2 capabilities.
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

    // Send via granted badged CAP_W with a forged badge; kernel must stamp 0xCAFEULL.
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

  // Phase 1: server cannot inject capabilities into an ordinary ipc_call() caller.
  struct ipc_request_msg hreq;
  struct ipc_reply_msg hresp;
  memset(&hreq, 0, sizeof(hreq));
  ASSERT_EQ(ipc_recv(boot_srv, &hreq), EIPC_OK, "parent recv plain call");
  ASSERT_EQ(hreq.tag, 1ULL, "plain call tag");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0), EIPC_PERM, "plain ipc_call rejects grant_cap");
  memset(&hresp, 0, sizeof(hresp));
  hresp.status = 0;
  ASSERT_EQ(ipc_reply(hreq.rcvid, &hresp), EIPC_OK, "parent reply plain call");

  // Phase 2: receive opt-in handshake from child (max_caps == 2).
  memset(&hreq, 0, sizeof(hreq));
  ASSERT_EQ(ipc_recv(boot_srv, &hreq), EIPC_OK, "parent recv opt-in handshake");
  ASSERT_EQ(hreq.tag, 2ULL, "opt-in handshake tag");
  ASSERT_EQ(hreq.sender_pid, pid, "handshake sender_pid matches child");

  // Target endpoint STILL has recv_refs == 0 right before ipc_grant_cap!
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target recv_refs==0 until ipc_grant_cap");

  // Directional attenuation and validation on ipc_grant_cap().
  ASSERT_EQ(ipc_grant_cap(0, sup, CAP_R, 0), EIPC_INVAL, "grant_cap rcvid=0 rejected");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, 0, 0), EIPC_INVAL, "grant_cap rights=0 rejected");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, gw_only, CAP_R, 0), EIPC_PERM, "GRANT_W cannot grant_cap CAP_R");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, gr_only, CAP_W, 0), EIPC_PERM, "GRANT_R cannot grant_cap CAP_W");

  int srv_slot = ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0);
  ASSERT_EQ(srv_slot >= 0, 1, "grant_cap installs CAP_R directly into child");
  int cli_slot = ipc_grant_cap(hreq.rcvid, echo_ep, CAP_W, 0xCAFEULL);
  ASSERT_EQ(cli_slot >= 0, 1, "grant_cap installs badged CAP_W directly into child");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0), EIPC_PERM, "grant_cap beyond max_caps rejected");

  memset(&hresp, 0, sizeof(hresp));
  hresp.status = 0;
  hresp.data[0] = (uint64)srv_slot;
  hresp.data[1] = (uint64)cli_slot;
  ASSERT_EQ(ipc_reply(hreq.rcvid, &hresp), EIPC_OK, "parent reply handshake");
  ASSERT_EQ(ipc_grant_cap(hreq.rcvid, sup, CAP_R, 0), EIPC_DEAD, "spent rcvid rejected by grant_cap");
  ASSERT_EQ(ipc_close(boot_srv), EIPC_OK, "parent close boot_srv");

  // Call the child directly on sup (parent never held CAP_R on target ep!).
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0x777ULL;
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_OK, "RPC to child via granted CAP_R");
  ASSERT_EQ(resp.status, 99, "child reply status");

  // Verify the badged CAP_W granted via ipc_grant_cap stamped 0xCAFEULL.
  struct ipc_request_msg em;
  memset(&em, 0, sizeof(em));
  ASSERT_EQ(ipc_recv(echo_ep, &em), EIPC_OK, "parent recv badged ping from child");
  ASSERT_EQ(em.tag, 0x888ULL, "badged ping tag");
  ASSERT_EQ(em.badge, 0xCAFEULL, "granted CAP_W unforgeable badge stamped");
  ASSERT_EQ(ipc_close(echo_ep), EIPC_OK, "close echo_ep");

  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "child exit");
  ASSERT_EQ(ipc_call(sup, &req, &resp), EIPC_DEAD, "target recv_refs==0 again after child exits");

  ASSERT_EQ(ipc_close(gr_only), EIPC_OK, "close gr_only");
  ASSERT_EQ(ipc_close(gw_only), EIPC_OK, "close gw_only");
  ASSERT_EQ(ipc_close(sup), EIPC_OK, "close sup");
  printf("OK\n");
}

static void
fmt_u64_hex(uint64 v, char out[17])
{
  static const char hex[] = "0123456789abcdef";
  for(int i = 0; i < 16; i++)
    out[15 - i] = hex[(v >> (i * 4)) & 0xf];
  out[16] = '\0';
}

static uint64
parse_u64_hex(const char *s)
{
  uint64 v = 0;
  for(int i = 0; s[i] != '\0'; i++){
    char c = s[i];
    uint d = 0;
    if(c >= '0' && c <= '9')
      d = (uint)(c - '0');
    else if(c >= 'a' && c <= 'f')
      d = (uint)(c - 'a' + 10);
    else if(c >= 'A' && c <= 'F')
      d = (uint)(c - 'A' + 10);
    else
      break;
    v = (v << 4) | d;
  }
  return v;
}

static void
fmt_int_dec(int val, char out[12])
{
  char tmp[12];
  int n = 0;
  if(val <= 0){
    out[0] = '0';
    out[1] = '\0';
    return;
  }
  while(val > 0){
    tmp[n++] = (char)('0' + (val % 10));
    val /= 10;
  }
  for(int i = 0; i < n; i++)
    out[i] = tmp[n - 1 - i];
  out[n] = '\0';
}

static int
run_kexec_helper(uint64 stale_rcvid, int srv_r, int grant_src)
{
  char leak[32];
  memset(leak, 0, sizeof(leak));

  // Every post-exec attempt to reuse a pre-exec rcvid must fail with EIPC_DEAD.
  ASSERT_EQ(ipc_grant_read(stale_rcvid, 0, leak, 0, 19), EIPC_DEAD,
            "post-exec stale rcvid grant_read rejected");
  ASSERT_EQ(ipc_grant_write(stale_rcvid, 0, 0, "HIJACKED_POST_EXEC!", 19), EIPC_DEAD,
            "post-exec stale rcvid grant_write rejected");
  ASSERT_EQ(ipc_grant_cap(stale_rcvid, grant_src, CAP_W, 0), EIPC_DEAD,
            "post-exec stale rcvid grant_cap rejected");

  struct ipc_reply_msg srep;
  memset(&srep, 0, sizeof(srep));
  srep.status = 777;
  ASSERT_EQ(ipc_reply(stale_rcvid, &srep), EIPC_DEAD,
            "post-exec stale rcvid reply rejected");

  // Pre-exec IRQ_TIMER route bound to srv_r must have been detached on commit.
  ASSERT_EQ(irq_ack(IRQ_TIMER, srv_r), EIPC_INVAL,
            "pre-exec IRQ_TIMER route detached across exec");
  ASSERT_EQ(irq_bind(IRQ_TIMER, srv_r, 1ULL << 4), EIPC_OK,
            "IRQ_TIMER re-bindable after exec teardown");
  ASSERT_EQ(irq_unbind(IRQ_TIMER, srv_r), EIPC_OK,
            "IRQ_TIMER clean unbind after rebind");

  // Retained capability slots remain valid for fresh post-exec RPCs.
  struct ipc_request_msg nreq;
  memset(&nreq, 0, sizeof(nreq));
  ASSERT_EQ(ipc_recv(srv_r, &nreq), EIPC_OK, "post-exec recv on retained CAP_R");
  ASSERT_EQ(nreq.tag, 0xCAFE5AFEULL, "post-exec fresh RPC tag");
  memset(&srep, 0, sizeof(srep));
  srep.status = 0x5AFE;
  ASSERT_EQ(ipc_reply(nreq.rcvid, &srep), EIPC_OK, "post-exec reply on fresh rcvid");

  ASSERT_EQ(ipc_close(grant_src), EIPC_OK, "post-exec close grant_src");
  ASSERT_EQ(ipc_close(srv_r), EIPC_OK, "post-exec close srv_r");
  exit(0);
}

// 13. Test kexec() IPC state teardown: failed exec preserves pending RPC,
//     committed exec fails BLOCKED_REPLY callers with EIPC_DEAD, invalidates
//     smuggled rcvids/grants, and detaches pre-exec IRQ routes while keeping
//     retained capability slots functional for the new image.
static void
test_kexec_ipc_teardown(void)
{
  printf("[13/13] testing kexec() BLOCKED_REPLY cancellation & stale-rcvid rejection... ");

  int raw = ipc_ep_create();
  ASSERT_EQ(raw >= 0, 1, "create kexec test ep");
  int srv_r = ipc_cap_mint(raw, CAP_R, 0);
  int cli_w = ipc_cap_mint(raw, CAP_W, 0x707ULL);
  int grant_src = ipc_cap_mint(raw, CAP_GRANT_W, 0);
  ASSERT_EQ(srv_r >= 0 && cli_w >= 0 && grant_src >= 0, 1, "mint kexec caps");
  ASSERT_EQ(ipc_close(raw), EIPC_OK, "close raw kexec ep");

  int pid = fork();
  ASSERT_EQ(pid >= 0, 1, "fork kexec server");
  if(pid == 0){
    ipc_close(cli_w);

    // Phase A: a failed exec() before commit must NOT disturb an active RPC.
    struct ipc_request_msg req1;
    memset(&req1, 0, sizeof(req1));
    ASSERT_EQ(ipc_recv(srv_r, &req1), EIPC_OK, "recv before failed exec");
    ASSERT_EQ(req1.tag, 1ULL, "phase A tag");

    char *bad_argv[] = { "no_such_bin", 0 };
    ASSERT_EQ(exec("/__no_such_kexec_target__", bad_argv), -1, "nonexistent exec fails");

    char tmp[32];
    memset(tmp, 0, sizeof(tmp));
    ASSERT_EQ(ipc_grant_read(req1.rcvid, 0, tmp, 0, 19), EIPC_OK,
              "grant_read survives failed exec");
    ASSERT_EQ(strcmp(tmp, "BEFORE_FAILED_EXEC"), 0,
              "grant_read payload intact after failed exec");
    ASSERT_EQ(ipc_grant_write(req1.rcvid, 0, 0, "AFTER_FAILED_EXEC!", 19), EIPC_OK,
              "grant_write survives failed exec");
    struct ipc_reply_msg rep1;
    memset(&rep1, 0, sizeof(rep1));
    rep1.status = 111;
    ASSERT_EQ(ipc_reply(req1.rcvid, &rep1), EIPC_OK, "reply survives failed exec");

    // Phase B: bind IRQ_TIMER, accept a second RPC with memory grants, then
    // exec("ipctest", ...) without replying or unbinding IRQ_TIMER.
    ASSERT_EQ(irq_bind(IRQ_TIMER, srv_r, 1ULL << 3), EIPC_OK, "pre-exec bind IRQ_TIMER");
    ASSERT_EQ(irq_enable(IRQ_TIMER, srv_r), EIPC_OK, "pre-exec enable IRQ_TIMER");

    struct ipc_request_msg req2;
    for(;;){
      memset(&req2, 0, sizeof(req2));
      ASSERT_EQ(ipc_recv(srv_r, &req2), EIPC_OK, "recv before committed exec");
      if(req2.tag == IPC_TAG_NOTIFY)
        continue;
      break;
    }
    ASSERT_EQ(req2.tag, 2ULL, "phase B tag");

    char rcvid_hex[17], srv_dec[12], grant_dec[12];
    fmt_u64_hex(req2.rcvid, rcvid_hex);
    fmt_int_dec(srv_r, srv_dec);
    fmt_int_dec(grant_src, grant_dec);
    char *eargv[] = { "ipctest", "--kexec-helper", rcvid_hex, srv_dec, grant_dec, 0 };
    exec("ipctest", eargv);
    printf("FAIL: exec ipctest unexpectedly failed\n");
    exit(1);
  }

  ASSERT_EQ(ipc_close(srv_r), EIPC_OK, "parent close srv_r");
  ASSERT_EQ(ipc_close(grant_src), EIPC_OK, "parent close grant_src");

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;

  // Phase A caller check.
  char buf1[32] = "BEFORE_FAILED_EXEC";
  struct ipc_grant g1 = { (uint64)buf1, 19, IPC_GRANT_R | IPC_GRANT_W };
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 1;
  ASSERT_EQ(ipc_call_grant(cli_w, &req, &resp, &g1, 1), EIPC_OK,
            "RPC succeeds when server exec fails before commit");
  ASSERT_EQ(resp.status, 111, "phase A reply status");
  ASSERT_EQ(strcmp(buf1, "AFTER_FAILED_EXEC!"), 0, "phase A grant write visible");

  // Phase B caller check: BLOCKED_REPLY must unblock with EIPC_DEAD on server
  // exec(), and caller memory must remain strictly untouched.
  char secret[32] = "SECRET_CALLER_DATA";
  struct ipc_grant g2 = { (uint64)secret, 19, IPC_GRANT_R | IPC_GRANT_W };
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 2;
  ASSERT_EQ(ipc_call_grant(cli_w, &req, &resp, &g2, 1), EIPC_DEAD,
            "BLOCKED_REPLY caller woken with EIPC_DEAD on server exec");
  ASSERT_EQ(strcmp(secret, "SECRET_CALLER_DATA"), 0,
            "caller grant buffer untouched across server exec");

  // Post-exec server image still owns retained srv_r and serves fresh RPCs.
  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = 0xCAFE5AFEULL;
  ASSERT_EQ(ipc_call(cli_w, &req, &resp), EIPC_OK, "fresh RPC to post-exec server");
  ASSERT_EQ(resp.status, 0x5AFE, "post-exec server reply status");

  ASSERT_EQ(ipc_close(cli_w), EIPC_OK, "close cli_w");
  int st = 0;
  wait(&st);
  ASSERT_EQ(st, 0, "kexec helper exit status");
  printf("OK\n");
}

int
main(int argc, char *argv[])
{
  if(argc == 5 && strcmp(argv[1], "--kexec-helper") == 0){
    return run_kexec_helper(parse_u64_hex(argv[2]),
                            atoi(argv[3]),
                            atoi(argv[4]));
  }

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
  test_kexec_ipc_teardown();
  printf("=== ALL IPC TESTS PASSED! ===\n");
  exit(0);
}

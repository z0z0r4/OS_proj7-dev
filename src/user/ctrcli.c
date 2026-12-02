#include "kernel/types.h"
#include "kernel/ipc.h"
#include "user/user.h"

#define CAP_CTRD      0
#define OP_READ       1
#define OP_WRITE      2
#define OP_GRANT_DEMO 3

int
main(void)
{
  struct ipc_request_msg req;
  struct ipc_reply_msg resp;

  // 1. Scalar uint64 read via inline reply words (zero grant copy)
  memset(&req, 0, sizeof(req));
  req.tag = OP_READ;
  int rc = ipc_call(CAP_CTRD, &req, &resp);
  printf("[ctrcli pid=%d] OP_READ       -> ipc_rc=%d, svc_status=%d, value=%lu\n",
         getpid(), rc, resp.status, resp.data[0]);

  // 2. Call-scoped memory grant demo: slot 0 (R input), slot 1 (W output)
  const char *name = "xv6-client";
  char out[64];
  memset(out, 0, sizeof(out));

  struct ipc_grant grants[2] = {
    [0] = { .va = (uint64)name, .len = strlen(name) + 1, .flags = IPC_GRANT_R },
    [1] = { .va = (uint64)out,  .len = sizeof(out),      .flags = IPC_GRANT_W },
  };
  memset(&req, 0, sizeof(req));
  req.tag = OP_GRANT_DEMO;
  rc = ipc_call_grant(CAP_CTRD, &req, &resp, grants, 2);
  printf("[ctrcli pid=%d] OP_GRANT_DEMO -> ipc_rc=%d, bytes=%d, value=%lu, buf=\"%s\"\n",
         getpid(), rc, resp.status, resp.data[0], out);

  exit(0);
}

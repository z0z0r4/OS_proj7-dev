// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space console line-discipline service (consoled).
// Sits above uartd (raw 16550A byte stream) and implements canonical line
// editing (\b, Ctrl-U, Ctrl-D EOF, Ctrl-P procdump, \r->\n, echo), notifying
// vfsd asynchronously whenever committed input lines become available.
//

#include "kernel/include/types.h"
#include "kernel/include/ipc.h"
#include "abi/uart_abi.h"
#include "abi/console_abi.h"
#include "abi/vfs_abi.h"
#include "user/lib/user.h"
#include "user/lib/ipc_loop.h"

#define C(x)           ((x) - '@')
#define INPUT_BUF_SIZE 512

static int recv_cap;
static int uart_cap;
static int vfs_notify_cap;

static char console_buf[INPUT_BUF_SIZE];
static uint console_r;
static uint console_w;
static uint console_e;
static int tx_notify_vfs_armed;
static char tx_stage[1024];

static int
uart_send_bytes(const char *buf, int n)
{
  if(n <= 0)
    return 0;

  struct ipc_request_msg req;
  struct ipc_reply_msg resp;
  struct ipc_grant grant;

  memset(&req, 0, sizeof(req));
  memset(&resp, 0, sizeof(resp));
  req.tag = UART_OP_WRITE;
  grant.va = (uint64)buf;
  grant.len = (uint32)n;
  grant.flags = IPC_GRANT_R;

  int rc = ipc_call_grant(uart_cap, &req, &resp, &grant, 1);
  if(rc != EIPC_OK){
    if(rc == EIPC_DEAD && tx_notify_vfs_armed){
      tx_notify_vfs_armed = 0;
      if(vfs_notify_cap >= 0)
        ipc_notify(vfs_notify_cap, VFS_NOTIFY_CONSOLE_TX);
    }
    return -1;
  }
  if(resp.status == UART_AGAIN)
    return UART_AGAIN;
  if(resp.status < 0 || resp.status > n)
    return -1;
  return resp.status;
}

static void
echo_backspace(void)
{
  (void)uart_send_bytes("\b \b", 3);
}

static void
echo_char(char c)
{
  (void)uart_send_bytes(&c, 1);
}

static int
process_rx_char(uchar raw)
{
  int c = (int)raw;
  if(c == C('P')){
    procdump();
    return 0;
  }

  int committed = 0;
  switch(c){
  case C('U'):
    while(console_e != console_w &&
          console_buf[(console_e - 1) % INPUT_BUF_SIZE] != '\n'){
      console_e--;
      echo_backspace();
    }
    break;
  case C('H'):
  case '\x7f':
    if(console_e != console_w){
      console_e--;
      echo_backspace();
    }
    break;
  default:
    if(c != 0 && (console_e - console_r) < INPUT_BUF_SIZE){
      c = (c == '\r') ? '\n' : c;
      echo_char((char)c);
      console_buf[console_e++ % INPUT_BUF_SIZE] = (char)c;
      if(c == '\n' || c == C('D') || (console_e - console_r) == INPUT_BUF_SIZE){
        console_w = console_e;
        committed = 1;
      }
    }
    break;
  }
  return committed;
}

static int
pull_uart_rx(void)
{
  uchar raw[128];
  int notify_vfs = 0;
  int pulled_any = 0;
  int err = 0;

  for(;;){
    // Apply backpressure when the 512-byte line buffer is full instead of
    // draining uartd and silently discarding overflow bytes.
    uint used = console_e - console_r;
    if(used >= INPUT_BUF_SIZE)
      break;
    uint32 ask = INPUT_BUF_SIZE - used;
    if(ask > sizeof(raw))
      ask = sizeof(raw);

    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    struct ipc_grant grant;

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.tag = UART_OP_READ_POLL;
    grant.va = (uint64)raw;
    grant.len = ask;
    grant.flags = IPC_GRANT_W;

    int rc = ipc_call_grant(uart_cap, &req, &resp, &grant, 1);
    if(rc == EIPC_OK && resp.status == EIPC_BUSY)
      break;
    if(rc != EIPC_OK || resp.status < 0 || (uint32)resp.status > ask){
      err = -1;
      if(rc == EIPC_DEAD)
        notify_vfs = 1;
      break;
    }
    if(resp.status == 0)
      break;

    pulled_any = 1;
    int got = resp.status;
    for(int i = 0; i < got; i++){
      if(process_rx_char(raw[i]))
        notify_vfs = 1;
    }
    if(got < (int)ask)
      break;
  }

  if(notify_vfs && vfs_notify_cap >= 0)
    ipc_notify(vfs_notify_cap, VFS_NOTIFY_CONSOLE_RX);
  return pulled_any ? 0 : err;
}

static struct ipc_loop srv_loop;

static void
handle_write(const struct ipc_request_msg *req)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  uint32 n = req->grant_len[0];
  if(n == 0){
    rep.status = 0;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(n > 0x7fffffffU || (req->grant_flags[0] & IPC_GRANT_R) == 0){
    rep.status = -1;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  uint32 off = 0;
  while(off < n){
    uint32 chunk = n - off;
    if(chunk > sizeof(tx_stage))
      chunk = sizeof(tx_stage);
    if(ipc_grant_read(req->rcvid, 0, tx_stage, off, chunk) != EIPC_OK){
      rep.status = (off > 0) ? (int)off : -1;
      ipc_loop_reply(&srv_loop, req->rcvid, &rep);
      return;
    }
    int sent = uart_send_bytes(tx_stage, (int)chunk);
    if(sent == UART_AGAIN){
      if(off == 0){
        tx_notify_vfs_armed = 1;
        rep.status = CONSOLE_AGAIN;
      } else {
        rep.status = (int)off;
      }
      ipc_loop_reply(&srv_loop, req->rcvid, &rep);
      return;
    }
    if(sent < 0){
      rep.status = (off > 0) ? (int)off : -1;
      ipc_loop_reply(&srv_loop, req->rcvid, &rep);
      return;
    }
    off += (uint32)sent;
    if((uint32)sent < chunk)
      break;
  }

  rep.status = (int)off;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static void
handle_read_poll(const struct ipc_request_msg *req)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  int peek = (req->data[0] != 0);
  int rx_err = 0;
  if(console_r == console_w){
    if(pull_uart_rx() < 0)
      rx_err = 1;
  }

  uint32 target = req->grant_len[0];
  if(target == 0){
    rep.status = 0;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(target > 0x7fffffffU || (req->grant_flags[0] & IPC_GRANT_W) == 0){
    rep.status = -1;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(console_r == console_w){
    rep.status = rx_err ? -1 : CONSOLE_AGAIN;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  uint cur_r = console_r;
  uint32 copied = 0;
  char stage[128];
  uint32 slen = 0;

  while(copied + slen < target && cur_r != console_w){
    uint rpos = cur_r++;
    char c = console_buf[rpos % INPUT_BUF_SIZE];

    if(c == C('D')){
      if(copied + slen > 0){
        // Leave Ctrl-D for the next read() so caller observes a 0-byte EOF next.
        cur_r--;
      }
      break;
    }

    stage[slen++] = c;
    if(slen == sizeof(stage) || c == '\n'){
      if(ipc_grant_write(req->rcvid, 0, copied, stage, slen) != EIPC_OK){
        if(!peek)
          console_r = rpos + 1 - slen;
        rep.status = (!peek && copied > 0) ? (int)copied : -1;
        ipc_loop_reply(&srv_loop, req->rcvid, &rep);
        return;
      }
      copied += slen;
      slen = 0;
      if(c == '\n')
        break;
    }
  }

  if(slen > 0){
    if(ipc_grant_write(req->rcvid, 0, copied, stage, slen) != EIPC_OK){
      if(!peek)
        console_r = cur_r - slen;
      rep.status = (!peek && copied > 0) ? (int)copied : -1;
      ipc_loop_reply(&srv_loop, req->rcvid, &rep);
      return;
    }
    copied += slen;
  }

  int was_full = ((console_e - console_r) >= INPUT_BUF_SIZE);
  uint32 raw_consumed = cur_r - console_r;
  if(!peek)
    console_r = cur_r;
  rep.status = (int)copied;
  rep.data[0] = (uint64)raw_consumed;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
  if(!peek && was_full && raw_consumed > 0){
    ipc_loop_flush(&srv_loop);
    (void)pull_uart_rx();
  }
}

static void
handle_read_consume(const struct ipc_request_msg *req)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  int was_full = ((console_e - console_r) >= INPUT_BUF_SIZE);
  uint32 n = (uint32)req->data[0];
  uint32 avail = console_w - console_r;
  if(n > avail)
    n = avail;
  console_r += n;
  rep.status = (int)n;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
  if(was_full && n > 0){
    ipc_loop_flush(&srv_loop);
    (void)pull_uart_rx();
  }
}

int
main(void)
{
  recv_cap = ipc_cap_find(CAP_NAME_SELF);
  uart_cap = ipc_cap_find(CAP_NAME_UARTD);
  vfs_notify_cap = ipc_cap_find(CAP_NAME_VFSD);
  if(recv_cap < 0 || uart_cap < 0 || vfs_notify_cap < 0)
    exit(1);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & CONSOLE_NOTIFY_UART_RX)
        pull_uart_rx();
      if(req.notify & CONSOLE_NOTIFY_UART_TX){
        if(tx_notify_vfs_armed){
          tx_notify_vfs_armed = 0;
          if(vfs_notify_cap >= 0)
            ipc_notify(vfs_notify_cap, VFS_NOTIFY_CONSOLE_TX);
        }
      }
      continue;
    }

    if(req.tag == CONSOLE_OP_PING){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = 0;
      ipc_loop_reply(&srv_loop, req.rcvid, &rep);
      ipc_loop_flush(&srv_loop);
      (void)pull_uart_rx();
    } else if(req.tag == CONSOLE_OP_WRITE){
      if(req.rcvid != 0)
        handle_write(&req);
    } else if(req.tag == CONSOLE_OP_READ_POLL){
      if(req.rcvid != 0)
        handle_read_poll(&req);
    } else if(req.tag == CONSOLE_OP_READ_CONSUME){
      if(req.rcvid != 0)
        handle_read_consume(&req);
    } else if(req.rcvid != 0){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = EIPC_INVAL;
      ipc_loop_reply(&srv_loop, req.rcvid, &rep);
    }
  }

  exit(0);
}

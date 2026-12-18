// SPDX-License-Identifier: BSD-2-Clause
//
// Standalone user-space 16550A UART hardware driver (uartd).
// Owns MMIO registers via dvmmap() and UART0_IRQ via irq_bind(), providing
// raw byte-stream TX/RX and async RX notifications to consoled.
//

#include "kernel/types.h"
#include "kernel/ipc.h"
#include "kernel/devdrv.h"
#include "abi/uart_abi.h"
#include "abi/console_abi.h"
#include "user/user.h"
#include "user/ipc_loop.h"

#define RHR             0
#define THR             0
#define IER             1
#define IER_RX_ENABLE   (1 << 0)
#define IER_TX_ENABLE   (1 << 1)
#define ISR             2
#define LSR             5
#define LSR_RX_READY    (1 << 0)
#define LSR_TX_IDLE     (1 << 5)

#define UART_IRQ_NOTIFY_BIT (1ULL << 1)
#define RX_BUF_SZ           1024
#define TX_BUF_SZ           4096

static volatile uchar *uart_regs;
static int uart_irq;
static int recv_cap;
static int console_notify_cap;

static uchar rx_buf[RX_BUF_SZ];
static uint rx_r;
static uint rx_w;

static uchar tx_buf[TX_BUF_SZ];
static uint tx_r;
static uint tx_w;

static uint64 pending_tx_rcvid;
static uint32 pending_tx_len;
static uint32 pending_tx_off;

static inline uchar
reg_read(int r)
{
  return uart_regs[r];
}

static inline void
reg_write(int r, uchar v)
{
  uart_regs[r] = v;
}

static int
drain_hw_rx(void)
{
  int got = 0;
  while(reg_read(LSR) & LSR_RX_READY){
    uchar c = reg_read(RHR);
    if(rx_w - rx_r < RX_BUF_SZ){
      rx_buf[rx_w++ % RX_BUF_SZ] = c;
      got = 1;
    }
  }
  return got;
}

static int hw_ready;

static void
update_tx_ier(void)
{
  if(!hw_ready)
    return;
  uchar ier = IER_RX_ENABLE;
  if(tx_r != tx_w)
    ier |= IER_TX_ENABLE;
  reg_write(IER, ier);
}

static void
pump_hw_tx(void)
{
  while(tx_r != tx_w && (reg_read(LSR) & LSR_TX_IDLE)){
    reg_write(THR, tx_buf[tx_r++ % TX_BUF_SZ]);
  }
  update_tx_ier();
}

static struct ipc_loop srv_loop;

static void
resume_pending_tx(void)
{
  if(pending_tx_rcvid == 0)
    return;

  uchar stage[128];
  while(pending_tx_off < pending_tx_len && (tx_w - tx_r) < TX_BUF_SZ){
    uint32 space = TX_BUF_SZ - (tx_w - tx_r);
    uint32 rem = pending_tx_len - pending_tx_off;
    uint32 chunk = rem < space ? rem : space;
    if(chunk > sizeof(stage))
      chunk = sizeof(stage);

    int rc = ipc_grant_read(pending_tx_rcvid, 0, stage, pending_tx_off, chunk);
    if(rc != EIPC_OK){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = (pending_tx_off > 0) ? (int)pending_tx_off : -1;
      ipc_loop_reply(&srv_loop, pending_tx_rcvid, &rep);
      pending_tx_rcvid = 0;
      pending_tx_len = 0;
      pending_tx_off = 0;
      pump_hw_tx();
      return;
    }

    for(uint32 i = 0; i < chunk; i++)
      tx_buf[tx_w++ % TX_BUF_SZ] = stage[i];
    pending_tx_off += chunk;
    pump_hw_tx();
  }

  if(pending_tx_off >= pending_tx_len){
    struct ipc_reply_msg rep;
    memset(&rep, 0, sizeof(rep));
    rep.status = (int)pending_tx_len;
    ipc_loop_reply(&srv_loop, pending_tx_rcvid, &rep);
    pending_tx_rcvid = 0;
    pending_tx_len = 0;
    pending_tx_off = 0;
  }
}

static void
service_uart_hw(int ack_irq)
{
  (void)reg_read(ISR);
  int got_rx = drain_hw_rx();
  pump_hw_tx();

  if(ack_irq){
    irq_ack(uart_irq, recv_cap);
    // Re-check LSR after ACK so edge-triggered LS7A UART never drops edges.
    if(drain_hw_rx())
      got_rx = 1;
    pump_hw_tx();
  }

  resume_pending_tx();

  if((got_rx || rx_r != rx_w) && console_notify_cap >= 0)
    ipc_notify(console_notify_cap, CONSOLE_NOTIFY_UART_RX);
}

static void
handle_write(const struct ipc_request_msg *req)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  if(!hw_ready){
    rep.status = EIPC_BUSY;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  uint32 n = req->grant_len[0];
  if(n == 0){
    rep.status = 0;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_R) == 0){
    rep.status = -1;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if(pending_tx_rcvid != 0){
    pump_hw_tx();
    resume_pending_tx();
  }
  if(pending_tx_rcvid != 0){
    rep.status = EIPC_BUSY;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  pending_tx_rcvid = req->rcvid;
  pending_tx_len = n;
  pending_tx_off = 0;
  pump_hw_tx();
  resume_pending_tx();
}

static void
handle_read_poll(const struct ipc_request_msg *req)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));

  if(!hw_ready){
    rep.status = EIPC_BUSY;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  // Opportunistically poll hardware FIFO as well.
  drain_hw_rx();

  uint32 max_len = req->grant_len[0];
  if(max_len == 0 || rx_r == rx_w){
    rep.status = 0;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }
  if((req->grant_flags[0] & IPC_GRANT_W) == 0){
    rep.status = -1;
    ipc_loop_reply(&srv_loop, req->rcvid, &rep);
    return;
  }

  uchar stage[128];
  uint32 total = 0;
  while(total < max_len && rx_r != rx_w){
    uint32 avail = rx_w - rx_r;
    uint32 chunk = max_len - total;
    if(chunk > avail)
      chunk = avail;
    if(chunk > sizeof(stage))
      chunk = sizeof(stage);

    for(uint32 i = 0; i < chunk; i++)
      stage[i] = rx_buf[(rx_r + i) % RX_BUF_SZ];

    if(ipc_grant_write(req->rcvid, 0, total, stage, chunk) != EIPC_OK){
      rep.status = (total > 0) ? (int)total : -1;
      ipc_loop_reply(&srv_loop, req->rcvid, &rep);
      return;
    }
    rx_r += chunk;
    total += chunk;
  }

  rep.status = (int)total;
  ipc_loop_reply(&srv_loop, req->rcvid, &rep);
}

static int
init_uart_hw(void)
{
  if(hw_ready)
    return 0;

  struct dev_info info;
  if(devinfo(DEV_ID_UART0, &info) < 0)
    return -1;

  uint64 va = dvmmap(info.pa, info.size);
  if(va == (uint64)-1)
    return -1;

  uart_regs = (volatile uchar *)va;
  uart_irq = info.irq;

  // Preserve 38.4K 8N1 + FIFO set by early_uart_init() without touching LCR/FCR (TRAP-14).
  reg_write(IER, 0x00);
  while(reg_read(LSR) & LSR_RX_READY)
    (void)reg_read(RHR);
  (void)reg_read(ISR);

  if(irq_bind(uart_irq, recv_cap, UART_IRQ_NOTIFY_BIT) != EIPC_OK)
    return -1;
  if(irq_enable(uart_irq, recv_cap) != EIPC_OK)
    return -1;

  reg_write(IER, IER_RX_ENABLE);
  drain_hw_rx();
  hw_ready = 1;
  if(rx_r != rx_w && console_notify_cap >= 0)
    ipc_notify(console_notify_cap, CONSOLE_NOTIFY_UART_RX);
  return 0;
}

int
main(int argc, char *argv[])
{
  if(argc < 3)
    exit(1);

  recv_cap = atoi(argv[1]);
  console_notify_cap = atoi(argv[2]);

  ipc_loop_init(&srv_loop, recv_cap);
  struct ipc_request_msg req;
  while(ipc_loop_next(&srv_loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(hw_ready && (req.notify & UART_IRQ_NOTIFY_BIT))
        service_uart_hw(1);
      continue;
    }

    if(req.tag == UART_OP_PING){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      // Only init (PID 1) triggers hardware init + irq_bind(), strictly after
      // irq_grant() has completed, preventing SMP startup/restart races.
      if(!hw_ready && req.sender_pid != 1){
        rep.status = EIPC_BUSY;
      } else {
        rep.status = init_uart_hw();
      }
      ipc_loop_reply(&srv_loop, req.rcvid, &rep);
      if(!hw_ready && req.sender_pid == 1 && rep.status < 0){
        ipc_loop_flush(&srv_loop);
        exit(1);
      }
    } else if(req.tag == UART_OP_WRITE){
      if(req.rcvid != 0)
        handle_write(&req);
    } else if(req.tag == UART_OP_READ_POLL){
      if(req.rcvid != 0)
        handle_read_poll(&req);
    } else if(req.rcvid != 0){
      struct ipc_reply_msg rep;
      memset(&rep, 0, sizeof(rep));
      rep.status = EIPC_INVAL;
      ipc_loop_reply(&srv_loop, req.rcvid, &rep);
    }
  }

  exit(0);
}

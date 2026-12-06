// SPDX-License-Identifier: BSD-2-Clause
//
// User-space 16550A UART + console line-discipline driver (consdrvd).
//
// Owns UART0 RX/TX interrupts (UART0_IRQ) and console line editing while
// coexisting safely with kernel early_uart.c:
// - Never writes LCR (baud latch) or FCR (FIFO clear) after early_uart_init().
// - Always checks LSR_TX_IDLE before each byte written to THR.
// - Keeps IER_TX_ENABLE off when TX buffer is empty.
// - Drains RX/TX -> irq_ack() -> re-checks LSR to avoid edge-IRQ drops.
//

#include "kernel/types.h"
#include "kernel/ipc.h"
#include "kernel/devdrv.h"
#include "kernel/cons_abi.h"
#include "user/user.h"

#define MAP_FAILED       ((uint64)-1)

// 16550A UART register offsets and bits
#define RHR              0
#define THR              0
#define IER              1
#define IER_RX_ENABLE    (1U << 0)
#define IER_TX_ENABLE    (1U << 1)
#define ISR              2
#define LSR              5
#define LSR_RX_READY     (1U << 0)
#define LSR_TX_IDLE      (1U << 5)

// Console line discipline constants
#define BACKSPACE        0x100
#define CTRL(x)          ((x) - '@')
#define INPUT_BUF_SIZE   128
#define TX_BUF_SIZE      1024
#define TX_ECHO_RESERVE  16
#define WRITE_CHUNK_MAX  256

static volatile uchar *uart_regs;
static int uart_irq;
static int ier_tx_enabled;

// RX line-discipline ring buffer
static char rx_buf[INPUT_BUF_SIZE];
static uint rx_r;  // Read index
static uint rx_w;  // Write (committed line) index
static uint rx_e;  // Edit index

// TX output ring buffer
static uchar tx_buf[TX_BUF_SIZE];
static uint tx_r;
static uint tx_w;

struct pending_reader {
  uint64 rcvid;
  uint32 target;
};

struct pending_writer {
  uint64 rcvid;
  uint32 total;
  uint32 offset;
};

static struct pending_reader readers[16];
static int nreaders;

static struct pending_writer writers[16];
static int nwriters;

static inline uchar
uart_read(int reg)
{
  return uart_regs[reg];
}

static inline void
uart_write(int reg, uchar v)
{
  uart_regs[reg] = v;
}

static void
uart_set_tx_irq(int enable)
{
  if(enable == ier_tx_enabled)
    return;
  ier_tx_enabled = enable;
  uart_write(IER, (uchar)(IER_RX_ENABLE | (enable ? IER_TX_ENABLE : 0)));
}

static void
uart_tx_pump(void)
{
  while(tx_r != tx_w && (uart_read(LSR) & LSR_TX_IDLE)){
    uart_write(THR, tx_buf[tx_r % TX_BUF_SIZE]);
    tx_r++;
  }
  uart_set_tx_irq(tx_r != tx_w);
}

static void
tx_push_echo(uchar c)
{
  if(tx_w - tx_r < TX_BUF_SIZE)
    tx_buf[tx_w++ % TX_BUF_SIZE] = c;
}

static void
cons_echo(int c)
{
  if(c == BACKSPACE){
    tx_push_echo('\b');
    tx_push_echo(' ');
    tx_push_echo('\b');
  } else {
    tx_push_echo((uchar)c);
  }
}

static void
reply_status(uint64 rcvid, int status)
{
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  ipc_reply(rcvid, &rep);
}

static void
pop_reader(int idx)
{
  for(int i = idx; i + 1 < nreaders; i++)
    readers[i] = readers[i + 1];
  nreaders--;
}

static void
pop_writer(int idx)
{
  for(int i = idx; i + 1 < nwriters; i++)
    writers[i] = writers[i + 1];
  nwriters--;
}

static void
prune_dead_readers(void)
{
  char dummy = 0;
  int i = 0;
  while(i < nreaders){
    if(ipc_grant_write(readers[i].rcvid, 0, 0, &dummy, 0) == EIPC_DEAD)
      pop_reader(i);
    else
      i++;
  }
}

static void
prune_dead_writers(void)
{
  char dummy = 0;
  int i = 0;
  while(i < nwriters){
    if(ipc_grant_read(writers[i].rcvid, 0, &dummy, 0, 0) == EIPC_DEAD)
      pop_writer(i);
    else
      i++;
  }
}

static void
service_readers(void)
{
  char tmp[INPUT_BUF_SIZE];

  while(nreaders > 0 && rx_r != rx_w){
    struct pending_reader rd = readers[0];
    if(rd.target == 0){
      pop_reader(0);
      reply_status(rd.rcvid, 0);
      continue;
    }

    uint pos = rx_r;
    uint count = 0;
    while(count < rd.target && pos != rx_w){
      int c = (uchar)rx_buf[pos % INPUT_BUF_SIZE];
      pos++;
      if(c == CTRL('D')){
        if(count > 0)
          pos--; // Keep ^D for the next read() so caller observes EOF (0)
        break;
      }
      tmp[count++] = (char)c;
      if(c == '\n')
        break;
    }

    int rc = ipc_grant_write(rd.rcvid, 0, 0, tmp, count);
    if(rc == EIPC_DEAD){
      // Reader was killed while blocked; keep buffered input for next reader.
      pop_reader(0);
      continue;
    }
    if(rc != EIPC_OK){
      // Partial valid prefix copyout fallback (matches xv6 console.c semantics).
      uint copied = 0;
      while(copied < count){
        if(ipc_grant_write(rd.rcvid, 0, copied, &tmp[copied], 1) != EIPC_OK)
          break;
        copied++;
      }
      rx_r += copied;
      pop_reader(0);
      reply_status(rd.rcvid, copied > 0 ? (int)copied : -1);
      continue;
    }

    rx_r = pos;
    pop_reader(0);
    reply_status(rd.rcvid, (int)count);
  }
}

static void
service_writers(void)
{
  uchar tmp[WRITE_CHUNK_MAX];

  while(nwriters > 0){
    struct pending_writer *w = &writers[0];

    while(w->offset < w->total){
      uart_tx_pump();
      uint used = tx_w - tx_r;
      uint limit = TX_BUF_SIZE - TX_ECHO_RESERVE;
      if(used >= limit)
        return; // Wait for TX-idle IRQ to drain tx_buf

      uint chunk = limit - used;
      uint rem = w->total - w->offset;
      if(chunk > rem)
        chunk = rem;
      if(chunk > WRITE_CHUNK_MAX)
        chunk = WRITE_CHUNK_MAX;

      int rc = ipc_grant_read(w->rcvid, 0, tmp, w->offset, chunk);
      if(rc == EIPC_DEAD){
        pop_writer(0);
        goto next_writer;
      }
      if(rc != EIPC_OK){
        // Copy any valid prefix byte-by-byte up to faulting boundary.
        uint copied = 0;
        while(copied < chunk){
          uchar b = 0;
          if(ipc_grant_read(w->rcvid, 0, &b, w->offset + copied, 1) != EIPC_OK)
            break;
          tx_buf[tx_w++ % TX_BUF_SIZE] = b;
          copied++;
        }
        w->offset += copied;
        uart_tx_pump();
        int ret = (w->offset > 0) ? (int)w->offset : -1;
        uint64 rcvid = w->rcvid;
        pop_writer(0);
        reply_status(rcvid, ret);
        goto next_writer;
      }

      for(uint i = 0; i < chunk; i++)
        tx_buf[tx_w++ % TX_BUF_SIZE] = tmp[i];
      w->offset += chunk;
      uart_tx_pump();
    }

    uart_tx_pump();
    if(tx_r != tx_w)
      return; // Finish hardware TX before replying to synchronous write()

    int ret = (int)w->total;
    uint64 rcvid = w->rcvid;
    pop_writer(0);
    reply_status(rcvid, ret);

  next_writer:
    ;
  }
}

static void
console_rx_char(int c)
{
  if(c == CTRL('P')){
    procdump();
    return;
  }

  switch(c){
  case CTRL('U'): // Kill line
    while(rx_e != rx_w && rx_buf[(rx_e - 1) % INPUT_BUF_SIZE] != '\n'){
      rx_e--;
      cons_echo(BACKSPACE);
    }
    break;
  case CTRL('H'): // Backspace
  case '\x7f':    // Delete
    if(rx_e != rx_w){
      rx_e--;
      cons_echo(BACKSPACE);
    }
    break;
  default:
    if(c != 0 && rx_e - rx_r < INPUT_BUF_SIZE){
      c = (c == '\r') ? '\n' : c;
      cons_echo(c);
      rx_buf[rx_e++ % INPUT_BUF_SIZE] = (char)c;
      if(c == '\n' || c == CTRL('D') || rx_e - rx_r == INPUT_BUF_SIZE)
        rx_w = rx_e;
    }
    break;
  }
}

static void
handle_uart_irq(int recv_cap)
{
  int acked = 0;

  for(;;){
    (void)uart_read(ISR);

    int got_rx = 0;
    while(uart_read(LSR) & LSR_RX_READY){
      console_rx_char((int)uart_read(RHR));
      got_rx = 1;
    }

    uart_tx_pump();
    service_writers();
    if(got_rx)
      service_readers();
    uart_tx_pump();

    if(!acked){
      irq_ack(uart_irq, recv_cap);
      acked = 1;
    }

    // Re-check after irq_ack() so edge-triggered LoongArch UART0 never drops
    // bytes or TX-idle transitions arriving during the controller mask window.
    int rx_more = (uart_read(LSR) & LSR_RX_READY) != 0;
    int tx_more = (tx_r != tx_w) && ((uart_read(LSR) & LSR_TX_IDLE) != 0);
    if(!rx_more && !tx_more)
      break;
  }
}

int
main(int argc, char *argv[])
{
  if(argc < 2)
    exit(1);

  int recv_cap = atoi(argv[1]);
  struct dev_info info;
  if(devinfo(DEV_ID_UART0, &info) < 0)
    exit(2);

  uint64 va = dvmmap(info.pa, info.size);
  if(va == MAP_FAILED)
    exit(3);

  uart_regs = (volatile uchar *)va;
  uart_irq = info.irq;
  ier_tx_enabled = 0;

  // Drain any stale RX bytes and interrupt latch without touching LCR/FCR.
  uart_write(IER, 0x00);
  while(uart_read(LSR) & LSR_RX_READY)
    (void)uart_read(RHR);
  (void)uart_read(ISR);

  if(irq_bind(uart_irq, recv_cap, CONS_IRQ_BIT) != EIPC_OK)
    exit(4);
  if(irq_enable(uart_irq, recv_cap) != EIPC_OK)
    exit(5);

  uart_write(IER, IER_RX_ENABLE);

  // Process any byte that arrived in the window before IER was enabled.
  while(uart_read(LSR) & LSR_RX_READY)
    console_rx_char((int)uart_read(RHR));
  uart_tx_pump();

  struct ipc_request_msg req;
  while(ipc_recv(recv_cap, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if(req.notify & CONS_IRQ_BIT)
        handle_uart_irq(recv_cap);
      continue;
    }

    if(req.rcvid == 0)
      continue;

    if(req.tag == CONS_OP_PING){
      reply_status(req.rcvid, 0);
    } else if(req.tag == CONS_OP_READ){
      uint32 n = req.grant_len[0];
      if(n == 0){
        reply_status(req.rcvid, 0);
        continue;
      }
      if((req.grant_flags[0] & IPC_GRANT_W) == 0){
        reply_status(req.rcvid, EIPC_PERM);
        continue;
      }
      if(nreaders >= 16)
        prune_dead_readers();
      if(nreaders >= 16){
        reply_status(req.rcvid, -1);
        continue;
      }
      readers[nreaders].rcvid = req.rcvid;
      readers[nreaders].target = n;
      nreaders++;
      service_readers();
    } else if(req.tag == CONS_OP_WRITE){
      uint32 n = req.grant_len[0];
      if(n == 0){
        reply_status(req.rcvid, 0);
        continue;
      }
      if((req.grant_flags[0] & IPC_GRANT_R) == 0){
        reply_status(req.rcvid, EIPC_PERM);
        continue;
      }
      if(nwriters >= 16)
        prune_dead_writers();
      if(nwriters >= 16){
        reply_status(req.rcvid, -1);
        continue;
      }
      writers[nwriters].rcvid = req.rcvid;
      writers[nwriters].total = n;
      writers[nwriters].offset = 0;
      nwriters++;
      service_writers();
    } else {
      reply_status(req.rcvid, EIPC_INVAL);
    }
  }

  uart_write(IER, 0x00);
  irq_unbind(uart_irq, recv_cap);
  dvmunmap(va, info.size);
  ipc_close(recv_cap);
  exit(0);
}

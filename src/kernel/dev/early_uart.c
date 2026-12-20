// SPDX-License-Identifier: BSD-2-Clause
//
// Minimal polling-only NS16550A early UART driver for early boot output
// and kernel panic fallback.
//
// Invariants (TRAP-14):
//   - early_uart_init() configures 38.4K 8N1 + FIFO with interrupts disabled.
//   - early_uart_putc() / early_uart_puts() are TX-only, lock-free, and
//     interrupt-free: only poll LSR_TX_IDLE and write THR; never touch
//     RHR, IER, FCR, LCR, or ISR.

#include "types.h"
#include "riscv.h"
#include "defs.h"

#define EUART_THR            0         // transmit holding register (write)
#define EUART_IER            1         // interrupt enable register
#define EUART_FCR            2         // FIFO control register
#define EUART_FCR_ENABLE     (1 << 0)
#define EUART_FCR_CLEAR      (3 << 1)
#define EUART_LCR            3         // line control register
#define EUART_LCR_8N1        (3 << 0)
#define EUART_LCR_BAUD_LATCH (1 << 7)
#define EUART_LSR            5         // line status register
#define EUART_LSR_TX_IDLE    (1 << 5)  // THR empty

static inline volatile uchar *
euart_reg(uint reg)
{
  return (volatile uchar *)(hal_early_uart_base() + reg);
}

void
early_uart_init(void)
{
  *euart_reg(EUART_IER) = 0x00;
  *euart_reg(EUART_LCR) = EUART_LCR_BAUD_LATCH;
  *euart_reg(0) = 0x03;
  *euart_reg(1) = 0x00;
  *euart_reg(EUART_LCR) = EUART_LCR_8N1;
  *euart_reg(EUART_FCR) = EUART_FCR_ENABLE | EUART_FCR_CLEAR;
}

void
early_uart_putc(int c)
{
  while((*euart_reg(EUART_LSR) & EUART_LSR_TX_IDLE) == 0)
    ;
  *euart_reg(EUART_THR) = (uchar)c;
}

void
early_uart_puts(const char *s)
{
  if(s == 0)
    return;
  while(*s)
    early_uart_putc((uchar)*s++);
}

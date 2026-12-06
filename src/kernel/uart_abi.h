#ifndef _KERNEL_UART_ABI_H_
#define _KERNEL_UART_ABI_H_

// Raw 16550A byte-stream IPC protocol (consoled -> uartd)
#define UART_OP_PING       1
#define UART_OP_WRITE      2   // grant[0] (R): raw TX bytes
#define UART_OP_READ_POLL  3   // grant[0] (W): drain available RX bytes

#endif // _KERNEL_UART_ABI_H_

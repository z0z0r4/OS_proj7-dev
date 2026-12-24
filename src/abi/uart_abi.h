#ifndef _ABI_UART_ABI_H_
#define _ABI_UART_ABI_H_

// Process-local capability name for uartd endpoint
#define CAP_NAME_UARTD     "uartd"

// Raw 16550A byte-stream IPC protocol (consoled -> uartd)
#define UART_OP_PING       1
#define UART_OP_WRITE      2   // non-blocking; grant[0] (R): raw TX bytes (>0 queued, or UART_AGAIN)
#define UART_OP_READ_POLL  3   // non-blocking; grant[0] (W): drain available RX bytes

#define UART_AGAIN         (-2)

#endif // _ABI_UART_ABI_H_

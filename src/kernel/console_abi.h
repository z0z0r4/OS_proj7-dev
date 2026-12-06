#ifndef _KERNEL_CONSOLE_ABI_H_
#define _KERNEL_CONSOLE_ABI_H_

// Line-disciplined console IPC protocol (vfsd -> consoled)
#define CONSOLE_OP_PING       1
#define CONSOLE_OP_WRITE      2   // grant[0] (R): console output bytes
#define CONSOLE_OP_READ_POLL  3   // grant[0] (W): non-blocking line read (returns CONSOLE_AGAIN if empty)

#define CONSOLE_AGAIN        (-2)

// Async notification bit sent by uartd -> consoled when raw RX arrives
#define CONSOLE_NOTIFY_UART_RX (1ULL << 0)

#endif // _KERNEL_CONSOLE_ABI_H_

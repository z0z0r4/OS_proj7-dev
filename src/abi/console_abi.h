#ifndef _ABI_CONSOLE_ABI_H_
#define _ABI_CONSOLE_ABI_H_

// Process-local capability name for consoled endpoint
#define CAP_NAME_CONSOLED       "consoled"

// Line-disciplined console IPC protocol (vfsd -> consoled)
#define CONSOLE_OP_PING         1
#define CONSOLE_OP_WRITE        2   // grant[0] (R): console output bytes
#define CONSOLE_OP_READ_POLL    3   // data[0]=1 peeks without advancing; grant[0] (W): line read
#define CONSOLE_OP_READ_CONSUME 4   // data[0]=raw bytes to consume after caller copy succeeds

#define CONSOLE_AGAIN        (-2)

// Async notification bit sent by uartd -> consoled when raw RX arrives
#define CONSOLE_NOTIFY_UART_RX (1ULL << 0)

#endif // _ABI_CONSOLE_ABI_H_

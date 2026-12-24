#ifndef _KERNEL_IPC_H_
#define _KERNEL_IPC_H_

#include "param.h"

// IPC message wire format limits
#define IPC_MSG_WORDS   4           // Inline payload words (32 bytes)
#define NIPC_GRANTS     4           // Max call-scoped memory grants per RPC

// IPC error codes
#define EIPC_OK          0
#define EIPC_INVAL      (-1)        // Invalid argument, cap index, or pointer
#define EIPC_DEAD       (-2)        // Peer exited or endpoint closed
#define EIPC_INTR       (-3)        // Interrupted by kill()
#define EIPC_PERM       (-4)        // Insufficient capability rights
#define EIPC_NOSPACE    (-5)        // Out of endpoints or capability slots
#define EIPC_BUSY       (-6)        // Resource already bound or state busy
#define EIPC_TOPO       (-7)        // Blocked by process dependency topology tier order
#define EIPC_NOENT      (-8)        // Named capability not found in process table

// Conventional process-local label for a daemon's own CAP_R slot
#define CAP_NAME_SELF   "self"

// Asynchronous notification tag bit (placed in ipc_msg.tag)
#define IPC_TAG_NOTIFY   (1ULL << 63)

// Kernel-delivered notification bit signalling completed AsyncCall items
#define IPC_NOTIFY_ASYNC (1ULL << 63)

// Capability access rights
#define CAP_R           (1U << 0)   // Exclusive receive right (at most 1 per endpoint; non-inheritable)
#define CAP_W           (1U << 1)   // Can perform synchronous send / call / call_grant
#define CAP_GRANT_R     (1U << 2)   // Control-plane: mint/grant CAP_R / CAP_GRANT_R (non-inheritable)
#define CAP_GRANT_W     (1U << 3)   // Control-plane: mint/grant CAP_W / CAP_N / CAP_GRANT_W (keeps port open)
#define CAP_N           (1U << 4)   // Can send non-blocking async ipc_notify only
#define CAP_ALL         (CAP_R | CAP_W | CAP_N | CAP_GRANT_R | CAP_GRANT_W)

// Call-scoped memory grant access flags
#define IPC_GRANT_NONE  0U
#define IPC_GRANT_R     (1U << 0)   // Callee may read caller's granted window
#define IPC_GRANT_W     (1U << 1)   // Callee may write caller's granted window
#define IPC_GRANT_ALL   (IPC_GRANT_R | IPC_GRANT_W)

// Cross-address-space copy directions for ipc_grant_copy()
#define IPC_GRANT_TO_CALLER   0     // Server buffer -> caller grant[slot] + offset
#define IPC_GRANT_FROM_CALLER 1     // Caller grant[slot] + offset -> server buffer

// Caller-supplied memory grant descriptor for ipc_call_grant()
struct ipc_grant {
  uint64 va;                        // Caller virtual address (never exposed to server)
  uint32 len;                       // Byte length of granted window
  uint16 flags;                     // Bitmask of IPC_GRANT_R | IPC_GRANT_W
};

// Standard fixed-size IPC request / notification message (ipc_send / ipc_recv / ipc_call / ipc_call_grant)
struct ipc_request_msg {
  uint64 tag;                       // Opcode / message type (or IPC_TAG_NOTIFY)
  uint64 badge;                     // Kernel-stamped sender badge (0 on notify)
  uint64 notify;                    // Kernel-stamped async notification bitmask (0 on sync msg)
  uint64 rcvid;                     // Kernel-stamped reply ID (>0 on ipc_call*, 0 on send/notify)
  uint64 data[IPC_MSG_WORDS];       // Inline message words
  uint32 grant_len[NIPC_GRANTS];    // Kernel-stamped byte lengths of granted windows
  uint16 grant_flags[NIPC_GRANTS];  // Kernel-stamped rights (IPC_GRANT_R | IPC_GRANT_W) per slot
  int    sender_pid;                // Kernel-stamped sender PID (0 on notify / kernel hook)
};

// Standard fixed-size IPC reply message (ipc_reply / ipc_call resp)
struct ipc_reply_msg {
  int    status;                    // Service reply status (0 on success, <0 on error)
  uint64 data[IPC_MSG_WORDS];       // Inline reply words
};

// Fixed-size AsyncCall completion record reaped via ipc_areap()
struct ipc_async_done {
  uint64               cookie;      // Caller-supplied correlation identifier
  int                  ipc_ret;     // EIPC_OK (0) or EIPC_DEAD (-2)
  int                  reserved;    // Zero padding
  struct ipc_reply_msg reply;       // Service reply (valid when ipc_ret == EIPC_OK)
};

_Static_assert(sizeof(struct ipc_grant) == 16, "ipc_grant must be 16 bytes");
_Static_assert(sizeof(struct ipc_request_msg) == 96, "ipc_request_msg must be 96 bytes");
_Static_assert(sizeof(struct ipc_reply_msg) == 40, "ipc_reply_msg must be 40 bytes");
_Static_assert(sizeof(struct ipc_async_done) == 56, "ipc_async_done must be 56 bytes");

struct ipc_endpoint;

// Per-process capability table entry
struct ipc_cap {
  int used;
  uint32 rights;                    // Bitmask of CAP_R | CAP_W | CAP_N | CAP_GRANT_R | CAP_GRANT_W
  uint64 badge;                     // Unforgeable token stamped on outgoing msgs
  struct ipc_endpoint *ep;
  char name[NCAPNAME];              // Process-local NUL-terminated label ("" if unnamed)
};

#endif // _KERNEL_IPC_H_

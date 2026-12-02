#ifndef _KERNEL_IPC_H_
#define _KERNEL_IPC_H_

// Per-process and system-wide IPC limits
#define NOIPC           16          // Max IPC capabilities per process
#define NIPC_EP         64          // Max active IPC endpoints system-wide
#define IPC_MSG_WORDS   4           // Inline payload words (32 bytes)
#define NIPC_GRANTS     4           // Max call-scoped memory grants per RPC
#define IPC_REPLY_SHIFT 4
#define NIPC_REPLY      (1 << IPC_REPLY_SHIFT) // Max pending callers per server (16)
#define IPC_REPLY_MASK  (NIPC_REPLY - 1)

// IPC error codes
#define EIPC_OK          0
#define EIPC_INVAL      (-1)        // Invalid argument, cap index, or pointer
#define EIPC_DEAD       (-2)        // Peer exited or endpoint closed
#define EIPC_INTR       (-3)        // Interrupted by kill()
#define EIPC_PERM       (-4)        // Insufficient capability rights
#define EIPC_NOSPACE    (-5)        // Out of endpoints or capability slots
#define EIPC_BUSY       (-6)        // Resource already bound or state busy

// Asynchronous notification tag bit (placed in ipc_msg.tag)
#define IPC_TAG_NOTIFY  (1ULL << 63)

// Capability access rights
#define CAP_R           (1U << 0)   // Can receive messages / notifications
#define CAP_W           (1U << 1)   // Can send / call / notify
#define CAP_GRANT       (1U << 2)   // Can mint derived capabilities
#define CAP_ALL         (CAP_R | CAP_W | CAP_GRANT)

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
  uint16 _pad;                      // Explicit alignment padding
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
};

// Standard fixed-size IPC reply message (ipc_reply / ipc_call resp)
struct ipc_reply_msg {
  int    status;                    // Service reply status (0 on success, <0 on error)
  int    _pad;                      // Explicit alignment padding
  uint64 data[IPC_MSG_WORDS];       // Inline reply words
};

_Static_assert(sizeof(struct ipc_grant) == 16, "ipc_grant must be 16 bytes");
_Static_assert(sizeof(struct ipc_request_msg) == 88, "ipc_request_msg must be 88 bytes");
_Static_assert(sizeof(struct ipc_reply_msg) == 40, "ipc_reply_msg must be 40 bytes");

struct proc;
struct ipc_endpoint;

// Per-process pending reply slot (server side)
struct ipc_reply_slot {
  int used;
  uint64 gen;                       // Monotonic generation counter (prevents rcvid ABA)
  struct proc *caller;              // Client blocked in BLOCKED_REPLY
};

// Per-process capability table entry
struct ipc_cap {
  int used;
  uint32 rights;                    // Bitmask of CAP_R | CAP_W | CAP_GRANT
  uint64 badge;                     // Unforgeable token stamped on outgoing msgs
  struct ipc_endpoint *ep;
};

#endif // _KERNEL_IPC_H_

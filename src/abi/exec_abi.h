#ifndef _ABI_EXEC_ABI_H_
#define _ABI_EXEC_ABI_H_

// Abstract user-space ELF byte-stream loader protocol (kernel exec -> loader).
//
// Keeps the microkernel completely free of VFS, directory, mount, or inode
// semantics: the kernel passes only the executing process PID and opaque
// program string, then streams raw ELF bytes into the new page table.
//
// Security contract:
//   - Only kernel-originated RPCs (stamped with req.sender_pid == 0 by
//     ipc_kcall / ipc_kcall_grant) are accepted by the loader service.
//
// Message layouts:
//   EXEC_OP_OPEN  : req.data[0] = executing process PID
//                   grant[0] (R): NUL-terminated program name
//                   resp.status = loader handle slot (>= 0) or < 0 on error
//                   resp.data[0] = handle generation token
//   EXEC_OP_READ  : req.data[0] = slot, data[1] = gen,
//                   data[2] = byte offset, data[3] = byte length
//                   grant[0] (W): destination buffer (>= length bytes)
//                   resp.status = bytes read (>= 0) or < 0 on error
//   EXEC_OP_CLOSE : req.data[0] = slot, data[1] = gen
//                   resp.status = 0
#define EXEC_OP_OPEN   200
#define EXEC_OP_READ   201
#define EXEC_OP_CLOSE  202

#endif // _ABI_EXEC_ABI_H_

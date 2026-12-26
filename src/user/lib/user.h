#define SBRK_ERROR ((char *)-1)

// User-space exec vector and pathname limits
#define MAXARG         32
#define MAXENV         32
#define MAXPATH       512

struct stat;
struct ipc_grant;
struct ipc_request_msg;
struct ipc_reply_msg;
struct ipc_async_done;
struct dev_info;
struct pm_cap_spec;
struct pm_proc_info;
struct proc_exit_event;
struct proc_exec_commit;
struct proc_priv;

// standard process, file, and system operations (routed via procd / vfsd / local traps)
int fork(void);
int proc_fork_cfg(int flags, int tier, const struct pm_cap_spec *caps, int ncaps);
int exit(int) __attribute__((noreturn));
int wait(int*);
int pipe(int*);
int write(int, const void*, int);
int read(int, void*, int);
int close(int);
int kill(int);
int exec(const char*, char**);
int execve(const char*, char**, char**);
int execvp(const char*, char**);
int open(const char*, int);
int mknod(const char*, short, short);
int unlink(const char*);
int fstat(int fd, struct stat*);
int link(const char*, const char*);
int mkdir(const char*);
int chdir(const char*);
int dup(int);
int getpid(void);
int findpid(const char *name);
int proclist(struct pm_proc_info *out, int max_n);
int mount(const char*, const char*, int);
int umount(const char*);
int fsck(const char*, int);
int getdents(int, void*, int);
char* sys_sbrk(int,int);
int pause(int);
int uptime(void);

// microkernel IPC system calls
int ipc_ep_create(void);
int ipc_cap_mint(int cap, uint32 rights, uint64 badge);
int ipc_close(int cap);
int ipc_cap_set_name(int cap, const char *name);
int ipc_cap_get_name(int cap, char *buf, int len);
int ipc_cap_find(const char *name);
int ipc_send(int cap, const struct ipc_request_msg *msg);
int ipc_recv(int cap, struct ipc_request_msg *msg);
int ipc_call(int cap, const struct ipc_request_msg *req, struct ipc_reply_msg *resp);
int ipc_call_grant(int cap, const struct ipc_request_msg *req, struct ipc_reply_msg *resp,
                   const struct ipc_grant *grants, int ngrants);
int ipc_grant_copy(uint64 rcvid, int slot, int dir, uint64 offset, void *srv_va, uint64 len);
int ipc_cap_grant(uint64 src_rcvid, int pid, int src_cap, uint32 rights, uint64 badge, const char *name);
int ipc_reply(uint64 rcvid, const struct ipc_reply_msg *reply);
int ipc_reply_recv(int recv_cap, uint64 rcvid, const struct ipc_reply_msg *reply, struct ipc_request_msg *next_req);
int ipc_notify(int cap, uint64 bits);
int ipc_acall(int target_cap, int reply_cap, uint64 cookie,
              const struct ipc_request_msg *req,
              const struct ipc_grant *grants, int ngrants);
int ipc_areap(int reply_cap, struct ipc_async_done *out, int max_n);

static inline int
ipc_grant_write(uint64 rcvid, int slot, uint64 dst_off, const void *src, uint64 len)
{
  return ipc_grant_copy(rcvid, slot, 0, dst_off, (void *)src, len);
}

static inline int
ipc_grant_read(uint64 rcvid, int slot, void *dst, uint64 src_off, uint64 len)
{
  return ipc_grant_copy(rcvid, slot, 1, src_off, dst, len);
}

// user-space IRQ routing system calls (irq.c)
int irq_bind(int irq, int cap, uint64 bit);
int irq_unbind(int irq, int cap);
int irq_enable(int irq, int cap);
int irq_disable(int irq, int cap);
int irq_ack(int irq, int cap);

// Full I/O + memory ordering fence for user-space MMIO/DMA drivers.
#ifndef _IO_FENCE_DEFINED
#define _IO_FENCE_DEFINED
static inline void
io_fence(void)
{
#ifdef ARCH_LOONGARCH
  asm volatile("dbar 0" ::: "memory");
#else
  asm volatile("fence iorw, iorw" ::: "memory");
#endif
}
#endif

// user-space device MMIO mapping, pinned physical memory & privileged task/PM control
uint64 dvmmap(uint64 pa, uint64 size);
int dvmunmap(uint64 va, uint64 size);
uint64 pmem_alloc(uint64 npages, uint64 *pas_out);
int pmem_free(uint64 va, uint64 npages);
int devinfo(int dev_id, struct dev_info *out);
int fork_frozen(uint64 rcvid, int flags);
int proc_create(void);
int proc_resume(int pid, const struct proc_exec_commit *commit);
int proc_abort(int pid);
int proc_kill(int pid);
int pm_bind(int cap, uint64 bit);
int proc_reap(struct proc_exit_event *out, int max_n);
int proc_set_tier(int pid, int tier);
int proc_set_priv(int pid, const struct proc_priv *priv);
int proc_vm_reset(uint64 rcvid);
int proc_vm_alloc(int pid, uint64 va, uint64 memsz, uint32 flags);
int proc_vm_write(int pid, uint64 dst_va, const void *src, uint64 len);

// ulib.c & env.c
extern char **environ;
int vfs_cap(void);
int procd_cap(void);
char* getenv(const char*);
int setenv(const char*, const char*, int);
int unsetenv(const char*);
int stat(const char*, struct stat*);
char* strcpy(char*, const char*);
void *memmove(void*, const void*, int);
char* strchr(const char*, char c);
int strcmp(const char*, const char*);
char* gets(char*, int max);
uint strlen(const char*);
void* memset(void*, int, uint);
int atoi(const char*);
int memcmp(const void *, const void *, uint);
void *memcpy(void *, const void *, uint);
char* sbrk(int);
char* sbrklazy(int);

// printf.c
void fprintf(int, const char*, ...) __attribute__ ((format (printf, 2, 3)));
void printf(const char*, ...) __attribute__ ((format (printf, 1, 2)));

// umalloc.c
void* malloc(uint);
void free(void*);

struct buf;
struct context;
struct file;
struct inode;
struct mount;
struct pipe;
struct proc;
struct spinlock;
struct sleeplock;
struct stat;
struct superblock;
struct ipc_endpoint;
struct ipc_request_msg;
struct ipc_reply_msg;
struct ipc_grant;
struct initramfs_entry;
struct dev_info;

// initramfs.c
void            initramfsinit(void);
int             initramfs_lookup(const char*, struct initramfs_entry*);

// bio.c
void            binit(void);
struct buf*     bread(uint, uint);
void            brelse(struct buf*);
void            bwrite(struct buf*);
void            bpin(struct buf*);
void            bunpin(struct buf*);

// block.c
int             block_read_bytes(uint, uint, uchar*, uint);
int             block_write_bytes(uint, uint, uchar*, uint);

// hal.c
void            hal_disk_init(void);
void            hal_disk_rw(struct buf*, int);
void            hal_intr_init(void);
void            hal_intr_inithart(void);
uint64          hal_irq_claim(void);
void            hal_irq_complete(uint64);
void            hal_irq_enable(int);
void            hal_irq_disable(int);
void            hal_irq_mask_pending(int);
void            hal_irq_complete_on_hart(int, int, int);
void            hal_send_ipi(int);
void            hal_boot_secondary(void);
uint64          hal_early_uart_base(void);

// LoongArch platform helpers.
void            apicinit(void);
void            apic_enable_irq(int);
void            apic_disable_irq(int);
void            apic_complete(uint64);
uint64          extioi_claim(void);
void            extioi_complete(uint64);
void            extioi_enable_irq(int);
void            extioi_disable_irq(int);
void            extioiinit(void);

// cons_proxy.c
void            cons_proxy_init(void);

// early_uart.c
void            early_uart_init(void);
void            early_uart_putc(int);
void            early_uart_puts(const char*);

// exec.c
int             kexec(char*, char**);

// file.c
struct file*    filealloc(void);
void            fileclose(struct file*);
struct file*    filedup(struct file*);
void            fileinit(void);
int             fileread(struct file*, uint64, int n);
int             filestat(struct file*, uint64 addr);
int             filewrite(struct file*, uint64, int n);

// fs.c
void            fsinit(int);
int             dirlink(struct inode*, char*, uint);
struct inode*   dirlookup(struct inode*, char*, uint*);
struct inode*   ialloc(uint, short);
struct inode*   iget(uint, uint);
struct inode*   idup(struct inode*);
void            iinit();
void            ilock(struct inode*);
void            iput(struct inode*);
void            iunhash(struct inode*);
void            iunlock(struct inode*);
void            iunlockput(struct inode*);
void            iupdate(struct inode*);
int             namecmp(const char*, const char*);
struct inode*   namei(char*);
struct inode*   nameiparent(char*, char*);
int             readi(struct inode*, int, uint64, uint, uint);
void            stati(struct inode*, struct stat*);
int             writei(struct inode*, int, uint64, uint, uint);
void            itrunc(struct inode*);
void            ireclaim(int);
int             vfs_mount_busy(struct mount*);

// vfs.c
void            vfsinit(void);
void            vfs_init_inode(struct inode*);
int             vfs_mount(char*, char*, int);
int             vfs_umount(char*);
struct mount*   vfs_mountpoint(struct inode*);
struct inode*   vfs_mounted_root(struct inode*);
struct inode*   vfs_lookup(struct inode*, char*);
struct inode*   vfs_create(struct inode*, char*, short, short, short);
int             vfs_unlink(struct inode*, char*);
int             vfs_link(struct inode*, struct inode*, char*);
int             vfs_readi(struct inode*, int, uint64, uint, uint);
int             vfs_readdir(struct inode*, int, uint64, uint*, uint);
int             vfs_writei(struct inode*, int, uint64, uint, uint);
void            vfs_stati(struct inode*, struct stat*);
void            vfs_itrunc(struct inode*);

// ext2.c
struct fs_ops*  ext2_get_fs_ops(void);

// fat32.c
struct fs_ops*  fat32_get_fs_ops(void);

// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
int             kref_inc(void *);
int             kref_get(void *);

// log.c
void            initlog(int, struct superblock*);
void            log_write(struct buf*);
void            begin_op(void);
void            end_op(void);

// pipe.c
int             pipealloc(struct file**, struct file**);
void            pipeclose(struct pipe*, int);
int             piperead(struct pipe*, uint64, int);
int             pipewrite(struct pipe*, uint64, int);

// printf.c
int             printf(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            panic(char*) __attribute__((noreturn));
void            printfinit(void);

// proc.c
int             cpuid(void);
void            kexit(int);
int             kfork(void);
int             kfork_service(int, int);
int             growproc(int);
void            proc_mapstacks(pagetable_t);
pagetable_t     proc_pagetable(struct proc *);
void            proc_freepagetable(pagetable_t, uint64);
int             kkill(int);
int             killed(struct proc*);
void            setkilled(struct proc*);
struct cpu*     mycpu(void);
struct proc*    myproc();
void            procinit(void);
void            scheduler(void) __attribute__((noreturn));
void            sched(void);
void            sleep(void*, struct spinlock*);
void            userinit(void);
int             kwait(uint64);
void            wakeup(void*);
void            wakeup_idle_cpus(void);
void            yield(void);
int             either_copyout(int user_dst, uint64 dst, void *src, uint64 len);
int             either_copyin(void *dst, int user_src, uint64 src, uint64 len);
void            procdump(void);

// swtch.S
void            swtch(struct context*, struct context*);

// spinlock.c
void            acquire(struct spinlock*);
int             try_acquire(struct spinlock*);
int             holding(struct spinlock*);
void            initlock(struct spinlock*, char*);
void            release(struct spinlock*);
void            push_off(void);
void            pop_off(void);

// sleeplock.c
void            acquiresleep(struct sleeplock*);
void            releasesleep(struct sleeplock*);
int             holdingsleep(struct sleeplock*);
void            initsleeplock(struct sleeplock*, char*);

// string.c
int             memcmp(const void*, const void*, uint);
void*           memmove(void*, const void*, uint);
void*           memset(void*, int, uint);
char*           safestrcpy(char*, const char*, int);
int             strlen(const char*);
int             strncmp(const char*, const char*, uint);
char*           strncpy(char*, const char*, int);

// syscall.c
void            argint(int, int*);
int             argstr(int, char*, int);
void            argaddr(int, uint64 *);
int             fetchstr(uint64, char*, int);
int             fetchaddr(uint64, uint64*);
void            syscall();

// trap.c
extern uint     ticks;
void            trapinit(void);
void            trapinithart(void);
extern struct spinlock tickslock;
void            prepare_return(void);

// vm.c
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, uint64);
int             mappages(pagetable_t, uint64, uint64, uint64, uint64);
pagetable_t     uvmcreate(void);
uint64          uvmalloc(pagetable_t, uint64, uint64, uint64);
uint64          uvmdealloc(pagetable_t, uint64, uint64);
int             uvmcopy(pagetable_t, pagetable_t, uint64);
void            uvmfree(pagetable_t, uint64);
void            uvmunmap(pagetable_t, uint64, uint64, int);
void            uvmclear(pagetable_t, uint64);
pte_t *         walk(pagetable_t, uint64, int);
uint64          walkaddr(pagetable_t, uint64);
int             copyout(pagetable_t, uint64, char *, uint64);
int             copyin(pagetable_t, char *, uint64, uint64);
int             copyinstr(pagetable_t, char *, uint64, uint64);
int             ismapped(pagetable_t, uint64);
uint64          vmfault(pagetable_t, uint64, int);
uint64          vmfault_proc(struct proc *, uint64, int);
uint64          cow_alloc(pagetable_t, uint64);
int             uvm_copy_between(struct proc *, uint64, struct proc *, uint64, uint64);
int             uvmmap_dev(pagetable_t, uint64, uint64, uint64);

// plic.c
void            plicinit(void);
void            plicinithart(void);
void            plic_enable_irq(int);
void            plic_disable_irq(int);
int             plic_claim(void);
void            plic_complete(int);
void            plic_complete_on_hart(int, int);

// virtio_disk.c
void            virtio_disk_init(void);
void            virtio_disk_rw(struct buf *, int);
void            virtio_disk_intr(void);
int             virtio_disk_pending(void);
void            virtio_disk_watchdog(void);

// ipc.c
void            ipcinit(void);
void            ipc_proc_init(struct proc *);
void            ipc_proc_fork(struct proc *, struct proc *);
int             ipc_proc_fork_slot(struct proc *, struct proc *, int);
int             ipc_cap_check(struct proc *, int, uint32);
void            ipc_proc_exit(struct proc *);
void            ipc_proc_kill(struct proc *, int);
int             ipc_cap_resolve(struct proc *, int, uint32, struct ipc_endpoint **, uint64 *, uint64 *);
int             ipc_ep_attach_source(struct ipc_endpoint *, uint64);
void            ipc_ep_detach_source(struct ipc_endpoint *);
void            ipc_ep_notify(struct ipc_endpoint *, uint64);
int             ipc_cap_retain_send(struct proc *, int, struct ipc_endpoint **, uint64 *, uint64 *);
int             ipc_ep_retain_send(struct ipc_endpoint *, uint64);
void            ipc_ep_release_send(struct ipc_endpoint *);
int             ipc_kcall(struct ipc_endpoint *, uint64, uint64, const struct ipc_request_msg *, struct ipc_reply_msg *);
int             ipc_kcall_grant(struct ipc_endpoint *, uint64, uint64, const struct ipc_request_msg *, struct ipc_reply_msg *, const struct ipc_grant *, int);

// irq.c
void            irqinit(void);
int             irq_dispatch(int);
void            irq_unbind_ep(struct ipc_endpoint *, uint64);
int             irq_is_owner(int, struct proc *);
int             irq_route_bound(int);
int             irq_authority_grant(struct proc *, int);
void            irq_authority_release(struct proc *);
int             proc_irq_authorized(struct proc *, int);

// devmap.c
void            devmap_init(struct proc *);
void            devmap_cleanup(struct proc *, pagetable_t);
int             hal_dev_mmio_allowed(uint64, uint64);
int             hal_dev_info(int, struct dev_info *);

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x)/sizeof((x)[0]))

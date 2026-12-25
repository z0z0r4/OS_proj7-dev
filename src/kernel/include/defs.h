struct context;
struct proc;
struct spinlock;
struct ipc_endpoint;
struct ipc_request_msg;
struct ipc_reply_msg;
struct initramfs_entry;
struct dev_info;

// initramfs.c
void            initramfsinit(void);
int             initramfs_lookup(const char*, struct initramfs_entry*);

// hal.c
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

// early_uart.c
void            early_uart_init(void);
void            early_uart_putc(int);
void            early_uart_puts(const char*);

// exec.c
int             kexec_boot(char*, char**);

// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
int             kref_inc(void *);
int             kref_get(void *);

// printf.c
int             printf(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            panic(char*) __attribute__((noreturn));
void            printfinit(void);

// proc.c
int             cpuid(void);
void            kexit(int);
int             kfork_frozen(uint64, int);
int             kproc_resume(int);
struct proc*    proc_find_frozen_owned(struct proc*, int);
int             kproc_set_tier(int, int);
int             kproc_get_tier(void);
int             pm_authorized(struct proc*);
int             is_pm_owner(struct proc*);
int             pm_grant_pid(int);
int             pm_bind_ep(int, uint64);
void            pm_unbind_ep(struct ipc_endpoint*, uint64);
int             kproc_reap(uint64, int);
int             kproc_ctl(int, int);
int             kproc_vm_reset(uint64);
int             kproc_vm_alloc(uint64, uint64, uint64, uint32);
int             kproc_vm_write(uint64, uint64, uint64, uint64);
int             kproc_exec_finish(uint64, uint64);
int             kproc_exec_abort(uint64);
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
void            sched_set_next(struct proc*);
void            sleep(void*, struct spinlock*);
void            userinit(void);
void            wakeup(void*);
void            wakeup_idle_cpus(void);
void            wakeup_one_idle_cpu(void);
void            wakeup_n_idle_cpus(int);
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
void            syscall(struct proc*);

// trap.c
extern uint     ticks;
void            trapinit(void);
void            trapinithart(void);
extern struct spinlock tickslock;
void            trapframe_init_kernel(struct proc*);
uint32          prepare_return(struct proc*);

// vm.c / uvm.c
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, uint64);
int             mappages(pagetable_t, uint64, uint64, uint64, uint64);
void            freewalk(pagetable_t);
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
uint64          cow_alloc_proc(struct proc *, uint64);
uint64          uvm_alloc_mm_gen(void);
void            uvm_invalidate_proc_slot(struct proc *);
uint32          uvm_prepare_user_asid(struct proc *);
void            uvm_tlb_flush_local_proc(struct proc *, uint64);
void            uvm_tlb_flush_local_all_proc(struct proc *);
void            uvm_notify_exec_map(pagetable_t);
void            uvm_reset_user(struct proc *);
int             uvm_write_exec(struct proc *, uint64, struct proc *, uint64, uint64);
int             uvm_copy_between(struct proc *, uint64, struct proc *, uint64, uint64);
int             uvmmap_dev(pagetable_t, uint64, uint64, uint64);
int             uvmmap_dma_page(pagetable_t, uint64, uint64);

// plic.c
void            plicinit(void);
void            plicinithart(void);
void            plic_enable_irq(int);
void            plic_disable_irq(int);
int             plic_claim(void);
void            plic_complete(int);
void            plic_complete_on_hart(int, int);

// ipc.c
void            ipcinit(void);
void            ipc_proc_init(struct proc *);
void            ipc_proc_fork(struct proc *, struct proc *, int);
void            ipc_proc_clear_image(struct proc *);
void            ipc_proc_close_caps(struct proc *);
void            ipc_proc_kill(struct proc *, int);
int             ipc_cap_resolve(struct proc *, int, uint32, struct ipc_endpoint **, uint64 *, uint64 *);
int             ipc_ep_epoch_alive(struct ipc_endpoint *, uint64);
int             ipc_ep_attach_ksource(struct ipc_endpoint *, uint64);
void            ipc_ep_detach_ksource(struct ipc_endpoint *, uint64);
void            ipc_ep_notify(struct ipc_endpoint *, uint64, uint64);
int             ipc_resolve_sync_caller(struct proc *, uint64, struct proc **, uint64 *);

// irq.c
void            irqinit(void);
int             irq_dispatch(int);
void            irq_unbind_ep(struct ipc_endpoint *, uint64);
int             irq_route_bound(int);
int             irq_authority_grant(struct proc *, int);
int             irq_grant_pid(int, int);
void            irq_authority_release(struct proc *);
void            irq_proc_exit(struct proc *);
int             proc_irq_authorized(struct proc *, int);

// devmap.c
void            devmapinit(void);
void            devmap_init(struct proc *);
void            devmap_cleanup(struct proc *, pagetable_t);
void            devmap_exit_cleanup(struct proc *);
int             dev_grant_pid(int, int);
int             proc_dev_authorized(struct proc *, int);
int             hal_dev_mmio_allowed(uint64, uint64);
int             hal_dev_info(int, struct dev_info *);

// pmem.c
void            pmeminit(void);
void            pmem_init(struct proc *);
void            pmem_cleanup(struct proc *, pagetable_t);
uint64          hal_kva_to_bus_pa(void *);
int             hal_dev_quiesce_dma(void);

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x)/sizeof((x)[0]))

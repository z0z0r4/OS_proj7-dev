#define NPROC_SVC     8  // reserved process slots for microkernel services
#define NPROC_USER   64  // maximum number of ordinary user processes
#define NPROC        (NPROC_SVC + NPROC_USER)  // total process table slots
#define NCPU          8  // maximum number of CPUs
#define MAXARG       32  // max exec arguments
#define MAXPATH      128 // maximum program/argument path length
#define USERSTACK    1   // user stack pages

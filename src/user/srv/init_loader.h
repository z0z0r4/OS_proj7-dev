// SPDX-License-Identifier: BSD-2-Clause
//
// User-space SVR4 `newc` CPIO archive index and cold ELF64 task loader for init.
//

#ifndef _USER_SRV_INIT_LOADER_H_
#define _USER_SRV_INIT_LOADER_H_

#include "kernel/include/types.h"
#include "abi/pm_abi.h"

int init_archive_init(void);
int init_archive_has(const char *name);
int init_load_service(int pid, const char *name, char **sargv,
                      struct proc_exec_commit *cm_out);

#endif // _USER_SRV_INIT_LOADER_H_

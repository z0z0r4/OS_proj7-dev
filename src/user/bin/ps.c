// SPDX-License-Identifier: BSD-2-Clause
//
// ps: Query and display resident microkernel services and user processes
// from procd via proclist() (`ps` for all tasks, `ps -s` for services only).
//

#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/stat.h"
#include "abi/pm_abi.h"
#include "user/lib/user.h"

static struct pm_proc_info infos[NPROC];

static const char *
state_label(uint16 st)
{
  switch(st){
  case PM_STATE_LIVE:
    return "live  ";
  case PM_STATE_WAIT:
    return "wait  ";
  case PM_STATE_EXITING:
    return "exit  ";
  case PM_STATE_ZOMBIE:
    return "zombie";
  default:
    return "???   ";
  }
}

static void
print_padded_int(int v, int width)
{
  char buf[16];
  int n = 0;
  int neg = 0;
  uint uv;

  if(v < 0){
    neg = 1;
    uv = (uint)(-(v + 1)) + 1U;
  } else {
    uv = (uint)v;
  }
  do {
    buf[n++] = '0' + (uv % 10U);
    uv /= 10U;
  } while(uv > 0);
  if(neg)
    buf[n++] = '-';

  for(int i = n - 1; i >= 0; i--)
    write(1, &buf[i], 1);
  for(int pad = n; pad < width; pad++)
    write(1, " ", 1);
}

int
main(int argc, char *argv[])
{
  int svc_only = 0;

  if(argc == 2 && strcmp(argv[1], "-s") == 0){
    svc_only = 1;
  } else if(argc != 1){
    fprintf(2, "usage: ps [-s]\n");
    exit(1);
  }

  int n = proclist(infos, NPROC);
  if(n < 0){
    fprintf(2, "ps: proclist failed\n");
    exit(1);
  }

  printf("PID   PPID  ROLE  TIER  STATE   NAME\n");
  for(int i = 0; i < n; i++){
    int is_svc = (infos[i].flags & PM_INFO_SVC) != 0;
    if(svc_only && !is_svc)
      continue;

    print_padded_int(infos[i].pid, 6);
    print_padded_int(infos[i].ppid, 6);
    printf("%s  ", is_svc ? "svc " : "user");
    print_padded_int(infos[i].tier, 6);
    printf("%s  %s\n", state_label(infos[i].state), infos[i].name);
  }

  exit(0);
}

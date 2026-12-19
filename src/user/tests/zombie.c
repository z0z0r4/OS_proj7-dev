// Create a zombie process that
// must be reparented at exit.

#include "kernel/include/types.h"
#include "include/stat.h"
#include "user/lib/user.h"

int
main(void)
{
  if(fork() > 0)
    pause(5);  // Let child exit before parent.
  exit(0);
}

#ifndef _INCLUDE_FILE_H_
#define _INCLUDE_FILE_H_

#define major(dev)  ((dev) >> 16 & 0xFFFF)
#define minor(dev)  ((dev) & 0xFFFF)
#define mkdev(m,n)  ((uint)((m)<<16| (n)))

#define CONSOLE 1

#endif // _INCLUDE_FILE_H_

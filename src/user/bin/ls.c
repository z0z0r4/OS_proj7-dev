#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "include/stat.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "include/fcntl.h"

#define LS_COL_WIDTH 14

static char dent_buf[1024];

char*
fmtname(char *path)
{
  static char buf[LS_COL_WIDTH + 1];
  char *p;

  // Find first character after last slash.
  for(p = path + strlen(path); p >= path && *p != '/'; p--)
    ;
  p++;

  // Return blank-padded name for short entries, full name for longer entries.
  uint len = strlen(p);
  if(len >= LS_COL_WIDTH)
    return p;
  memmove(buf, p, len);
  memset(buf + len, ' ', LS_COL_WIDTH - len);
  buf[LS_COL_WIDTH] = '\0';
  return buf;
}

void
ls(char *path)
{
  char buf[MAXPATH], *p;
  int fd;
  struct stat st;

  if((fd = open(path, O_RDONLY)) < 0){
    fprintf(2, "ls: cannot open %s\n", path);
    return;
  }

  if(fstat(fd, &st) < 0){
    fprintf(2, "ls: cannot stat %s\n", path);
    close(fd);
    return;
  }

  switch(st.type){
  case T_DEVICE:
  case T_FILE:
    printf("%s %d %lu %d\n", fmtname(path), st.type, st.ino, (int)st.size);
    break;

  case T_DIR: {
    uint plen = strlen(path);
    if(plen + 2 >= sizeof(buf)){
      printf("ls: path too long\n");
      break;
    }
    strcpy(buf, path);
    p = buf + plen;
    *p++ = '/';

    int n;
    while((n = getdents(fd, dent_buf, sizeof(dent_buf))) > 0){
      int pos = 0;
      while(pos + (int)FS_DIRENT_HDR_SIZE <= n){
        struct fs_dirent *de = (struct fs_dirent *)(dent_buf + pos);
        if(de->reclen < FS_DIRENT_HDR_SIZE || pos + de->reclen > n)
          break;
        if(de->ino != 0 && de->namelen > 0){
          if(plen + 1 + de->namelen + 1 > sizeof(buf)){
            printf("ls: path too long\n");
          } else {
            memmove(p, de->name, de->namelen);
            p[de->namelen] = '\0';
            if(stat(buf, &st) < 0){
              printf("ls: cannot stat %s\n", buf);
            } else {
              printf("%s %d %lu %d\n", fmtname(buf), st.type, st.ino, (int)st.size);
            }
          }
        }
        pos += de->reclen;
      }
    }
    break;
  }
  }
  close(fd);
}

int
main(int argc, char *argv[])
{
  int i;

  if(argc < 2){
    ls(".");
    exit(0);
  }
  for(i = 1; i < argc; i++)
    ls(argv[i]);
  exit(0);
}

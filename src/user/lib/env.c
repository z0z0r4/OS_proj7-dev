#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "user/lib/user.h"

static char **env_heap;
static int env_cap;
static int env_count;

static int
env_name_valid(const char *name)
{
  if(name == 0 || name[0] == '\0')
    return 0;
  for(const char *p = name; *p; p++){
    if(*p == '=')
      return 0;
  }
  return 1;
}

static int
env_entry_matches(const char *entry, const char *name, uint nlen)
{
  for(uint i = 0; i < nlen; i++){
    if(entry[i] != name[i])
      return 0;
  }
  return entry[nlen] == '=';
}

static int
env_find(const char *name, uint nlen)
{
  if(environ == 0)
    return -1;
  for(int i = 0; environ[i] != 0; i++){
    if(env_entry_matches(environ[i], name, nlen))
      return i;
  }
  return -1;
}

static int
env_ensure_owned(int need_extra)
{
  if(environ != 0 && environ == env_heap){
    int needed = env_count + need_extra + 1;
    if(needed <= env_cap)
      return 0;
    int new_cap = env_cap ? env_cap * 2 : 16;
    while(new_cap < needed)
      new_cap *= 2;
    char **new_arr = malloc((uint)new_cap * sizeof(char *));
    if(new_arr == 0)
      return -1;
    for(int i = 0; i <= env_count; i++)
      new_arr[i] = env_heap[i];
    free(env_heap);
    env_heap = new_arr;
    environ = new_arr;
    env_cap = new_cap;
    return 0;
  }

  int n = 0;
  if(environ != 0){
    while(environ[n] != 0)
      n++;
  }
  int new_cap = 16;
  while(new_cap < n + need_extra + 1)
    new_cap *= 2;
  char **new_arr = malloc((uint)new_cap * sizeof(char *));
  if(new_arr == 0)
    return -1;
  for(int i = 0; i < n; i++){
    uint len = strlen(environ[i]);
    new_arr[i] = malloc(len + 1);
    if(new_arr[i] == 0){
      for(int j = 0; j < i; j++)
        free(new_arr[j]);
      free(new_arr);
      return -1;
    }
    memmove(new_arr[i], environ[i], len + 1);
  }
  new_arr[n] = 0;

  env_heap = new_arr;
  environ = new_arr;
  env_cap = new_cap;
  env_count = n;
  return 0;
}

char *
getenv(const char *name)
{
  if(!env_name_valid(name))
    return 0;
  uint nlen = strlen(name);
  int idx = env_find(name, nlen);
  if(idx < 0)
    return 0;
  return environ[idx] + nlen + 1;
}

int
setenv(const char *name, const char *value, int overwrite)
{
  if(!env_name_valid(name) || value == 0)
    return -1;

  uint nlen = strlen(name);
  int idx = env_find(name, nlen);
  if(idx >= 0 && !overwrite)
    return 0;

  uint vlen = strlen(value);
  char *entry = malloc(nlen + 1 + vlen + 1);
  if(entry == 0)
    return -1;
  memmove(entry, name, nlen);
  entry[nlen] = '=';
  memmove(entry + nlen + 1, value, vlen + 1);

  if(env_ensure_owned(idx < 0 ? 1 : 0) < 0){
    free(entry);
    return -1;
  }

  if(idx >= 0){
    free(environ[idx]);
    environ[idx] = entry;
  } else {
    environ[env_count++] = entry;
    environ[env_count] = 0;
  }
  return 0;
}

int
unsetenv(const char *name)
{
  if(!env_name_valid(name))
    return -1;

  uint nlen = strlen(name);
  int idx = env_find(name, nlen);
  if(idx < 0)
    return 0;

  if(env_ensure_owned(0) < 0)
    return -1;

  free(environ[idx]);
  for(int i = idx; i < env_count; i++)
    environ[i] = environ[i + 1];
  env_count--;
  return 0;
}

int
execvp(const char *file, char **argv)
{
  if(file == 0 || file[0] == '\0')
    return -1;

  if(strchr(file, '/') != 0)
    return execve(file, argv, environ);

  const char *path = getenv("PATH");
  if(path == 0)
    path = "/";

  uint flen = strlen(file);
  char cand[MAXPATH];
  const char *p = path;

  for(;;){
    const char *sep = strchr(p, ':');
    uint slen = sep ? (uint)(sep - p) : strlen(p);

    if(slen == 0 || (slen == 1 && p[0] == '.')){
      if(flen + 1 <= MAXPATH)
        execve(file, argv, environ);
    } else {
      int need_slash = (p[slen - 1] != '/');
      uint total = slen + (uint)need_slash + flen;
      if(total + 1 <= MAXPATH){
        memmove(cand, p, slen);
        uint pos = slen;
        if(need_slash)
          cand[pos++] = '/';
        memmove(cand + pos, file, flen + 1);
        execve(cand, argv, environ);
      }
    }

    if(sep == 0)
      break;
    p = sep + 1;
  }

  return -1;
}

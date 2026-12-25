#include "kernel/include/types.h"
#include "kernel/include/param.h"
#include "kernel/include/ipc.h"
#include "abi/pm_abi.h"
#include "include/fcntl.h"
#include "user/lib/user.h"

static void
fail(const char *msg)
{
  printf("envtest: FAIL: %s\n", msg);
  exit(1);
}

static int
contains_str(const char *hay, const char *needle)
{
  uint nlen = strlen(needle);
  if(nlen == 0)
    return 1;
  uint hlen = strlen(hay);
  if(nlen > hlen)
    return 0;
  for(uint i = 0; i + nlen <= hlen; i++){
    if(memcmp(hay + i, needle, nlen) == 0)
      return 1;
  }
  return 0;
}

static int
check_kv_arg(const char *kv)
{
  const char *eq = strchr(kv, '=');
  if(eq == 0 || eq == kv)
    return -1;
  int nlen = (int)(eq - kv);
  if(nlen >= 64)
    return -1;
  char name[64];
  memmove(name, kv, nlen);
  name[nlen] = '\0';
  char *val = getenv(name);
  if(val == 0 || strcmp(val, eq + 1) != 0)
    return -1;
  return 0;
}

static void
test_initial_env(char **envp)
{
  if(envp != environ)
    fail("main envp != global environ");
  char *path = getenv("PATH");
  if(path == 0 || path[0] == '\0')
    fail("initial PATH missing");
  if(strcmp(path, ".:/") != 0)
    fail("unexpected initial PATH");
}

static void
test_setenv_unsetenv(void)
{
  if(setenv("", "x", 1) == 0)
    fail("setenv accepted empty name");
  if(setenv("BAD=NAME", "x", 1) == 0)
    fail("setenv accepted '=' in name");
  if(unsetenv("") == 0 || unsetenv("A=B") == 0)
    fail("unsetenv accepted invalid name");

  if(setenv("FOO", "bar", 1) != 0)
    fail("setenv FOO=bar failed");
  char *v = getenv("FOO");
  if(v == 0 || strcmp(v, "bar") != 0)
    fail("getenv FOO mismatch");

  if(setenv("FOO", "ignored", 0) != 0)
    fail("setenv overwrite=0 failed");
  v = getenv("FOO");
  if(v == 0 || strcmp(v, "bar") != 0)
    fail("setenv overwrite=0 clobbered value");

  if(setenv("FOO", "baz", 1) != 0)
    fail("setenv overwrite=1 failed");
  v = getenv("FOO");
  if(v == 0 || strcmp(v, "baz") != 0)
    fail("setenv overwrite=1 mismatch");

  if(setenv("FOO2", "qux", 1) != 0)
    fail("setenv FOO2 failed");
  if(strcmp(getenv("FOO"), "baz") != 0 || strcmp(getenv("FOO2"), "qux") != 0)
    fail("prefix collision between FOO and FOO2");

  if(unsetenv("FOO") != 0 || getenv("FOO") != 0)
    fail("unsetenv FOO failed");
  if(strcmp(getenv("FOO2"), "qux") != 0)
    fail("unsetenv FOO corrupted FOO2");
  if(unsetenv("NO_SUCH_VAR") != 0)
    fail("unsetenv missing var failed");
  if(unsetenv("FOO2") != 0 || getenv("FOO2") != 0)
    fail("unsetenv FOO2 failed");

  // Exercise dynamic table growth beyond initial capacity (16).
  char key[16], val[16];
  for(int i = 0; i < 24; i++){
    key[0] = 'K';
    key[1] = '0' + (i / 10);
    key[2] = '0' + (i % 10);
    key[3] = '\0';
    val[0] = 'V';
    val[1] = '0' + (i / 10);
    val[2] = '0' + (i % 10);
    val[3] = '\0';
    if(setenv(key, val, 1) != 0)
      fail("setenv growth failed");
  }
  for(int i = 0; i < 24; i++){
    key[0] = 'K';
    key[1] = '0' + (i / 10);
    key[2] = '0' + (i % 10);
    key[3] = '\0';
    val[0] = 'V';
    val[1] = '0' + (i / 10);
    val[2] = '0' + (i % 10);
    val[3] = '\0';
    v = getenv(key);
    if(v == 0 || strcmp(v, val) != 0)
      fail("setenv growth readback mismatch");
  }
  for(int i = 0; i < 24; i++){
    key[0] = 'K';
    key[1] = '0' + (i / 10);
    key[2] = '0' + (i % 10);
    key[3] = '\0';
    if(unsetenv(key) != 0)
      fail("unsetenv growth cleanup failed");
  }
}

static int
run_child_wait(void (*fn)(void))
{
  int pid = fork();
  if(pid < 0)
    fail("fork failed");
  if(pid == 0){
    fn();
    exit(1);
  }
  int status = -1;
  if(wait(&status) != pid)
    fail("wait failed");
  return status;
}

static void
child_custom_execve(void)
{
  char *argv[] = { "envtest", "--check-env", "K1=V1", "K2=hello_world", "--unset", "PATH", 0 };
  char *envp[] = { "K1=V1", "K2=hello_world", 0 };
  execve("/envtest", argv, envp);
  exit(99);
}

static void
child_null_envp(void)
{
  char *argv[] = { "envtest", "--check-empty", 0 };
  execve("/envtest", argv, 0);
  exit(99);
}

static void
child_exec_inherit(void)
{
  if(setenv("INHERITED", "yes42", 1) != 0)
    exit(98);
  char *argv[] = { "envtest", "--check-env", "INHERITED=yes42", 0 };
  exec("/envtest", argv);
  exit(99);
}

static void
child_kernel_bounds(void)
{
  // 1. Too many env entries (> MAXENV) must fail cleanly.
  static char *many_env[MAXENV + 3];
  for(int i = 0; i < MAXENV + 2; i++)
    many_env[i] = "A=1";
  many_env[MAXENV + 2] = 0;
  char *argv[] = { "envtest", "--marker", "BAD", 0 };
  if(execve("/envtest", argv, many_env) != -1)
    exit(10);

  // 2. Bad envp pointer: faults cleanly in a child calling ulib execve(), and
  //    raw PM_OP_EXEC with wild grant address returns -1 cleanly from procd.
  int wpid = fork();
  if(wpid < 0)
    exit(11);
  if(wpid == 0){
    execve("/envtest", argv, (char **)0xdeadbeefULL);
    exit(0);
  }
  int wst = 0;
  if(wait(&wst) != wpid || wst != -1)
    exit(11);

  struct ipc_request_msg ereq;
  struct ipc_reply_msg eresp;
  struct ipc_grant egrants[2];
  memset(&ereq, 0, sizeof(ereq));
  memset(&eresp, 0, sizeof(eresp));
  ereq.tag = PM_OP_EXEC;
  egrants[0].va = (uint64)"/envtest";
  egrants[0].len = 9;
  egrants[0].flags = IPC_GRANT_R;
  egrants[1].va = 0xdeadbeefULL;
  egrants[1].len = sizeof(struct pm_exec_hdr) + 16;
  egrants[1].flags = IPC_GRANT_R;
  if(ipc_call_grant(procd_cap(), &ereq, &eresp, egrants, 2) != EIPC_OK ||
     eresp.status != -1)
    exit(11);

  // 3. Oversized env strings exceeding user stack must fail cleanly.
  static char big[1024];
  memset(big, 'x', sizeof(big) - 1);
  big[0] = 'B';
  big[1] = '=';
  big[sizeof(big) - 1] = '\0';
  static char *big_env[USERSTACK * 4 + 2];
  for(int i = 0; i < USERSTACK * 4 + 1; i++)
    big_env[i] = big;
  big_env[USERSTACK * 4 + 1] = 0;
  if(execve("/envtest", argv, big_env) != -1)
    exit(12);

  // 4. NULL argv must be rejected cleanly (must not read VA 0 .text).
  if(exec("/envtest", 0) != -1)
    exit(13);
  if(execve("/envtest", 0, 0) != -1)
    exit(14);

  // 5. Invalid sys_sbrk mode must be rejected.
  if(sys_sbrk(0, 99) != SBRK_ERROR)
    exit(15);

  // 6. MAXARG + 1 arguments must fail cleanly; exact MAXARG must succeed.
  static char *over_argv[MAXARG + 2];
  over_argv[0] = "envtest";
  over_argv[1] = "--check-argc";
  for(int i = 2; i < MAXARG + 1; i++)
    over_argv[i] = "a";
  over_argv[MAXARG + 1] = 0;
  if(execve("/envtest", over_argv, 0) != -1)
    exit(16);

  static char *exact_argv[MAXARG + 1];
  exact_argv[0] = "envtest";
  exact_argv[1] = "--check-argc";
  for(int i = 2; i < MAXARG; i++)
    exact_argv[i] = "a";
  exact_argv[MAXARG] = 0;
  execve("/envtest", exact_argv, 0);
  exit(17);
}

static void
test_execve_and_exec_inherit(void)
{
  if(run_child_wait(child_custom_execve) != 0)
    fail("execve custom envp failed");
  if(run_child_wait(child_null_envp) != 0)
    fail("execve NULL envp failed");
  if(run_child_wait(child_exec_inherit) != 0)
    fail("exec() environ inheritance failed");
  if(run_child_wait(child_kernel_bounds) != 0)
    fail("execve kernel bounds validation failed");
}

static void
child_strict_exec_in_subdir(void)
{
  if(chdir("/envtmp") < 0)
    exit(10);

  char *echo_argv[] = { "echo", "SHOULD_NOT_RUN", 0 };
  // Strict POSIX execve/exec must NOT fall back to "/echo".
  if(execve("echo", echo_argv, environ) != -1)
    exit(11);
  if(exec("echo", echo_argv) != -1)
    exit(12);

  // execvp with PATH=/envtmp must fail for bare "envtest".
  char *et_argv[] = { "envtest", "--check-env", "PATH=/envtmp", 0 };
  if(setenv("PATH", "/envtmp", 1) != 0)
    exit(13);
  if(execvp("envtest", et_argv) != -1)
    exit(14);

  // execvp with empty PATH="" searches only cwd (.) and must fail in /envtmp.
  if(setenv("PATH", "", 1) != 0)
    exit(15);
  if(execvp("envtest", et_argv) != -1)
    exit(16);

  // execvp with PATH=/envtmp:/ must succeed via "/" entry.
  if(setenv("PATH", "/envtmp:/", 1) != 0)
    exit(17);
  char *ok_argv[] = { "envtest", "--check-env", "PATH=/envtmp:/", 0 };
  execvp("envtest", ok_argv);
  exit(18);
}

static void
child_execvp_slash_bypass(void)
{
  if(chdir("/envtmp") < 0)
    exit(20);
  if(setenv("PATH", "/envtmp", 1) != 0)
    exit(21);
  char *abs_argv[] = { "/envtest", "--check-env", "PATH=/envtmp", 0 };
  execvp("/envtest", abs_argv);
  exit(22);
}

static void
test_strict_execve_vs_execvp(void)
{
  unlink("/envtmp");
  if(mkdir("/envtmp") < 0)
    fail("mkdir /envtmp failed");

  if(run_child_wait(child_strict_exec_in_subdir) != 0){
    unlink("/envtmp");
    fail("strict execve vs execvp in subdir failed");
  }
  if(run_child_wait(child_execvp_slash_bypass) != 0){
    unlink("/envtmp");
    fail("execvp slash bypass failed");
  }

  unlink("/envtmp");
}

static void
test_sh_path_and_inherit(void)
{
  unlink("/envtmp");
  if(mkdir("/envtmp") < 0)
    fail("mkdir /envtmp for sh test failed");

  int in_p[2], out_p[2];
  if(pipe(in_p) < 0 || pipe(out_p) < 0){
    unlink("/envtmp");
    fail("pipe failed");
  }

  int pid = fork();
  if(pid < 0){
    unlink("/envtmp");
    fail("fork sh failed");
  }
  if(pid == 0){
    close(0);
    dup(in_p[0]);
    close(1);
    dup(out_p[1]);
    close(2);
    dup(out_p[1]);
    close(in_p[0]);
    close(in_p[1]);
    close(out_p[0]);
    close(out_p[1]);
    char *sh_argv[] = { "sh", 0 };
    exec("/sh", sh_argv);
    exit(99);
  }

  close(in_p[0]);
  close(out_p[1]);

  const char *script =
    "export SHVAR=from_parent_88\n"
    "PATH=/envtmp:/\n"
    "cd /envtmp\n"
    "envtest --check-env-mark SUBDIR_PATH_OK SHVAR=from_parent_88 PATH=/envtmp:/\n"
    "echo EXPANDED=$SHVAR:${PATH}\n"
    "echo envtest --check-env-mark NESTED_SH_OK SHVAR=from_parent_88 PATH=/envtmp:/ | sh\n"
    "unset SHVAR\n"
    "envtest --check-env-mark UNSET_OK --unset SHVAR\n"
    "export PATH=/envtmp\n"
    "envtest --marker SHOULD_NOT_RUN\n"
    "/envtest --marker ABS_STILL_WORKS\n";

  int slen = (int)strlen(script);
  if(write(in_p[1], script, slen) != slen)
    fail("write sh script failed");
  close(in_p[1]);

  static char outbuf[1024];
  int total = 0;
  while(total + 1 < (int)sizeof(outbuf)){
    int n = read(out_p[0], outbuf + total, sizeof(outbuf) - 1 - total);
    if(n <= 0)
      break;
    total += n;
  }
  outbuf[total] = '\0';
  close(out_p[0]);

  int status = -1;
  wait(&status);
  unlink("/envtmp");

  if(status != 0)
    fail("sh child exited non-zero");
  if(!contains_str(outbuf, "SUBDIR_PATH_OK"))
    fail("sh subdir PATH lookup failed");
  if(!contains_str(outbuf, "EXPANDED=from_parent_88:/envtmp:/"))
    fail("sh $VAR expansion mismatch");
  if(!contains_str(outbuf, "NESTED_SH_OK"))
    fail("nested sh env/PATH inheritance failed");
  if(!contains_str(outbuf, "UNSET_OK"))
    fail("sh unset failed");
  if(!contains_str(outbuf, "exec envtest failed"))
    fail("sh did not reject bare cmd when '/' removed from PATH");
  if(contains_str(outbuf, "SHOULD_NOT_RUN"))
    fail("bare cmd unexpectedly ran without '/' in PATH");
  if(!contains_str(outbuf, "ABS_STILL_WORKS"))
    fail("sh absolute path exec failed");
  if(contains_str(outbuf, "ENV_CHECK_FAIL"))
    fail("env check failed inside sh");
}

int
main(int argc, char *argv[], char *envp[])
{
  if(argc >= 2 && strcmp(argv[1], "--marker") == 0){
    if(argc >= 3)
      printf("%s\n", argv[2]);
    exit(0);
  }

  if(argc >= 2 && strcmp(argv[1], "--check-argc") == 0){
    if(argc != MAXARG)
      exit(1);
    exit(0);
  }

  if(argc >= 2 && strcmp(argv[1], "--check-empty") == 0){
    if(envp != environ || environ == 0 || environ[0] != 0)
      exit(1);
    exit(0);
  }

  if(argc >= 2 &&
     (strcmp(argv[1], "--check-env") == 0 ||
      strcmp(argv[1], "--check-env-mark") == 0)){
    int with_mark = (strcmp(argv[1], "--check-env-mark") == 0);
    const char *mark = (with_mark && argc >= 3) ? argv[2] : 0;
    int start_idx = with_mark ? 3 : 2;
    if(envp != environ){
      if(with_mark)
        printf("ENV_CHECK_FAIL\n");
      exit(1);
    }
    for(int i = start_idx; i < argc; i++){
      if(strcmp(argv[i], "--unset") == 0){
        if(i + 1 >= argc || getenv(argv[i + 1]) != 0){
          if(with_mark)
            printf("ENV_CHECK_FAIL\n");
          exit(1);
        }
        i++;
      } else if(check_kv_arg(argv[i]) != 0){
        if(with_mark)
          printf("ENV_CHECK_FAIL\n");
        exit(1);
      }
    }
    if(mark != 0)
      printf("%s\n", mark);
    exit(0);
  }

  test_initial_env(envp);
  test_setenv_unsetenv();
  test_execve_and_exec_inherit();
  test_strict_execve_vs_execvp();
  test_sh_path_and_inherit();

  printf("envtest: ALL_OK [TOKEN:ENV_PATH_7391]\n");
  exit(0);
}

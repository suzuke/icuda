#include "tgc.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

uint64_t tgc_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

int tgc_send_req(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2) {
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = bar, .arg0 = a0, .arg1 = a1, .arg2 = a2};
  return tg_send_all(fd, &q, sizeof(q));
}

int tgc_post(int fd, uint8_t cmd, uint32_t bar, uint64_t off, const void *data, size_t len) {
  if (tgc_send_req(fd, cmd, bar, off, len, 0)) return -1;
  return len ? tg_send_all(fd, data, len) : 0;
}

static int take_tail(int fd, uint64_t n, void *tail, size_t cap, size_t *tail_len) {
  if (tail_len) *tail_len = (size_t)n;
  uint8_t sink[4096];
  for (uint64_t got = 0; got < n;) {
    size_t want;
    void *dst;
    if (got < cap && tail) { want = (size_t)(n - got < cap - got ? n - got : cap - got); dst = (uint8_t *)tail + got; }
    else { want = (size_t)(n - got < sizeof(sink) ? n - got : sizeof(sink)); dst = sink; }
    if (tg_recv_all(fd, dst, want)) return -1;
    got += want;
  }
  return 0;
}

int tgc_take(int fd, uint8_t cmd, uint64_t a1, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len) {
  if (tg_recv_all(fd, r, sizeof(*r))) return -1;
  if (take_tail(fd, tg_resp_tail(cmd, a1, r), tail, cap, tail_len)) return -1;
  return r->status ? 1 : 0;
}

int tgc_rpc(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, const void *payload, size_t plen,
            tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out) {
  if (tgc_send_req(fd, cmd, bar, a0, a1, a2)) return -1;
  if (plen && tg_send_all(fd, payload, plen)) return -1;
  if (!fd_out) return tgc_take(fd, cmd, a1, r, tail, cap, tail_len);
  *fd_out = -1;
  char cbuf[CMSG_SPACE(sizeof(int))];
  struct iovec iov = {.iov_base = r, .iov_len = sizeof(*r)};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
  ssize_t n;
  do n = recvmsg(fd, &msg, 0); while (n < 0 && errno == EINTR);
  if (n != (ssize_t)sizeof(*r)) { fprintf(stderr, "fd reply was %zd bytes, not %zu\n", n, sizeof(*r)); return -1; }
  for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(fd_out, CMSG_DATA(c), sizeof(int));
  if (take_tail(fd, tg_resp_tail(cmd, a1, r), tail, cap, tail_len)) return -1;
  return r->status ? 1 : 0;
}

int tgc_rcvtimeo_ms;
int tgc_connect_wait(const char *path, int ms) {
  for (int waited = 0;; waited += 10) {
    struct stat st;
    if (stat(path, &st) == 0) {
      int fd = tg_connect(path);
      if (fd >= 0 && tgc_rcvtimeo_ms) {
        struct timeval tv = {.tv_sec = tgc_rcvtimeo_ms / 1000, .tv_usec = (tgc_rcvtimeo_ms % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      }
      if (fd >= 0) return fd;
    }
    if (waited >= ms) return -1;
    usleep(10000);
  }
}

int tgc_mkdtemp(char *out, size_t n) {
  snprintf(out, n, "/tmp/icuda-p0.XXXXXX");
  return mkdtemp(out) ? 0 : -1;
}

int tgc_spawn(tgc_proc_t *p, const char *log, char *const argv[]) {
  snprintf(p->log, sizeof(p->log), "%s", log);
  int lf = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (lf < 0) return -1;
  pid_t pid = fork();
  if (pid < 0) { close(lf); return -1; }
  if (!pid) {
    dup2(lf, 1);
    dup2(lf, 2);
    close(lf);
    signal(SIGTERM, SIG_DFL);   // an ignored signal would survive exec
    execv(argv[0], argv);
    _exit(127);
  }
  close(lf);
  p->pid = pid;
  return 0;
}

int tgc_wait_path(const char *path, int ms) {
  struct stat st;
  for (int waited = 0; stat(path, &st); waited += 5) {
    if (waited >= ms) return -1;
    usleep(5000);
  }
  usleep(20000);
  return 0;
}

int tgc_wait_exit(tgc_proc_t *p, int ms, int *status) {
  if (p->pid <= 0) return 1;
  for (int waited = 0;; waited += 5) {
    pid_t r = waitpid(p->pid, status, WNOHANG);
    if (r == p->pid) { p->pid = 0; return 1; }
    if (waited >= ms) return 0;
    usleep(5000);
  }
}

void tgc_stop(tgc_proc_t *p) {
  if (p->pid <= 0) return;
  int st;
  kill(p->pid, SIGTERM);
  if (tgc_wait_exit(p, 1000, &st)) return;
  kill(p->pid, SIGKILL);
  tgc_wait_exit(p, 1000, &st);
}

int tgc_log_has(const char *log, const char *needle) {
  FILE *f = fopen(log, "r");
  if (!f) return 0;
  char line[1024];
  int found = 0;
  while (!found && fgets(line, sizeof(line), f)) found = strstr(line, needle) != NULL;
  fclose(f);
  return found;
}

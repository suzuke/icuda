#include "tg.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

// "<dir>/tinygpu.sock" with <dir> resolved; out empty when dir is empty
static void real_name(const char *dir, char *out, size_t n) {
  out[0] = 0;
  if (!dir || !*dir) return;
  char d[PATH_MAX], r[PATH_MAX];
  snprintf(d, sizeof(d), "%s", dir);
  size_t l = strlen(d);
  while (l > 1 && d[l - 1] == '/') d[--l] = 0;
  snprintf(out, n, "%s/tinygpu.sock", realpath(d, r) ? r : d);
}
// the path with its directory resolved and its last component kept
static void canon(const char *path, char *out, size_t n) {
  char d[PATH_MAX], r[PATH_MAX];
  const char *slash = strrchr(path, '/');
  if (!slash) { snprintf(d, sizeof(d), "./%s", path); canon(d, out, n); return; }
  snprintf(d, sizeof(d), "%.*s", (int)(slash - path), path);
  if (!*d) snprintf(d, sizeof(d), "/");
  snprintf(out, n, "%s/%s", realpath(d, r) ? r : d, slash + 1);
}

int tg_is_real_socket(const char *path) {
  char c[PATH_MAX], a[PATH_MAX], b[PATH_MAX], darwin[PATH_MAX] = "";
  canon(path, c, sizeof(c));
  real_name(getenv("TMPDIR"), a, sizeof(a));
#ifdef _CS_DARWIN_USER_TEMP_DIR
  if (!confstr(_CS_DARWIN_USER_TEMP_DIR, darwin, sizeof(darwin))) darwin[0] = 0;
#endif
  real_name(darwin, b, sizeof(b));
  // also the literal spelling, in case a resolution above failed on one side only
  char lit[PATH_MAX] = "";
  const char *t = getenv("TMPDIR");
  if (t && *t) snprintf(lit, sizeof(lit), "%stinygpu.sock", t);
  return (a[0] && !strcmp(c, a)) || (b[0] && !strcmp(c, b)) || (lit[0] && !strcmp(path, lit));
}

static int fill_addr(const char *path, struct sockaddr_un *addr) {
  memset(addr, 0, sizeof(*addr));
  addr->sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr->sun_path)) { fprintf(stderr, "socket path too long: %s\n", path); return -1; }
  strcpy(addr->sun_path, path);
  return 0;
}

int tg_connect(const char *path) {
  if (tg_is_real_socket(path)) { fprintf(stderr, "refusing %s: that is the real TinyGPU server's socket\n", path); return -1; }
  struct sockaddr_un addr;
  if (fill_addr(path, &addr)) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) { perror("socket"); return -1; }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) { fprintf(stderr, "connect %s: %s\n", path, strerror(errno)); close(fd); return -1; }
  tg_sockbuf(fd);
  return fd;
}

int tg_listen(const char *path, int backlog) {
  if (tg_is_real_socket(path)) { fprintf(stderr, "refusing %s: that is the real TinyGPU server's socket\n", path); return -1; }
  struct sockaddr_un addr;
  if (fill_addr(path, &addr)) return -1;
  struct stat st;
  if (lstat(path, &st) == 0) {
    if (!S_ISSOCK(st.st_mode)) { fprintf(stderr, "%s exists and is not a socket\n", path); return -1; }
    unlink(path);
  }
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) { perror("socket"); return -1; }
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, backlog)) {
    fprintf(stderr, "listen %s: %s\n", path, strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

void tg_sockbuf(int fd) {
  int b = TG_SOCKBUF;
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &b, sizeof(b));
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &b, sizeof(b));
}

int tg_send_all(int fd, const void *buf, size_t len) {
  for (size_t off = 0; off < len;) {
    ssize_t n = send(fd, (const char *)buf + off, len - off, 0);
    if (n > 0) { off += (size_t)n; continue; }
    if (n < 0 && errno == EINTR) continue;
    return -1;
  }
  return 0;
}

int tg_recv_all(int fd, void *buf, size_t len) {
  for (size_t off = 0; off < len;) {
    ssize_t n = recv(fd, (char *)buf + off, len - off, 0);
    if (n > 0) { off += (size_t)n; continue; }
    if (n < 0 && errno == EINTR) continue;
    return -1;
  }
  return 0;
}

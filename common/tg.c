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

// "<dir>/tinygpu.sock" as spelled (one trailing slash dropped), into out; empty when dir is empty
static void real_name(const char *dir, char *out, size_t n) {
  out[0] = 0;
  if (!dir || !*dir) return;
  char d[PATH_MAX];
  snprintf(d, sizeof(d), "%s", dir);
  size_t l = strlen(d);
  while (l > 1 && d[l - 1] == '/') d[--l] = 0;
  snprintf(out, n, "%s/tinygpu.sock", d);
}
// The path fully resolved: realpath of the whole path when it exists (symlinks in every component, the last one
// included); otherwise realpath of its directory plus the last component as spelled.
static void canon(const char *path, char *out, size_t n) {
  char d[PATH_MAX], r[PATH_MAX];
  if (realpath(path, r)) { snprintf(out, n, "%s", r); return; }
  const char *slash = strrchr(path, '/');
  if (!slash) { snprintf(d, sizeof(d), "./%s", path); canon(d, out, n); return; }
  snprintf(d, sizeof(d), "%.*s", (int)(slash - path), path);
  if (!*d) snprintf(d, sizeof(d), "/");
  snprintf(out, n, "%s/%s", realpath(d, r) ? r : d, slash + 1);
}
// one protected spelling against the path: as spelled, resolved, and by device + inode
static int same_as(const char *path, const char *cpath, const struct stat *pst, int pst_ok, const char *prot) {
  if (!prot[0]) return 0;
  if (!strcmp(path, prot)) return 1;
  char c[PATH_MAX];
  canon(prot, c, sizeof(c));
  if (!strcmp(cpath, c)) return 1;
  struct stat st;   // stat only: nothing connects to, binds or opens the protected socket
  return pst_ok && stat(prot, &st) == 0 && st.st_dev == pst->st_dev && st.st_ino == pst->st_ino;
}

int tg_is_real_socket(const char *path) {
  char cpath[PATH_MAX], a[PATH_MAX], b[PATH_MAX], lit[PATH_MAX] = "", darwin[PATH_MAX] = "";
  canon(path, cpath, sizeof(cpath));
  struct stat pst;
  int pst_ok = stat(path, &pst) == 0;
  const char *t = getenv("TMPDIR");
  real_name(t, a, sizeof(a));
  if (t && *t) snprintf(lit, sizeof(lit), "%stinygpu.sock", t);
#ifdef _CS_DARWIN_USER_TEMP_DIR
  if (!confstr(_CS_DARWIN_USER_TEMP_DIR, darwin, sizeof(darwin))) darwin[0] = 0;
#endif
  real_name(darwin, b, sizeof(b));
  return same_as(path, cpath, &pst, pst_ok, a) || same_as(path, cpath, &pst, pst_ok, lit) || same_as(path, cpath, &pst, pst_ok, b);
}

static int fill_addr(const char *path, struct sockaddr_un *addr) {
  memset(addr, 0, sizeof(*addr));
  addr->sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr->sun_path)) { fprintf(stderr, "socket path too long: %s\n", path); return -1; }
  strcpy(addr->sun_path, path);
  return 0;
}

int tg_real_readonly_ok(int readonly) {
  const char *e = getenv(TG_REAL_READONLY_ENV);
  return readonly && e && !strcmp(e, "1");
}

int tg_real_card_ok(int card) {
  const char *e = getenv(TG_REAL_CARD_ENV);
  return card && e && !strcmp(e, "1");
}

int tg_real_bmclear_ok(void) {
  const char *e = getenv(TG_REAL_BMCLEAR_ENV);
  return e && !strcmp(e, "1");
}

int tg_real_socket_path(char *out, size_t n) {
  char d[PATH_MAX] = "";
#ifdef _CS_DARWIN_USER_TEMP_DIR
  if (!confstr(_CS_DARWIN_USER_TEMP_DIR, d, sizeof(d))) d[0] = 0;
#endif
  if (!d[0] || strlen(d) >= sizeof(d) - 1) return -1;
  real_name(d, out, n);
  return out[0] && strlen(out) + 1 < n ? 0 : -1;
}

int tg_connect_try(const char *path, int allow_real, int *err) {
  struct sockaddr_un addr;
  *err = 0;
  if (!allow_real && tg_is_real_socket(path)) { *err = EPERM; return -1; }
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr.sun_path)) { *err = ENAMETOOLONG; return -1; }
  memcpy(addr.sun_path, path, strlen(path) + 1);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) { *err = errno; return -1; }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  int rc;
  do rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr)); while (rc && errno == EINTR);
  if (rc) { *err = errno; close(fd); return -1; }
  tg_sockbuf(fd);
  return fd;
}

int tg_connect(const char *path) {
  if (tg_is_real_socket(path)) { fprintf(stderr, "refusing %s: that is the real TinyGPU server's socket\n", path); return -1; }
  return tg_connect_unguarded(path);
}

int tg_connect_unguarded(const char *path) {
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

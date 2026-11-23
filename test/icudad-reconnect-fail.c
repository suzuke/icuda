// Linked only into the reconnect-failure test binary. The first connection works; all later attempts fail.
#include "../common/tg.h"
#include <errno.h>
static int calls;
int icuda_test_connect(const char *path) {
  if (calls++) { errno = ECONNREFUSED; return -1; }
  return tg_connect(path);
}
int icuda_test_connect_try(const char *path, int allow_real, int *err) {
  (void)path; (void)allow_real;
  if (err) *err = ECONNREFUSED;
  errno = ECONNREFUSED;
  return -1;
}

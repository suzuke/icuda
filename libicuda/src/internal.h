// libicuda's shared plumbing; not installed.
#ifndef ICUDA_INTERNAL_H
#define ICUDA_INTERNAL_H
#include "../include/icuda_pci.h"

#define ICD_PCI_COMMAND 0x04
#define ICD_PCI_COMMAND_MASTER 0x4

// Record this thread's last error (icd_last_error) and return rc.
int icd_fail(int rc, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Latch d (ICD_ST_LOST or ICD_ST_MISUSE) with its first cause. Only the first latch of a device counts: it runs the
// backend's on_lost (the disconnect) FIRST, then says it once on stderr (bounded), then syncs a regular-file stderr.
// 1 when this call latched, 0 when the device was latched already.
int icd_latch(icd_dev_t *d, int st, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// One line on stderr, "libicuda: " first: never blocks past 100 ms (poll before the write), never raises SIGPIPE
// (blocked for the write; one it caused is consumed), dropped when fd 2 cannot take it. Never from a signal handler.
void icd_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Fill the common head of a device (gen, owner, timeout from ICUDA_TIMEOUT_MS) and register the fork handlers once.
void icd_dev_init(icd_dev_t *d, const struct icd_dev_ops *ops, void *ctx, const char *name, unsigned caps);
// 1 in a forked child of the opener (or with the pid changed some other way): nothing of the session may be touched
int icd_foreign(icd_dev_t *d);
// The session descriptors a forked child must not keep (closed in the child by the atfork handler). Returns a slot
// for icd_session_fd_del, or -1 when the table is full (the open then fails: a session a child would keep is refused).
int icd_session_fd_add(int fd);
void icd_session_fd_del(int slot);
// bus mastering off over the gated config ops: read, write without MASTER only when it is set, read back
int icd_quiesce_cfg(icd_dev_t *d);
// crash.c's half of the fork child handler: put back the dispositions it replaced (sigaction only)
void icd_crash_atfork_child(void);
// the handler (crash_handler.c) and its preformatted lines, filled by icd_crash_install before it installs a signal
#define ICD_NSIG 32
#define ICD_CRASH_MSG 192
extern char icd_crash_msg[ICD_NSIG][ICD_CRASH_MSG];
extern _Atomic unsigned long icd_crash_len[ICD_NSIG];
void icd_crash_handler(int sig);
#endif

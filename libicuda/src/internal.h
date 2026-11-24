
#ifndef ICUDA_INTERNAL_H
#define ICUDA_INTERNAL_H
#include "../include/icuda_pci.h"
#include <pthread.h>
#include <stdint.h>

#define ICD_PCI_COMMAND 0x04
#define ICD_PCI_COMMAND_MASTER 0x4


int icd_fail(int rc, const char *fmt, ...) __attribute__((format(printf, 2, 3)));


int icd_latch(icd_dev_t *d, int st, const char *fmt, ...) __attribute__((format(printf, 3, 4)));


void icd_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void icd_dev_init(icd_dev_t *d, const struct icd_dev_ops *ops, void *ctx, const char *name, unsigned caps);

void icd_dev_discard(icd_dev_t *d);

int icd_foreign(icd_dev_t *d);


int icd_session_fd_add(int fd);
void icd_session_fd_del(int slot);

int icd_quiesce_cfg(icd_dev_t *d);

void icd_crash_atfork_child(void);

#define ICD_NSIG 32
#define ICD_CRASH_MSG 192
extern char icd_crash_msg[ICD_NSIG][ICD_CRASH_MSG];
extern _Atomic unsigned long icd_crash_len[ICD_NSIG];
void icd_crash_handler(int sig);


typedef struct { pthread_mutex_t mu; _Atomic uintptr_t holder; } icd_lock_t;
void icd_lock_init(icd_lock_t *l);
void icd_lock_fini(icd_lock_t *l);
int icd_lock(icd_lock_t *l, icd_dev_t *d);
void icd_unlock(icd_lock_t *l);
int icd_reentered(icd_dev_t *d, const char *what);
int icd_forked(icd_dev_t *d, const char *what);
#endif

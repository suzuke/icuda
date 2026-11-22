// Recording a session for the replay backend (docs/boot-trace.zh-TW.md: why here, the card runbook, what a trace
// holds; libicuda/docs/transport.md: the backends). Opt-in: tinynv_init starts it when ICUDA_RECORD=<prefix> is set,
// and nothing here runs otherwise.
//
// The recorder interposes on an OPEN session (it swaps the device's ops and keeps its context, so the session, its
// latch, its serial and its backend are the same ones) and writes every op with its result in the format
// pci_replay.c parses: <prefix>.trace.part and <prefix>.blob.part while it runs, published without replacement as <prefix>.trace and
// <prefix>.blob only when the recording is finished (icd_record_finish, icd_close, or the exit of the opener). A crash,
// a signal or a SIGKILL before finish leaves .part files; interruption between publications can also leave a final blob.
// The final trace is published last, so its presence is the completion marker.
//
// What it changes: timing only. DMA views are handed out unmapped (ptr NULL) so that every host-memory access the
// driver makes through a view is a call the recorder sees, and copies the same bytes the mapping holds; a split read
// is answered at its issue (its value is as of the issue either way). Every op returns what the backend returned.
// What it cannot see: host memory touched through icd_dma_t.va directly (the exec's staging copies, rings and
// semaphores); the boot touches sysmem through views, which is what makes a boot recordable.
//
// Bounded: ICUDA_RECORD_MAX_MB (default 4096) for trace and blob together, and the replay's own bounds (operations,
// resource ids). Past a bound, or on a write error, or on a DMA buffer the replay could not hand back (pages that are
// not one contiguous run), the recording STOPS: the .part files are removed, one line says why, and the session goes on
// unrecorded, its ops unchanged.
#ifndef ICUDA_RECORD_H
#define ICUDA_RECORD_H
#include "icuda_pci.h"

// Start recording d to <prefix>.trace / <prefix>.blob. note (may be NULL) goes into the header, e.g. the build id.
// One recording per process. ICD_OK, or ICD_EINVAL / ICD_EFULL with icd_last_error saying why (nothing changed then).
int icd_record_start(icd_dev_t *d, const char *prefix, const char *note);
// Finish: flush, sync and publish without replacing existing files. ICD_OK when a complete trace now exists under its final name; ICD_EINVAL when there
// is no recording (never started, stopped at a bound, or finished already). Idempotent. Also runs from icd_close of
// the recorded device and from atexit in the opener (never in a forked child, never after the crash handler).
int icd_record_finish(void);
// Whether a recording is running (0 after a stop or a finish), and why it stopped ("" when it did not)
int icd_record_active(void);
const char *icd_record_stopped_why(void);
#endif

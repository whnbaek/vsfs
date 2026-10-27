/**
 * @file frame.h
 * @brief The interface between the parent of a test program and the phase processes it forks.
 *
 * Only the frame includes it: harness/apps/flow.c, the parent, and harness/apps/app.c, which runs a
 * phase. The programs themselves use app.h, and module code never uses it.
 */
#ifndef FRAME_H
#define FRAME_H

#include "app.h"
#include "vdisk.h"

/**
 * The phases of a test program (see app.h), in the order the parent runs them. APP_SETUP runs only
 * for a program with a setup function; APP_MOUNT, a mount and unmount only, runs in place of
 * APP_VERIFY for a program without a verify function.
 */
enum app_phase { APP_FORMAT, APP_SETUP, APP_RUN, APP_VERIFY, APP_MOUNT };

/**
 * The phase names, indexed by enum app_phase: "format", "setup", "run", "verify" and "mount". A
 * name is the "mode" of the phase's result line and the "phase" of the parent's summary line.
 */
extern const char *const app_phase_name[];

/**
 * @brief Runs one phase and exits with the phase's exit status.
 *
 * APP_FORMAT runs vsfs_format() with VSFS_NINODES inodes, sends its result line and exits 0, or 1
 * when the format failed. Every other phase notes the disk statistics so far, sets the latency to
 * o->latency_us, mounts, calls @p fn when it is not NULL and sends its result line; it then
 * releases every gate, closes every descriptor still open, sends the drained line, unmounts and
 * sends the status line. It exits 1 when a failure was recorded, 4 when only the unmount failed,
 * and 0 otherwise. A failed mount sends the result line and the status line and exits 3. After
 * app_unjoined() the phase exits 1 right after its result line.
 *
 * @param prog    The program's name, for the result line and stderr.
 * @param phase   The phase to run.
 * @param fn      The program's function for APP_SETUP, APP_RUN and APP_VERIFY; NULL otherwise.
 * @param o       The options.
 * @param disk    The disk the parent created.
 * @param ctl_fd  The write end of the phase's own channel to the parent. Each line goes out in one
 *                write() of at most PIPE_BUF bytes, so it arrives whole.
 *
 * @note Call it only in a process just forked from the single-threaded parent.
 */
__attribute__((noreturn)) void app_run_phase(const char *prog, enum app_phase phase,
                                             void (*fn)(const struct app_opts *), const struct app_opts *o,
                                             vdisk_t *disk, int ctl_fd);

#endif

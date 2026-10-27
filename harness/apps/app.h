/**
 * @file app.h
 * @brief The frame of every test program: its command line and phases, and the calls a phase
 *        function makes.
 *
 * Every test program in harness/apps/ includes it: its main() returns app_main(), and its phase
 * functions call syscalls.h and the functions below. The frame itself is harness/apps/flow.c (the
 * parent) and harness/apps/app.c (a phase). Module code never uses it.
 *
 * One command runs every phase of the program:
 * @verbatim
 *   prog [CASE] [--threads T] [--seed S] [--scale N] [--variant V] [--latency-us L]
 *        [--save-image PATH]
 * @endverbatim
 * The defaults are 1, 1, 1, "", 0 and none; CASE is given, and required, only for a program that
 * takes one. Numeric values are unsigned decimal integers: --seed up to 2^64 - 1, the others up to
 * 2^32 - 1, and --threads and --scale at least 1. The parent process creates a zeroed disk of
 * VSFS_NBLOCKS blocks in memory it shares with its children, then forks one child per phase, each
 * after the previous one has ended:
 * @verbatim
 *   format   vsfs_format with VSFS_NINODES inodes
 *   setup    mount, the program's setup, unmount          (when the program has a setup)
 *   run      mount, the program's run, unmount
 *            the checker, in the parent
 *   verify   mount, the program's verify, unmount         ("mount": mount and unmount only,
 *            the checker, in the parent                     when the program has no verify)
 * @endverbatim
 * The parent never calls the module and never creates a thread. A phase that crashes, or hangs
 * after its drained line (it is then killed, below), ends only its own process, and the parent goes
 * on with the next step; so does a phase that could not be started. The parent does not bound a
 * phase that hangs before that line; the time limit of whoever runs the program does. Only the
 * disk's blocks pass from one phase to the next, so everything a phase does is a function of the
 * options and its own seeded generators: verify recomputes what run wrote. A mount phase gives the
 * disk latency L; the format phase runs without latency.
 *
 * A mount phase prints three lines to the parent, on a channel of its own:
 * @verbatim
 *   {"prog":"<prog>","mode":"<phase>","ok":true|false,"fail":"<first failure>"}
 *       once the phase function returned
 *   {"drained":true,"violations":N,"first_violation":"...","reads":N,"writes":N}
 *       once every descriptor is closed
 *   {"status":"ok"|"unmount_failed"|"mount_failed","err":E,"violations":N,...}
 *       after vsfs_unmount
 * @endverbatim
 * (after a failed vsfs_mount, only the result line and the status line), and exits 0, 1 (a failure
 * was recorded), 3 (the mount failed) or 4 (only the unmount failed). The statistics count the disk
 * requests of that phase. The format phase prints only its result line and exits 0 or 1. Everything
 * a phase prints on stdout is relayed by the parent as `<phase>: <line>`.
 *
 * The parent prints one summary line per phase and one per check:
 * @verbatim
 *   {"phase":"format"|"setup"|"run"|"verify"|"mount",
 *    "end":"exit"|"signal"|"hung","code":N,
 *    "result":{...},"drained":{...},"status":{...}}
 *   {"phase":"fsck","after":"run"|"verify","clean":true|false,"errors":[...],
 *    "files":N,"used_blocks":N,"used_inodes":N}
 * @endverbatim
 * (each on one line). A line the phase did not print is null. code is the exit status, or the
 * number of the signal that ended the phase; end and code are null when the phase could not be
 * started or its exit status could not be collected. A phase that printed its drained line and has
 * not exited 5 seconds later (times $VSFS_GRACE_FACTOR, a positive number up to 1000000, default 1)
 * is killed and ends "hung". --save-image PATH writes the disk to PATH after the check that follows
 * run, for vsfs-fsck and vsfs-dump; a failed save is reported on stderr and changes nothing else.
 * The parent exits 0 after the last step, 1 when it cannot create the disk, and 2 on a usage error.
 */
#ifndef APP_H
#define APP_H

#include <stddef.h>
#include <stdint.h>

/** The command's options, which app_main() parses and passes to every phase function. */
struct app_opts {
    unsigned threads, scale, latency_us;   /**< --threads, at least 1 (default 1); --scale, at least
                                                1 (default 1); --latency-us, the microseconds each
                                                disk request of a mount phase takes (default 0) */
    uint64_t seed;                         /**< --seed (default 1) */
    const char *variant, *case_name, *save_image;  /**< --variant ("" when absent); CASE (NULL for a
                                                        program without one); --save-image (NULL
                                                        when absent). All three point into argv. */
};

/**
 * A program's phase functions, filled in by the @p phases callback of app_main().
 *
 * Each runs in its phase's process, on the main thread, with the disk mounted; it reports failures
 * with app_fail(). When it returns, the frame closes every descriptor still open and unmounts,
 * unless app_unjoined() was called.
 */
struct app_phases {
    void (*setup)(const struct app_opts *);   /**< the setup phase, or NULL for none */
    void (*run)(const struct app_opts *);     /**< the run phase; required */
    void (*verify)(const struct app_opts *);  /**< the verify phase, or NULL for a mount phase */
};

/**
 * @brief Runs the command described in the file comment and returns the parent's exit status.
 *
 * Parses the command line, asks @p phases for the phase functions, creates the disk, then runs the
 * phases and the checks in order, printing their lines on stdout. A phase or a check that fails
 * does not change the exit status; its line reports it. stdout is made line buffered, and SIGCHLD
 * gets its default action so that the phases can be waited for.
 *
 * @param prog        The program's name, for the usage line and every result line.
 * @param argc        main()'s argc.
 * @param argv        main()'s argv; the options point into it.
 * @param takes_case  Nonzero when the program takes CASE, which is then argv[1] and required.
 * @param phases      Called once in the parent, after the options are parsed and before any phase:
 *                    it fills in the phase functions for the options, or prints why it cannot on
 *                    stderr and returns nonzero, which is a usage error. Leaving run NULL is a
 *                    usage error too. It must not call the file system.
 * @return 0 after the last step; 1 when the disk cannot be created; 2 on a usage error (a bad
 *         command line or $VSFS_GRACE_FACTOR, or a refusal from @p phases), after a usage line on
 *         stderr.
 */
int app_main(const char *prog, int argc, char **argv, int takes_case,
             int (*phases)(const struct app_opts *, struct app_phases *));

/* The calls below are for phase functions, inside a phase. */

/**
 * @brief Records a failure of the phase; only the first message is kept.
 *
 * The first message, formatted as by printf() and cut to 511 bytes, becomes the "fail" member of
 * the phase's result line and is printed on stderr as `<prog>: <phase>: <message>` when that line
 * is sent. Later calls change nothing. A failure makes the phase exit 1.
 *
 * @param fmt  A printf() format, followed by its arguments.
 *
 * @note Thread-safe: any thread of the phase may call it.
 */
void app_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Tells whether app_fail() has been called in this phase.
 *
 * @return 1 if a failure was recorded, else 0.
 *
 * @note It orders nothing: polling it creates no happens-before between threads, so threads that
 *       must see each other's work synchronize through the file system or the workload's own
 *       hand-offs.
 */
int app_failed(void);

/**
 * @brief Runs @p fn on @p n threads and joins them all.
 *
 * Thread i calls fn((char *)args + i * arg_size); what fn returns is ignored. Returns once every
 * thread it started has been joined. A thread that cannot be created is a failure, and no further
 * thread is created; a thread that ends without returning from @p fn (pthread_exit(), cancellation)
 * is a failure. When memory runs out, that is a failure and no thread runs.
 *
 * @param n         The number of threads.
 * @param fn        The thread function.
 * @param args      An array of @p n arguments of @p arg_size bytes each; valid until the return.
 * @param arg_size  The size of one argument in bytes.
 *
 * @note The joins order every thread's work before the return.
 */
void app_threads(unsigned n, void *(*fn)(void *arg), void *args, size_t arg_size);

/**
 * @brief Advances a splitmix64 generator and returns its next value.
 *
 * The same start state always yields the same sequence, which is how a later phase recomputes what
 * an earlier one did.
 *
 * @param[in,out] state  The generator's state; any value is a valid seed.
 * @return The next 64-bit pseudo-random value.
 *
 * @note Unsynchronized: give each thread a state of its own.
 */
uint64_t app_rand(uint64_t *state);

/**
 * @brief Declares that the phase function will return while one of its threads is still inside a
 *        file-system call, which it therefore cannot join.
 *
 * When the phase function returns, the phase prints its result line and exits 1 at once, without
 * releasing gates, closing descriptors or unmounting, so no drained or status line follows. It
 * records no failure itself.
 *
 * @note Any thread of the phase may call it.
 */
void app_unjoined(void);

#endif

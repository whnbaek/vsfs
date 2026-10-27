/**
 * @file test_main.h
 * @brief A minimal runner for the unit tests: one process runs one test function.
 *
 * harness/tests/test_inode.c and harness/tests/test_fs.c include it, list their test functions in
 * an array of struct test_case, and return test_main() from main(). A process runs only the test
 * named by --run, so a crash or a hang costs exactly the test it happened in. Its state is static:
 * include it from one source file per test program. Module code never uses it.
 */
#ifndef VSFS_TEST_MAIN_H
#define VSFS_TEST_MAIN_H

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** One entry of a test program's table. */
struct test_case {
    const char *name;   /**< the name --list prints and --run selects */
    void (*fn)(void);   /**< the test function; it reports with CHECK() */
};

/** Guards test_failures and keeps CHECK() messages whole. */
static pthread_mutex_t test_mu = PTHREAD_MUTEX_INITIALIZER;
/** The failed CHECK()s of this process so far; guarded by test_mu. */
static int test_failures;
/** The suite's name and the running test's name, for the summary line; set by test_main(). */
static const char *test_suite, *test_running;

/**
 * @brief Checks a condition; when it is false, prints where and counts a failure.
 *
 * Evaluates @p cond once. When it is false, prints `FILE:LINE: CHECK failed: cond` on stderr and
 * counts one failure. The test goes on; call test_stop() when it cannot.
 *
 * @param cond  A scalar expression.
 *
 * @note Safe to call from any thread.
 */
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            pthread_mutex_lock(&test_mu); \
            ++test_failures; \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            pthread_mutex_unlock(&test_mu); \
        } \
    } while (0)

/**
 * @brief Ends the running test function as failed when it cannot go on.
 *
 * Prints the summary line of a failed test, `SUITE: NAME: N failure(s)` on stderr, counting at
 * least one failure, and exits the process with status 1. It does not return.
 *
 * @note Call it from the main thread only.
 */
static inline void test_stop(void)
{
    pthread_mutex_lock(&test_mu);
    int f = test_failures;
    pthread_mutex_unlock(&test_mu);
    fprintf(stderr, "%s: %s: %d failure(s)\n", test_suite, test_running, f > 0 ? f : 1);
    exit(1);
}

/**
 * @brief Runs the test named on the command line and returns the exit status for main().
 *
 * Reads the arguments in order: `--list` prints every test name on stdout, one per line, and
 * returns 0 at once; `--run NAME` selects NAME (a later `--run` replaces it); anything else is a
 * usage error. With a name selected, it runs, in table order, every entry of @p t with that name,
 * then prints `SUITE: NAME passed` on stdout, or `SUITE: NAME: N failure(s)` on stderr.
 *
 * @param argc   main()'s argc.
 * @param argv   main()'s argv.
 * @param t      The test table.
 * @param n      The number of entries in @p t.
 * @param suite  The suite's name, for the usage and summary lines.
 * @return 0 when the test passed or after `--list`; 1 when a CHECK() failed; 2 on a usage error
 *         (a usage line on stderr) or when no entry has the name (`no such test: NAME` on stderr).
 */
static inline int test_main(int argc, char **argv, const struct test_case *t, size_t n,
                            const char *suite)
{
    const char *only = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--list") == 0) {
            for (size_t k = 0; k < n; ++k) {
                puts(t[k].name);
            }
            return 0;
        }
        if (strcmp(argv[i], "--run") == 0 && i + 1 < argc) {
            only = argv[++i];
            continue;
        }
        fprintf(stderr, "usage: %s [--list | --run NAME]\n", suite);
        return 2;
    }
    if (!only) {
        fprintf(stderr, "usage: %s [--list | --run NAME]\n", suite);
        return 2;
    }
    size_t ran = 0;
    test_suite = suite;
    test_running = only;
    for (size_t k = 0; k < n; ++k) {
        if (strcmp(only, t[k].name) != 0) {
            continue;
        }
        t[k].fn();
        ++ran;
    }
    if (ran == 0) {
        fprintf(stderr, "no such test: %s\n", only);
        return 2;
    }
    pthread_mutex_lock(&test_mu);
    int f = test_failures;
    pthread_mutex_unlock(&test_mu);
    if (f) {
        fprintf(stderr, "%s: %s: %d failure(s)\n", suite, only, f);
        return 1;
    }
    printf("%s: %s passed\n", suite, only);
    return 0;
}

#endif

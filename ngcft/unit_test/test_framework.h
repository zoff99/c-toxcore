/*
 * test_framework.h - tiny unit-test framework for the ngcft unit tests.
 *
 * Modelled on ngc_ppeerlist/unit_test/test_framework.h: each test is a
 * bool function, RUN_TEST() runs it in a forked child so a crash only
 * fails that one test, and test_summary() prints counts and appends a
 * grand-total line for the Makefile to aggregate.
 *
 * A test returns true on success; the T_ASSERT_* macros print a message
 * and return false on the first failed check.
 */
#ifndef TEST_FRAMEWORK_H
#define TEST_FRAMEWORK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>

#define C_RESET "\033[0m"
#define C_BOLD  "\033[1m"
#define C_RED   "\033[31m"
#define C_GREEN "\033[32m"
#define C_CYAN  "\033[36m"

static int _tests_run    = 0;
static int _tests_passed = 0;
static int _tests_failed = 0;

static int  _suites_run      = 0;
static int  _suites_failed   = 0;
static int  _suite_fail_base = 0;
static bool _suite_active    = false;

static inline void _tf_close_active_suite(void)
{
    if (_suite_active)
    {
        if (_tests_failed > _suite_fail_base)
        {
            _suites_failed++;
        }

        _suite_active = false;
    }
}

#define T_ASSERT_TRUE(expr, msg) \
    do \
    { \
        if (!(expr)) \
        { \
            printf(C_RED "      assertion failed: %s\n" C_RESET, (msg)); \
            printf("        at %s:%d: %s\n", __func__, __LINE__, #expr); \
            return false; \
        } \
    } while (0)

#define T_ASSERT_FALSE(expr, msg) T_ASSERT_TRUE(!(expr), msg)

#define T_ASSERT_INT_EQ(a, b, msg) \
    do \
    { \
        long long _a = (long long)(a); \
        long long _b = (long long)(b); \
        if (_a != _b) \
        { \
            printf(C_RED "      assertion failed: %s\n" C_RESET, (msg)); \
            printf("        at %s:%d: got %lld, want %lld\n", \
                   __func__, __LINE__, _a, _b); \
            return false; \
        } \
    } while (0)

#define T_ASSERT_INT_GT(a, b, msg) \
    do \
    { \
        long long _a = (long long)(a); \
        long long _b = (long long)(b); \
        if (_a <= _b) \
        { \
            printf(C_RED "      assertion failed: %s\n" C_RESET, (msg)); \
            printf("        at %s:%d: got %lld, want > %lld\n", \
                   __func__, __LINE__, _a, _b); \
            return false; \
        } \
    } while (0)

#define T_ASSERT_PTR_NOT_NULL(p, msg) \
    do \
    { \
        if ((p) == NULL) \
        { \
            printf(C_RED "      assertion failed: %s\n" C_RESET, (msg)); \
            printf("        at %s:%d: pointer is NULL\n", __func__, __LINE__); \
            return false; \
        } \
    } while (0)

#define T_ASSERT_MEM_EQ(a, b, n, msg) \
    do \
    { \
        if (memcmp((a), (b), (n)) != 0) \
        { \
            printf(C_RED "      assertion failed: %s\n" C_RESET, (msg)); \
            printf("        at %s:%d: memory differs (%zu bytes)\n", \
                   __func__, __LINE__, (size_t)(n)); \
            return false; \
        } \
    } while (0)

/* Read everything from a pipe into a malloc'd buffer (caller frees). */
__attribute__((unused)) static char *_tf_read_all(int fd, size_t *out_len)
{
    size_t cap = 8192;
    size_t len = 0;
    char *buf = (char *)malloc(cap);

    if (buf == NULL)
    {
        close(fd);
        *out_len = 0;
        return NULL;
    }

    for (;;)
    {
        if (len + 4096 > cap)
        {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);

            if (nb == NULL)
            {
                break;
            }

            buf = nb;
        }

        ssize_t r = read(fd, buf + len, 4096);

        if (r < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            break;
        }

        if (r == 0)
        {
            break;
        }

        len += (size_t)r;
    }

    close(fd);
    *out_len = len;
    return buf;
}

__attribute__((unused)) static void _tf_print_indented(const char *buf, size_t len)
{
    size_t i = 0;

    while (i < len)
    {
        fputs("        ", stdout);

        while (i < len && buf[i] != '\n')
        {
            fputc(buf[i], stdout);
            i++;
        }

        fputc('\n', stdout);

        if (i < len && buf[i] == '\n')
        {
            i++;
        }
    }
}

typedef bool (*_tf_test_fn)(void);

/* Run one test in a forked child; capture its output; report PASS/FAIL.
 * A crashing child fails only this test, never the whole binary. */
__attribute__((unused)) static void _tf_run_isolated(const char *name, _tf_test_fn fn)
{
    _tests_run++;

    fflush(stdout);
    fflush(stderr);

    int pipefd[2];

    if (pipe(pipefd) != 0)
    {
        /* No pipe available: run in-process as a fallback. */
        printf("    %-50s", name);

        if (fn())
        {
            _tests_passed++;
            printf(C_GREEN "PASS\n" C_RESET);
        }
        else
        {
            _tests_failed++;
            printf(C_RED "FAIL\n" C_RESET);
        }

        return;
    }

    pid_t pid = fork();

    if (pid == -1)
    {
        printf("    %-50s" C_RED "FAIL (fork error)\n" C_RESET, name);
        _tests_failed++;
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }

    if (pid == 0)
    {
        /* Child: run the test, exit 0 on pass / 1 on fail. */
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);

        bool ok = fn();
        /* exit() (not _exit) so sanitizer atexit handlers - e.g. ASan's
         * leak check - run for each isolated test. Safe: the parent is
         * single-threaded at fork time. */
        exit(ok ? 0 : 1);
    }

    /* Parent: collect output and the exit status. */
    close(pipefd[1]);

    size_t out_len = 0;
    char *out = _tf_read_all(pipefd[0], &out_len);

    int status = 0;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
    {
        _tests_passed++;
        printf("    %-50s" C_GREEN "PASS\n" C_RESET, name);
    }
    else
    {
        _tests_failed++;

        if (WIFSIGNALED(status))
        {
            int sig = WTERMSIG(status);
            const char *why =
                (sig == SIGABRT) ? "SIGABRT" :
                (sig == SIGSEGV) ? "SIGSEGV" : "crashed";

            printf("    %-50s" C_RED "FAIL (%s, signal %d)\n" C_RESET,
                   name, why, sig);
        }
        else
        {
            printf("    %-50s" C_RED "FAIL (exit %d)\n" C_RESET,
                   name, WEXITSTATUS(status));
        }

        if (out != NULL && out_len > 0)
        {
            _tf_print_indented(out, out_len);
        }
    }

    free(out);
}

#define RUN_TEST(fn) _tf_run_isolated(#fn, fn)

/* Run a test in-process (no fork). Use this for tests that spawn their
 * own threads: ThreadSanitizer does not support creating threads in a
 * forked child, so those tests must not be isolated via fork(). */
__attribute__((unused)) static void _tf_run_direct(const char *name, _tf_test_fn fn)
{
    _tests_run++;
    printf("    %-50s", name);
    fflush(stdout);

    if (fn())
    {
        _tests_passed++;
        printf(C_GREEN "PASS\n" C_RESET);
    }
    else
    {
        _tests_failed++;
        printf(C_RED "FAIL\n" C_RESET);
    }
}

#define RUN_TEST_DIRECT(fn) _tf_run_direct(#fn, fn)

#define TEST_SUITE(name) \
    do \
    { \
        _tf_close_active_suite(); \
        printf(C_CYAN "  [%s]\n" C_RESET, (name)); \
        _suites_run++; \
        _suite_fail_base = _tests_failed; \
        _suite_active = true; \
    } while (0)

#define SUITE_END() \
    do \
    { \
        _tf_close_active_suite(); \
        printf("\n"); \
    } while (0)

static inline int test_summary(const char *label)
{
    _tf_close_active_suite();

    printf(C_BOLD "  -------------------------------------------\n" C_RESET);

    if (_tests_failed == 0)
    {
        printf(C_GREEN C_BOLD "  OK  %s:  %d / %d passed\n" C_RESET,
               label, _tests_passed, _tests_run);
    }
    else
    {
        printf(C_RED C_BOLD "  XX  %s:  %d / %d passed,  %d FAILED\n" C_RESET,
               label, _tests_passed, _tests_run, _tests_failed);
    }

    printf(C_BOLD "  -------------------------------------------\n" C_RESET);
    printf("  Total:   %d\n", _tests_run);
    printf("  Passed:  %d\n", _tests_passed);
    printf("  Failed:  %d\n", _tests_failed);

    const char *grand_file = getenv("TEST_GRAND_FILE");

    if (grand_file != NULL && grand_file[0] != '\0')
    {
        FILE *f = fopen(grand_file, "a");

        if (f != NULL)
        {
            fprintf(f, "%d %d %d %d %d\n",
                    _tests_run, _tests_passed, _tests_failed,
                    _suites_run, _suites_failed);
            fclose(f);
        }
    }

    return (_tests_failed > 0 || _suites_failed > 0) ? 1 : 0;
}

#endif

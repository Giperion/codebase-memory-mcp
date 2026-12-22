/*
 * test_framework.h — Minimal C test framework.
 *
 *   TEST(my_test) {
 *       ASSERT_EQ(1 + 1, 2);
 *       PASS();
 *   }
 *
 *   SUITE(my_suite) {
 *       RUN_TEST(my_test);
 *   }
 *
 * SUITE() registers the suite with the runner (test_main.c): nothing else to do.
 */
#ifndef TEST_FRAMEWORK_H
#define TEST_FRAMEWORK_H

#include <direct.h>
#include <io.h>
#include <math.h>
#include <process.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Defined in test_main.c ────────────────────────────────────── */

extern int tf_pass_count;
extern int tf_fail_count;
extern int tf_skip_count;

/* False when the command line does not select this test. */
bool tf_test_selected(const char *test);

/* Full path of the running test executable, for tests that start it again. */
extern const char *cbm_test_program_path;

/* ── Color helpers ─────────────────────────────────────────────── */

static inline const char *tf_green(void) {
    return _isatty(1) ? "\033[32m" : "";
}
static inline const char *tf_red(void) {
    return _isatty(1) ? "\033[31m" : "";
}
static inline const char *tf_dim(void) {
    return _isatty(1) ? "\033[90m" : "";
}
static inline const char *tf_reset(void) {
    return _isatty(1) ? "\033[0m" : "";
}

/* ── Test definition ───────────────────────────────────────────── */

#define TEST(name) static int test_##name(void)

#define PASS() return 0

/* Hard failure with a message — for setup/environment failures that must NOT be
 * silently skipped (a test that cannot establish its preconditions has FAILED,
 * not "skipped"). Mirrors the ASSERT failure path (red FAIL + file:line). */
#define FAIL(reason)                                                                          \
    do {                                                                                      \
        printf("  %sFAIL%s %s:%d: %s\n", tf_red(), tf_reset(), __FILE__, __LINE__, (reason)); \
        return 1;                                                                             \
    } while (0)

/* The ONLY tolerable skip: the machine cannot provide what the test needs (for
 * example the right to create symbolic links). Give the reason. */
#define SKIP_PLATFORM(reason)                                    \
    do {                                                         \
        printf("%sSKIP%s (%s)\n", tf_dim(), tf_reset(), reason); \
        tf_skip_count++;                                         \
        return -1;                                               \
    } while (0)

/* ── Assertions ────────────────────────────────────────────────── */

#define ASSERT(cond)                                                                           \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            printf("  %sFAIL%s %s:%d: ASSERT(%s)\n", tf_red(), tf_reset(), __FILE__, __LINE__, \
                   #cond);                                                                     \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

#define ASSERT_EQ(a, b)                                                                         \
    do {                                                                                        \
        long long _a = (long long)(a), _b = (long long)(b);                                     \
        if (_a != _b) {                                                                         \
            printf("  %sFAIL%s %s:%d: %s == %lld, expected %s == %lld\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b);                                         \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

#define ASSERT_NEQ(a, b)                                                                       \
    do {                                                                                       \
        long long _a = (long long)(a), _b = (long long)(b);                                    \
        if (_a == _b) {                                                                        \
            printf("  %sFAIL%s %s:%d: %s == %s (both %lld)\n", tf_red(), tf_reset(), __FILE__, \
                   __LINE__, #a, #b, _a);                                                      \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

#define ASSERT_GT(a, b)                                                                   \
    do {                                                                                  \
        long long _a = (long long)(a), _b = (long long)(b);                               \
        if (_a <= _b) {                                                                   \
            printf("  %sFAIL%s %s:%d: %s (%lld) not > %s (%lld)\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b);                                   \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

#define ASSERT_GTE(a, b)                                                                   \
    do {                                                                                   \
        long long _a = (long long)(a), _b = (long long)(b);                                \
        if (_a < _b) {                                                                     \
            printf("  %sFAIL%s %s:%d: %s (%lld) not >= %s (%lld)\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b);                                    \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

#define ASSERT_LT(a, b)                                                                   \
    do {                                                                                  \
        long long _a = (long long)(a), _b = (long long)(b);                               \
        if (_a >= _b) {                                                                   \
            printf("  %sFAIL%s %s:%d: %s (%lld) not < %s (%lld)\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b);                                   \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

#define ASSERT_LTE(a, b)                                                                   \
    do {                                                                                   \
        long long _a = (long long)(a), _b = (long long)(b);                                \
        if (_a > _b) {                                                                     \
            printf("  %sFAIL%s %s:%d: %s (%lld) not <= %s (%lld)\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b);                                    \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

#define ASSERT_STR_EQ(a, b)                                                                \
    do {                                                                                   \
        const char *_a = (a), *_b = (b);                                                   \
        if (_a == NULL && _b == NULL)                                                      \
            break;                                                                         \
        if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {                             \
            printf("  %sFAIL%s %s:%d: \"%s\" != \"%s\"\n", tf_red(), tf_reset(), __FILE__, \
                   __LINE__, _a ? _a : "(null)", _b ? _b : "(null)");                      \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

#define ASSERT_STR_NEQ(a, b)                                                                    \
    do {                                                                                        \
        const char *_a = (a), *_b = (b);                                                        \
        if (_a != NULL && _b != NULL && strcmp(_a, _b) == 0) {                                  \
            printf("  %sFAIL%s %s:%d: strings equal: \"%s\"\n", tf_red(), tf_reset(), __FILE__, \
                   __LINE__, _a);                                                               \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

#define ASSERT_NULL(a)                                                                             \
    do {                                                                                           \
        if ((a) != NULL) {                                                                         \
            printf("  %sFAIL%s %s:%d: %s is not NULL\n", tf_red(), tf_reset(), __FILE__, __LINE__, \
                   #a);                                                                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_NOT_NULL(a)                                                                     \
    do {                                                                                       \
        if ((a) == NULL) {                                                                     \
            printf("  %sFAIL%s %s:%d: %s is NULL\n", tf_red(), tf_reset(), __FILE__, __LINE__, \
                   #a);                                                                        \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

#define ASSERT_TRUE(a) ASSERT(a)
#define ASSERT_FALSE(a) ASSERT(!(a))

#define ASSERT_MEM_EQ(a, b, n)                                                             \
    do {                                                                                   \
        if (memcmp((a), (b), (n)) != 0) {                                                  \
            printf("  %sFAIL%s %s:%d: memory differs (%zu bytes)\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, (size_t)(n));                                       \
            return 1;                                                                      \
        }                                                                                  \
    } while (0)

#define ASSERT_FLOAT_EQ(a, b, eps)                                                               \
    do {                                                                                         \
        double _a = (double)(a), _b = (double)(b);                                               \
        if (fabs(_a - _b) > (eps)) {                                                             \
            printf("  %sFAIL%s %s:%d: %s (%g) != %s (%g) within eps %g\n", tf_red(), tf_reset(), \
                   __FILE__, __LINE__, #a, _a, #b, _b, (double)(eps));                           \
            return 1;                                                                            \
        }                                                                                        \
    } while (0)

/* ── Test runner ───────────────────────────────────────────────── */

#define RUN_TEST(name)                                    \
    do {                                                  \
        if (!tf_test_selected(#name)) {                   \
            break;                                        \
        }                                                 \
        printf("  %-55s ", #name);                        \
        fflush(stdout);                                   \
        int _result = test_##name();                      \
        if (_result == 0) {                               \
            printf("%sPASS%s\n", tf_green(), tf_reset()); \
            tf_pass_count++;                              \
        } else if (_result == -1) {                       \
            /* skip — already printed */                  \
        } else {                                          \
            tf_fail_count++;                              \
        }                                                 \
    } while (0)

/* ── Suites ────────────────────────────────────────────────────── */

void tf_register_suite(const char *name, void (*run)(void));

#define SUITE(name)                                                       \
    static void suite_##name(void);                                       \
    static void __attribute__((constructor)) register_suite_##name(void) { \
        tf_register_suite(#name, suite_##name);                           \
    }                                                                     \
    static void suite_##name(void)

/* ── Child processes ───────────────────────────────────────────── */

/* TEST_ROLE(my_child) { ... } is a "main" of its own: the runner calls it, before
 * it changes anything in the process, when started with argv[1] = "my_child".
 * Spawn it as { cbm_test_program_path, "my_child", ..., NULL }; it returns the
 * exit code. */
void tf_register_role(const char *name, int (*run)(int argc, char **argv));

#define TEST_ROLE(name)                                                  \
    static int role_##name(int argc, char **argv);                       \
    static void __attribute__((constructor)) register_role_##name(void) { \
        tf_register_role(#name, role_##name);                            \
    }                                                                    \
    static int role_##name(int argc, char **argv)

#endif /* TEST_FRAMEWORK_H */

/*
 * test_platform.c — Tests for foundation/platform, compat and compat_regex.
 */
#include "test_framework.h"
#include "../src/foundation/compat.h" /* cbm_setenv / cbm_unsetenv (Windows-portable) */
#include "../src/foundation/compat_fs.h"
#include "../src/foundation/compat_regex.h"
#include "../src/foundation/constants.h"
#include "../src/foundation/compat_thread.h"
#include "../src/foundation/mem_core.h"
#include "../src/foundation/platform.h"
#include "../src/foundation/platform_internal.h"
#include <stdatomic.h>
#include <stdlib.h>

enum { PLATFORM_TIME_THREADS = 8 };
enum { PLATFORM_MKDTEMP_THREADS = 8, PLATFORM_MKDTEMP_ITERATIONS = 32 };

#include <stdio.h>
#include <string.h>
#include <psapi.h>

/* Store DB paths embed full repo-path-derived project names; deep repo or
 * runner paths overflow the legacy 260-char limit. The compat file layer must
 * carry absolute paths of any length (extended-length \\?\ form). */
TEST(platform_file_apis_survive_max_path_overflow) {
    char base[CBM_SZ_512];
    int written = snprintf(base, sizeof(base), "/tmp/cbm-longpath-XXXXXX");
    ASSERT_TRUE(written > 0 && written < (int)sizeof(base));
    ASSERT_NOT_NULL(cbm_mkdtemp(base));

    enum { LONG_SEGMENTS = 5 };
    static const char segment[] = "segment-abcdefghijklmnopqrstuvwxyz0123456789-abcdefghijklmnop";
    char deep[CBM_SZ_1K];
    written = snprintf(deep, sizeof(deep), "%s", base);
    ASSERT_TRUE(written > 0 && written < (int)sizeof(deep));
    for (int index = 0; index < LONG_SEGMENTS; index++) {
        written = snprintf(deep + strlen(deep), sizeof(deep) - strlen(deep), "/%s", segment);
        ASSERT_TRUE(written > 0);
    }
    ASSERT_TRUE(strlen(deep) > 300);
    ASSERT_TRUE(cbm_mkdir_p(deep, 0700));

    char file_path[CBM_SZ_1K];
    written = snprintf(file_path, sizeof(file_path), "%s/store.db", deep);
    ASSERT_TRUE(written > 0 && written < (int)sizeof(file_path));
    FILE *file = cbm_fopen(file_path, "wb");
    ASSERT_NOT_NULL(file);
    ASSERT_GTE(fputs("deep\n", file), 0);
    ASSERT_EQ(fclose(file), 0);
    ASSERT_TRUE(cbm_file_exists(file_path));
    ASSERT_TRUE(cbm_is_dir(deep));
    ASSERT_EQ(cbm_unlink(file_path), 0);
    char cursor[CBM_SZ_1K];
    (void)snprintf(cursor, sizeof(cursor), "%s", deep);
    for (int index = 0; index < LONG_SEGMENTS; index++) {
        ASSERT_EQ(cbm_rmdir(cursor), 0);
        char *slash = strrchr(cursor, '/');
        ASSERT_NOT_NULL(slash);
        *slash = '\0';
    }
    (void)cbm_rmdir(base);
    PASS();
}

/* Worker staging files land under CBM_CACHE_DIR, which users may place at
 * non-ASCII paths. The templates must round-trip through the wide APIs; the
 * ANSI CRT (_mktemp/_open) mangles UTF-8 bytes and fails. */
TEST(platform_mkstemp_and_mkdtemp_survive_non_ascii_directory) {
    char base[CBM_SZ_256];
    int written = snprintf(base, sizeof(base), "/tmp/cbm-utf8-Ã©Ã¨-XXXXXX");
    ASSERT_TRUE(written > 0 && written < (int)sizeof(base));
    ASSERT_NOT_NULL(cbm_mkdtemp(base));

    char file_template[CBM_SZ_512];
    written = snprintf(file_template, sizeof(file_template), "%s/.probe-XXXXXX", base);
    ASSERT_TRUE(written > 0 && written < (int)sizeof(file_template));
    int descriptor = cbm_mkstemp(file_template);
    bool created = descriptor >= 0;
    if (created) {
        _close(descriptor);
        (void)cbm_unlink(file_template);
    }
    (void)cbm_rmdir(base);
    ASSERT_TRUE(created);
    /* The returned path must keep the caller's UTF-8 directory intact. */
    ASSERT_NOT_NULL(strstr(file_template, "Ã©Ã¨"));
    PASS();
}

TEST(platform_mkstemp_retained_files_exceed_crt_namespace) {
    char base[CBM_SZ_256] = "/tmp/cbm-many-temp-XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(base));
    char paths[64][CBM_SZ_512] = {{0}};
    int created = 0;
    for (; created < 64; created++) {
        int written =
            snprintf(paths[created], sizeof(paths[created]), "%s/.worker-log-XXXXXX", base);
        ASSERT_TRUE(written > 0 && written < (int)sizeof(paths[created]));
        int descriptor = cbm_mkstemp(paths[created]);
        ASSERT_TRUE(descriptor >= 0);
        ASSERT_EQ(_close(descriptor), 0);
    }
    for (int index = 0; index < created; index++) {
        ASSERT_EQ(cbm_unlink(paths[index]), 0);
    }
    ASSERT_EQ(cbm_rmdir(base), 0);
    PASS();
}

typedef struct {
    atomic_int *ready;
    atomic_bool *go;
    int worker_index;
    int created;
    bool ok;
    char paths[PLATFORM_MKDTEMP_ITERATIONS][CBM_SZ_512];
} platform_mkdtemp_worker_t;

static void *platform_mkdtemp_concurrent_worker(void *opaque) {
    platform_mkdtemp_worker_t *worker = opaque;
    (void)atomic_fetch_add_explicit(worker->ready, 1, memory_order_acq_rel);
    while (!atomic_load_explicit(worker->go, memory_order_acquire)) {
        atomic_signal_fence(memory_order_seq_cst);
    }
    worker->ok = true;
    for (int index = 0; index < PLATFORM_MKDTEMP_ITERATIONS; index++) {
        int written =
            snprintf(worker->paths[index], sizeof(worker->paths[index]),
                     "/tmp/cbm-mkdtemp-concurrent-%d-%d-XXXXXX", worker->worker_index, index);
        if (written <= 0 || written >= (int)sizeof(worker->paths[index]) ||
            !cbm_mkdtemp(worker->paths[index])) {
            worker->ok = false;
            break;
        }
        worker->created++;
    }
    return NULL;
}

/* Threads can enter cbm_mkdtemp simultaneously. Every request must
 * retain its own expanded path and create a distinct directory. */
TEST(platform_mkdtemp_is_thread_safe) {
    cbm_thread_t threads[PLATFORM_MKDTEMP_THREADS];
    platform_mkdtemp_worker_t workers[PLATFORM_MKDTEMP_THREADS] = {0};
    atomic_int ready;
    atomic_bool go;
    atomic_init(&ready, 0);
    atomic_init(&go, false);

    int started = 0;
    for (; started < PLATFORM_MKDTEMP_THREADS; started++) {
        workers[started].ready = &ready;
        workers[started].go = &go;
        workers[started].worker_index = started;
        if (cbm_thread_create(&threads[started], 0, platform_mkdtemp_concurrent_worker,
                              &workers[started]) != 0) {
            break;
        }
    }
    while (started == PLATFORM_MKDTEMP_THREADS &&
           atomic_load_explicit(&ready, memory_order_acquire) != PLATFORM_MKDTEMP_THREADS) {
        atomic_signal_fence(memory_order_seq_cst);
    }
    atomic_store_explicit(&go, true, memory_order_release);
    for (int index = 0; index < started; index++) {
        (void)cbm_thread_join(&threads[index]);
    }

    bool all_ok = started == PLATFORM_MKDTEMP_THREADS;
    for (int index = 0; index < started; index++) {
        all_ok =
            all_ok && workers[index].ok && workers[index].created == PLATFORM_MKDTEMP_ITERATIONS;
        for (int path_index = 0; path_index < workers[index].created; path_index++) {
            all_ok = all_ok && cbm_is_dir(workers[index].paths[path_index]);
            (void)cbm_rmdir(workers[index].paths[path_index]);
        }
    }
    ASSERT_TRUE(all_ok);
    PASS();
}

static void *platform_wait_for_event(void *event) {
    (void)WaitForSingleObject((HANDLE)event, INFINITE);
    return NULL;
}

static size_t platform_own_memory(void) {
    PROCESS_MEMORY_COUNTERS memory = {0};
    (void)GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory));
    return memory.PagefileUsage;
}

/* A thread may use a deep stack, but takes no memory for it before that. */
TEST(platform_thread_takes_no_memory_for_an_unused_stack) {
    enum { THREADS = 32, MOST_EACH = 1024 * 1024 };
    cbm_thread_t threads[THREADS];
    HANDLE go = CreateEventW(NULL, TRUE, FALSE, NULL);
    ASSERT_NOT_NULL(go);
    size_t before = platform_own_memory();
    int started = 0;
    while (started < THREADS && cbm_thread_create(&threads[started], 0, platform_wait_for_event, go) == 0) {
        started++;
    }
    size_t taken = platform_own_memory() - before;
    SetEvent(go);
    for (int i = 0; i < started; i++) {
        (void)cbm_thread_join(&threads[i]);
    }
    CloseHandle(go);
    ASSERT_EQ(started, THREADS);
    ASSERT_LT(taken, (size_t)THREADS * MOST_EACH);
    PASS();
}

TEST(platform_counter_scaling_avoids_intermediate_overflow) {
    const uint64_t frequency = UINT64_C(10000000);
    const uint64_t counter = UINT64_C(20000000000);

    ASSERT(cbm_platform_scale_counter_ns(counter, frequency) == UINT64_C(2000000000000));
    ASSERT(cbm_platform_scale_counter_ns(UINT64_MAX, UINT64_MAX) == UINT64_C(1000000000));
    ASSERT(cbm_platform_scale_counter_ns(UINT64_MAX, 1) == UINT64_MAX);
    PASS();
}

TEST(platform_counter_scaling_preserves_monotonic_deadlines) {
    const uint64_t frequency = UINT64_C(10000000);
    const uint64_t counter = UINT64_MAX / UINT64_C(1000000000);
    const uint64_t now_ns = cbm_platform_scale_counter_ns(counter, frequency);
    const uint64_t next_ns = cbm_platform_scale_counter_ns(counter + 1, frequency);
    const uint64_t deadline_ns = cbm_platform_scale_counter_ns(counter + 5 * frequency, frequency);

    ASSERT(next_ns >= now_ns);
    ASSERT(deadline_ns > now_ns);
    ASSERT(deadline_ns - now_ns == UINT64_C(5000000000));
    PASS();
}

typedef struct {
    atomic_int *ready;
    atomic_bool *go;
    uint64_t value;
} platform_time_worker_t;

static void *platform_time_first_call(void *opaque) {
    platform_time_worker_t *worker = opaque;
    (void)atomic_fetch_add_explicit(worker->ready, 1, memory_order_acq_rel);
    while (!atomic_load_explicit(worker->go, memory_order_acquire)) {
        atomic_signal_fence(memory_order_seq_cst);
    }
    worker->value = cbm_now_ns();
    return NULL;
}

TEST(platform_now_ns_concurrent_first_call) {
    cbm_thread_t threads[PLATFORM_TIME_THREADS];
    platform_time_worker_t workers[PLATFORM_TIME_THREADS];
    atomic_int ready;
    atomic_bool go;
    atomic_init(&ready, 0);
    atomic_init(&go, false);
    size_t created = 0;
    for (; created < PLATFORM_TIME_THREADS; created++) {
        workers[created] = (platform_time_worker_t){
            .ready = &ready,
            .go = &go,
        };
        if (cbm_thread_create(&threads[created], 0, platform_time_first_call, &workers[created]) !=
            0) {
            break;
        }
    }
    while (created == PLATFORM_TIME_THREADS &&
           atomic_load_explicit(&ready, memory_order_acquire) != PLATFORM_TIME_THREADS) {
        atomic_signal_fence(memory_order_seq_cst);
    }
    atomic_store_explicit(&go, true, memory_order_release);
    for (size_t index = 0; index < created; index++) {
        (void)cbm_thread_join(&threads[index]);
    }

    ASSERT_EQ(created, PLATFORM_TIME_THREADS);
    for (size_t index = 0; index < created; index++) {
        ASSERT_GT(workers[index].value, 0);
    }
    PASS();
}

TEST(platform_now_ns) {
    uint64_t t1 = cbm_now_ns();
    ASSERT_GT(t1, 0);
    /* Busy-wait a tiny bit */
    for (volatile int i = 0; i < 100000; i++) {}
    uint64_t t2 = cbm_now_ns();
    ASSERT_GT(t2, t1);
    PASS();
}

TEST(platform_now_ms) {
    uint64_t t1 = cbm_now_ms();
    ASSERT_GT(t1, 0);
    PASS();
}

TEST(platform_file_exists) {
    /* This test file should exist */
    ASSERT_TRUE(cbm_file_exists("tests/test_platform.c"));
    ASSERT_FALSE(cbm_file_exists("nonexistent_file_xyz.txt"));
    PASS();
}

TEST(platform_is_dir) {
    ASSERT_TRUE(cbm_is_dir("tests"));
    ASSERT_FALSE(cbm_is_dir("tests/test_platform.c"));
    ASSERT_FALSE(cbm_is_dir("nonexistent_dir"));
    PASS();
}

TEST(platform_file_size) {
    int64_t sz = cbm_file_size("tests/test_platform.c");
    ASSERT_GT(sz, 0);
    ASSERT_EQ(cbm_file_size("nonexistent_file_xyz.txt"), -1);
    PASS();
}

typedef struct {
    const char *home;
    const char *cache;
    atomic_int *ready;
    atomic_int *release;
} platform_path_thread_result_t;

static void *platform_capture_path_buffers(void *opaque) {
    platform_path_thread_result_t *result = opaque;
    result->home = cbm_get_home_dir();
    result->cache = cbm_resolve_cache_dir();
    atomic_fetch_add_explicit(result->ready, 1, memory_order_release);
    while (atomic_load_explicit(result->release, memory_order_acquire) == 0) {
        cbm_usleep(1000);
    }
    return NULL;
}

/* Requests run concurrently. Path helpers may
 * retain their historical return-pointer API, but each live thread needs
 * separate storage; process-global mutable buffers are a C data race. */
TEST(platform_path_helpers_use_per_thread_storage) {
    const char *saved_home = getenv("HOME");
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_home_copy = saved_home ? strdup(saved_home) : NULL;
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    ASSERT_EQ(cbm_setenv("HOME", "/tmp/cbm-platform-thread-home", 1), 0);
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", "/tmp/cbm-platform-thread-cache", 1), 0);

    atomic_int ready;
    atomic_int release;
    atomic_init(&ready, 0);
    atomic_init(&release, 0);
    platform_path_thread_result_t results[2] = {
        {.ready = &ready, .release = &release},
        {.ready = &ready, .release = &release},
    };
    cbm_thread_t threads[2];
    bool started0 =
        cbm_thread_create(&threads[0], 0, platform_capture_path_buffers, &results[0]) == 0;
    bool started1 =
        cbm_thread_create(&threads[1], 0, platform_capture_path_buffers, &results[1]) == 0;
    for (int spins = 0; started0 && started1 && spins < 5000 &&
                        atomic_load_explicit(&ready, memory_order_acquire) < 2;
         spins++) {
        cbm_usleep(1000);
    }
    bool both_ready = atomic_load_explicit(&ready, memory_order_acquire) == 2;
    bool separate_home =
        both_ready && results[0].home && results[1].home && results[0].home != results[1].home;
    bool separate_cache =
        both_ready && results[0].cache && results[1].cache && results[0].cache != results[1].cache;
    atomic_store_explicit(&release, 1, memory_order_release);
    if (started0) {
        (void)cbm_thread_join(&threads[0]);
    }
    if (started1) {
        (void)cbm_thread_join(&threads[1]);
    }

    if (saved_home_copy) {
        (void)cbm_setenv("HOME", saved_home_copy, 1);
    } else {
        (void)cbm_unsetenv("HOME");
    }
    if (saved_cache_copy) {
        (void)cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
    } else {
        (void)cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(saved_home_copy);
    free(saved_cache_copy);

    ASSERT_TRUE(started0);
    ASSERT_TRUE(started1);
    ASSERT_TRUE(both_ready);
    ASSERT_TRUE(separate_home);
    ASSERT_TRUE(separate_cache);
    PASS();
}

/* A configured cache root is an identity boundary. Truncating an oversized
 * value and silently using the prefix would admit/log one root while placing
 * data somewhere the user never selected. Reject it instead of falling back. */
TEST(platform_cache_dir_rejects_truncated_override) {
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    size_t length = 5000U;
    char *value = malloc(length + 1U);
    ASSERT_NOT_NULL(value);
    memcpy(value, "/tmp/", 5U);
    memset(value + 5U, 'a', length - 5U);
    value[length] = '\0';
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", value, 1), 0);

    const char *resolved = cbm_resolve_cache_dir();

    if (saved_copy) {
        (void)cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
    } else {
        (void)cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(saved_copy);
    free(value);
    ASSERT_NULL(resolved);
    PASS();
}

/* cbm_env_long reads a whole number, or says it could not.
 *
 * atoi and atol answer 0 for text they cannot read, and 0 is a real setting at
 * every place this project reads a number out of the environment. So the
 * helper reports whether the read worked instead of folding a failure into a
 * value that looks fine. */
TEST(platform_env_long_reads_a_clean_number) {
    const char *name = "CBM_TEST_ENV_LONG";
    char *saved = getenv(name) ? strdup(getenv(name)) : NULL;
    long out = 0;

    ASSERT_EQ(cbm_setenv(name, "42", 1), 0);
    ASSERT_TRUE(cbm_env_long(name, &out));
    ASSERT_EQ(out, 42);

    /* Zero is a real answer, not a failure. This is the case that made
     * CBM_INDEX_MAX_RESTARTS=0 mean 100 restarts. */
    ASSERT_EQ(cbm_setenv(name, "0", 1), 0);
    out = 999;
    ASSERT_TRUE(cbm_env_long(name, &out));
    ASSERT_EQ(out, 0);

    ASSERT_EQ(cbm_setenv(name, "-7", 1), 0);
    ASSERT_TRUE(cbm_env_long(name, &out));
    ASSERT_EQ(out, -7);

    if (saved) {
        (void)cbm_setenv(name, saved, 1);
        free(saved);
    } else {
        (void)cbm_unsetenv(name);
    }
    PASS();
}

TEST(platform_env_long_refuses_what_it_cannot_read) {
    const char *name = "CBM_TEST_ENV_LONG";
    char *saved = getenv(name) ? strdup(getenv(name)) : NULL;

    /* Every one of these used to answer 0 through atol. */
    const char *unreadable[] = {
        "abc",
        "30s",
        " 30",
        "30 ",
        "",
        "1e3",
        "0x10",
        "+ 30",
        "--3",
        "3.5",
        "99999999999999999999999999",
    };
    for (size_t i = 0; i < sizeof(unreadable) / sizeof(unreadable[0]); i++) {
        ASSERT_EQ(cbm_setenv(name, unreadable[i], 1), 0);
        long out = 1234; /* a value the helper must not touch */
        if (cbm_env_long(name, &out)) {
            printf("  \"%s\" was read as %ld\n", unreadable[i], out);
        }
        ASSERT_TRUE(!cbm_env_long(name, &out));
        ASSERT_EQ(out, 1234);
    }

    /* A variable nobody set answers false too. */
    ASSERT_EQ(cbm_unsetenv(name), 0);
    long out = 555;
    ASSERT_TRUE(!cbm_env_long(name, &out));
    ASSERT_EQ(out, 555);

    /* A NULL destination is refused rather than written through. */
    ASSERT_EQ(cbm_setenv(name, "5", 1), 0);
    ASSERT_TRUE(!cbm_env_long(name, NULL));

    if (saved) {
        (void)cbm_setenv(name, saved, 1);
        free(saved);
    } else {
        (void)cbm_unsetenv(name);
    }
    PASS();
}

/* A Windows PATH runs past the fixed buffers of cbm_safe_getenv's callers, so
 * cbm_env_dup (#221) must return any length, keep "" apart from unset, and carry
 * characters outside the ANSI code page. */
TEST(platform_env_dup_returns_values_of_any_length) {
    static const char name[] = "CBM_TEST_ENV_DUP";
    enum { LONG_VALUE = 10000 };
    char value[LONG_VALUE + 1];
    memset(value, 'p', LONG_VALUE);
    memcpy(value, "\xe6\x97\xa5\xe6\x9c\xac", 6);
    value[LONG_VALUE] = '\0';
    ASSERT_EQ(cbm_setenv(name, value, 1), 0);
    char *copy = cbm_env_dup(name);
    bool long_ok = copy && strcmp(copy, value) == 0;
    cbm_free(CBM_MEM_CLASS_OTHER, copy);

    /* The CRT deletes a variable set to ""; the process environment keeps it. */
    ASSERT_TRUE(SetEnvironmentVariableA(name, ""));
    copy = cbm_env_dup(name);
    bool empty_ok = copy && copy[0] == '\0';
    cbm_free(CBM_MEM_CLASS_OTHER, copy);

    ASSERT_EQ(cbm_unsetenv(name), 0);
    copy = cbm_env_dup(name);
    bool unset_ok = copy == NULL;
    cbm_free(CBM_MEM_CLASS_OTHER, copy);

    ASSERT_TRUE(long_ok);
    ASSERT_TRUE(empty_ok);
    ASSERT_TRUE(unset_ok);
    PASS();
}

/* cbm_safe_getenv reads Windows' wide environment as UTF-8. Its matching
 * setter must update that same wide environment; _putenv_s alone interprets
 * UTF-8 path bytes through the active ANSI code page. */
TEST(platform_setenv_preserves_utf8_in_wide_environment) {
    static const char utf8[] = "C:/cbm-cache-\xce\x94-\xe6\x97\xa5\xe6\x9c\xac-\xe4\xb8\x81";
    static const wchar_t wide[] = L"C:/cbm-cache-\u0394-\u65e5\u672c-\u4e01";
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", utf8, 1), 0);
    wchar_t observed_wide[128];
    ASSERT_EQ(GetEnvironmentVariableW(L"CBM_CACHE_DIR", observed_wide, 128), (DWORD)(wcslen(wide)));
    ASSERT_EQ(wcscmp(observed_wide, wide), 0);
    char observed_utf8[128];
    ASSERT_NOT_NULL(cbm_safe_getenv("CBM_CACHE_DIR", observed_utf8, sizeof(observed_utf8), NULL));
    ASSERT_STR_EQ(observed_utf8, utf8);
    /* Narrow getenv must agree with the CRT's active ANSI code page. */
    char expected_narrow[128];
    ASSERT_GT(WideCharToMultiByte(CP_ACP, 0, wide, -1, expected_narrow,
                                  (int)sizeof(expected_narrow), NULL, NULL),
              0);
    const char *observed_narrow = getenv("CBM_CACHE_DIR");
    ASSERT_NOT_NULL(observed_narrow);
    ASSERT_STR_EQ(observed_narrow, expected_narrow);
    (void)cbm_unsetenv("CBM_CACHE_DIR");
    PASS();
}

/* Empty and absent variables have different fallback semantics. In
 * particular, an explicitly empty CBM_CACHE_DIR means "use the default"; it
 * must not be misreported as a failed wide-environment read. Unset is also
 * required to stay idempotent because test and process cleanup call it after
 * partially initialized paths. */
TEST(platform_windows_empty_environment_is_read_and_unset_idempotently) {
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", "", 1), 0);
    char observed[9] = "sentinel";
    ASSERT_NOT_NULL(cbm_safe_getenv("CBM_CACHE_DIR", observed, sizeof(observed), "fallback"));
    ASSERT_STR_EQ(observed, "");
    ASSERT_EQ(cbm_unsetenv("CBM_CACHE_DIR"), 0);
    ASSERT_EQ(cbm_unsetenv("CBM_CACHE_DIR"), 0);
    PASS();
}

/* CBM_WORKERS overrides cbm_default_worker_count. */
TEST(platform_default_workers_env_override) {
    cbm_setenv("CBM_WORKERS", "4", 1);
    int n = cbm_default_worker_count(true);
    ASSERT_EQ(n, 4);
    /* initial=false should also honor the explicit override. */
    int m = cbm_default_worker_count(false);
    ASSERT_EQ(m, 4);
    cbm_unsetenv("CBM_WORKERS");
    PASS();
}

TEST(platform_default_workers_env_invalid) {
    /* Out-of-range values (< 1 or > 256) and non-numeric strings
     * fall back to the default. */
    int baseline = cbm_default_worker_count(true);
    ASSERT_GT(baseline, 0);

    cbm_setenv("CBM_WORKERS", "0", 1);
    ASSERT_EQ(cbm_default_worker_count(true), baseline);

    cbm_setenv("CBM_WORKERS", "-1", 1);
    ASSERT_EQ(cbm_default_worker_count(true), baseline);

    cbm_setenv("CBM_WORKERS", "9999", 1);
    ASSERT_EQ(cbm_default_worker_count(true), baseline);

    cbm_setenv("CBM_WORKERS", "not-a-number", 1);
    ASSERT_EQ(cbm_default_worker_count(true), baseline);

    cbm_unsetenv("CBM_WORKERS");
    PASS();
}

TEST(platform_default_workers_env_unset) {
    cbm_unsetenv("CBM_WORKERS");
    cbm_system_info_t info = cbm_system_info();
    ASSERT_EQ(cbm_default_worker_count(true), info.total_cores);
    PASS();
}

TEST(platform_system_info) {
    cbm_system_info_t info = cbm_system_info();
    ASSERT_GT(info.total_cores, 0);
    ASSERT_GT(info.total_ram, 0);
    PASS();
}

/* ── compat_regex: compile-size guard ──────────────────────────── */

static uint64_t regex_units_ere(const char *pattern) {
    return cbm_regcomp_estimate_units(pattern, CBM_REG_EXTENDED);
}

static uint64_t regex_units_bre(const char *pattern) {
    return cbm_regcomp_estimate_units(pattern, 0);
}

/* Writes "(a|b|c|...)" with `branches` one-letter alternatives into buf, which
 * must hold 2 * branches + 2 bytes. */
static void regex_one_letter_alternation(char *buf, int branches) {
    char *w = buf;
    *w++ = '(';
    for (int i = 0; i < branches; i++) {
        if (i) {
            *w++ = '|';
        }
        *w++ = (char)('a' + i % 26);
    }
    *w++ = ')';
    *w = '\0';
}

/* Both regex backends expand `X{m,n}` into n copies of X at compile time, so
 * nested intervals multiply and a 25-byte pattern can ask for millions of
 * atoms. The wrapper sizes the pattern first and refuses one over the budget
 * with CBM_REG_ETOOBIG before the platform compiler allocates anything, so
 * there is nothing to free on refusal. The over-budget shapes here are small
 * enough that an unguarded compile would still only cost tens of MB. */
TEST(regex_compile_refuses_oversized_expansion) {
    cbm_regex_t re;
    /* 14^4 = 38,416 expanded atoms from 25 bytes: over the 32,768-unit budget. */
    const char *nested = "((((a){14}){14}){14}){14}";
    ASSERT_EQ(cbm_regcomp(&re, nested, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_ETOOBIG);
    /* Every flag set the call sites use is refused the same way. */
    ASSERT_EQ(cbm_regcomp(&re, nested, CBM_REG_EXTENDED), CBM_REG_ETOOBIG);
    ASSERT_EQ(cbm_regcomp(&re, nested, CBM_REG_EXTENDED | CBM_REG_NOSUB | CBM_REG_ICASE),
              CBM_REG_ETOOBIG);
    /* A repeated alternation multiplies too: (16 + 16*16/8) x 255 x 3 = 36,720. */
    ASSERT_EQ(cbm_regcomp(&re, "((a|b|c|d|e|f|g|h|i|j|k|l|m|n|o|p){255}){3}",
                          CBM_REG_EXTENDED | CBM_REG_NOSUB),
              CBM_REG_ETOOBIG);
    /* A plain alternation just over the budget: 509 one-letter branches cost
     * 509 + 509*509/8 = 32,894 units; 508 cost 32,766 and stay accepted. */
    char alts[2 * 509 + 2];
    regex_one_letter_alternation(alts, 509);
    ASSERT_EQ(regex_units_ere(alts), 32894);
    ASSERT_EQ(cbm_regcomp(&re, alts, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_ETOOBIG);
    regex_one_letter_alternation(alts, 508);
    ASSERT_EQ(regex_units_ere(alts), 32766);
    ASSERT_LTE(regex_units_ere(alts), (uint64_t)CBM_REGEX_COMPILE_BUDGET_UNITS);
    /* Bounds too large to represent saturate instead of wrapping around. */
    ASSERT_EQ(cbm_regcomp(&re, "(a{99999999999999999999}){99999999999999999999}",
                          CBM_REG_EXTENDED | CBM_REG_NOSUB),
              CBM_REG_ETOOBIG);
    /* Nesting deeper than the sizing pass tracks is refused, not recursed into. */
    char deep[2 * 70 + 2];
    memset(deep, '(', 70);
    deep[70] = 'a';
    memset(deep + 71, ')', 70);
    deep[141] = '\0';
    ASSERT_EQ(cbm_regcomp(&re, deep, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_ETOOBIG);
    PASS();
}

/* The same nested shape one step under the budget (13^4 = 28,561 units)
 * compiles and matches, so the refusal starts only past the budget. */
TEST(regex_compile_accepts_expansion_under_budget) {
    cbm_regex_t re;
    ASSERT_EQ(regex_units_ere("((((a){13}){13}){13}){13}"), 28561);
    ASSERT_EQ(cbm_regcomp(&re, "((((a){13}){13}){13}){13}", CBM_REG_EXTENDED | CBM_REG_NOSUB),
              CBM_REG_OK);
    char *subject = malloc(28561 + 1);
    ASSERT_NOT_NULL(subject);
    memset(subject, 'a', 28561);
    subject[28561] = '\0';
    ASSERT_EQ(cbm_regexec(&re, subject, 0, NULL, 0), CBM_REG_OK);
    subject[28560] = '\0'; /* 28,560 a's: one short of 13^4 */
    ASSERT_EQ(cbm_regexec(&re, subject, 0, NULL, 0), CBM_REG_NOMATCH);
    free(subject);
    cbm_regfree(&re);
    PASS();
}

/* A pattern longer than CBM_REGEX_PATTERN_MAX_BYTES is refused outright; one
 * exactly at the cap still compiles (a literal at the cap is exactly the unit
 * budget, which is accepted). */
TEST(regex_compile_refuses_overlong_pattern) {
    cbm_regex_t re;
    char *pattern = malloc(CBM_REGEX_PATTERN_MAX_BYTES + 2);
    ASSERT_NOT_NULL(pattern);
    memset(pattern, 'a', CBM_REGEX_PATTERN_MAX_BYTES + 1);
    pattern[CBM_REGEX_PATTERN_MAX_BYTES + 1] = '\0';
    ASSERT_EQ(cbm_regcomp(&re, pattern, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_ETOOBIG);
    pattern[CBM_REGEX_PATTERN_MAX_BYTES] = '\0';
    ASSERT_EQ(cbm_regcomp(&re, pattern, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_OK);
    cbm_regfree(&re);
    free(pattern);
    PASS();
}

/* Ordinary intervals, the pipeline's fixed patterns and patterns from the
 * tool-level tests stay well inside the budget. */
TEST(regex_compile_accepts_ordinary_intervals) {
    static const char *const patterns[] = {
        "[a-z]{1,64}",
        ".{0,255}",
        "(\\w{1,100}){1,20}",
        "(foo|bar|baz){2,5}",
        "^[A-Za-z_][A-Za-z0-9_]{0,255}$",
        "[0-9]{4}-[0-9]{2}-[0-9]{2}",
        /* pass_calls.c, and the retired env-URL scanner */
        "Depends\\(([A-Za-z_][A-Za-z0-9_.]*)",
        "^(ENV|ARG)[[:space:]]+([A-Za-z0-9_]+)[= ](.*)",
        "(default|value)[[:space:]]*=[[:space:]]*\"(https?://[^\"]+)\"",
        "(export[[:space:]]+)?([A-Za-z0-9_]+)=[\"']?(https?://[^ \t\"']+)",
        /* test_mcp.c and test_cypher.c */
        ".*Order.*",
        "^src/",
        "^no_such_dir/",
        "/api/.*",
        "^design/",
    };
    cbm_regex_t re;
    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        int rc = cbm_regcomp(&re, patterns[i], CBM_REG_EXTENDED | CBM_REG_NOSUB);
        if (rc != CBM_REG_OK) {
            printf("  pattern %zu refused with rc=%d: %s\n", i, rc, patterns[i]);
        }
        ASSERT_EQ(rc, CBM_REG_OK);
        cbm_regfree(&re);
    }

    /* A long alternation of identifiers, as a search for "any of these names"
     * sends it: 400 names of up to nine characters is 3,761 bytes and about
     * 23,400 units (20,000 of them the alternation share). It stays under both
     * caps and compiles under the search_graph flag set. */
    static const char *const prefixes[] = {"parse", "emit", "visit", "bind", "scan"};
    char names[CBM_SZ_4K];
    char *w = names;
    *w++ = '(';
    for (int i = 0; i < 400; i++) {
        w += snprintf(w, (size_t)(names + sizeof(names) - w), "%s%s_%03d", i ? "|" : "",
                      prefixes[i % 5], i);
    }
    *w++ = ')';
    *w = '\0';
    ASSERT_LTE(strlen(names), (size_t)CBM_REGEX_PATTERN_MAX_BYTES);
    ASSERT_GTE(regex_units_ere(names), (uint64_t)20000);
    ASSERT_LTE(regex_units_ere(names), (uint64_t)CBM_REGEX_COMPILE_BUDGET_UNITS);
    ASSERT_EQ(cbm_regcomp(&re, names, CBM_REG_EXTENDED | CBM_REG_NOSUB | CBM_REG_ICASE),
              CBM_REG_OK);
    ASSERT_EQ(cbm_regexec(&re, "Bind_123", 0, NULL, 0), CBM_REG_OK);
    ASSERT_EQ(cbm_regexec(&re, "bind_400", 0, NULL, 0), CBM_REG_NOMATCH);
    cbm_regfree(&re);

    /* The same at realistic identifier length: 400 names of 20 characters is
     * 8,401 bytes and 28,000 units, inside the budget — the length cap never
     * decides a name list of this size, the unit budget does. */
    static const char *const long_prefixes[] = {"compute_checksum", "validate_request",
                                                "serialize_record", "normalize_header",
                                                "dispatch_message"};
    const size_t long_cap = 400 * 21 + 3;
    char *long_names = malloc(long_cap);
    ASSERT_NOT_NULL(long_names);
    w = long_names;
    *w++ = '(';
    for (int i = 0; i < 400; i++) {
        w += snprintf(w, long_cap - (size_t)(w - long_names), "%s%s_%03d", i ? "|" : "",
                      long_prefixes[i % 5], i);
    }
    *w++ = ')';
    *w = '\0';
    ASSERT_EQ(strlen(long_names), 8401);
    ASSERT_EQ(regex_units_ere(long_names), 28000);
    ASSERT_EQ(cbm_regcomp(&re, long_names, CBM_REG_EXTENDED | CBM_REG_NOSUB), CBM_REG_OK);
    ASSERT_EQ(cbm_regexec(&re, "normalize_header_123", 0, NULL, 0), CBM_REG_OK);
    ASSERT_EQ(cbm_regexec(&re, "normalize_header_400", 0, NULL, 0), CBM_REG_NOMATCH);
    cbm_regfree(&re);
    free(long_names);

    /* `.{0,500}` is 500 units, inside the budget. Whether it compiles is the
     * platform's RE_DUP_MAX (255 on the TRE-derived libcs, 32767 on glibc),
     * which the guard does not change. */
    ASSERT_LTE(regex_units_ere(".{0,500}"), (uint64_t)CBM_REGEX_COMPILE_BUDGET_UNITS);
    PASS();
}

/* Sizing must read the syntax the way the compilers do: nothing inside a
 * bracket expression operates, a backslash escapes one character, braces that
 * do not form an interval are literals, and only an interval multiplies. */
TEST(regex_estimate_counts_brackets_and_escapes_literally) {
    ASSERT_EQ(regex_units_ere("[{]{2}"), 2);
    ASSERT_EQ(regex_units_ere("\\{"), 1);
    ASSERT_EQ(regex_units_ere("a\\{2\\}"), 4);
    ASSERT_EQ(regex_units_ere("[]a]{2}"), 2);
    ASSERT_EQ(regex_units_ere("[^]a]{3}"), 3);
    ASSERT_EQ(regex_units_ere("[[:alpha:]]{4}"), 4);
    ASSERT_EQ(regex_units_ere("[a-z{3}]"), 1);
    ASSERT_EQ(regex_units_ere("a{"), 2);
    ASSERT_EQ(regex_units_ere("a{2"), 3);
    ASSERT_EQ(regex_units_ere("a{x}"), 4);
    ASSERT_EQ(regex_units_ere("a{2}"), 2);
    ASSERT_EQ(regex_units_ere("a{2,}"), 2);
    ASSERT_EQ(regex_units_ere("a{,3}"), 3);
    ASSERT_EQ(regex_units_ere("a{2,5}"), 5);
    ASSERT_EQ(regex_units_ere("a*b+c?"), 3);
    ASSERT_EQ(regex_units_ere("a{3}{3}"), 9);
    ASSERT_EQ(regex_units_ere("(ab){3}"), 6);
    ASSERT_EQ(regex_units_ere("((ab){3}){4}"), 24);
    /* A K-way alternation is charged K*K/8 on top of its branches. */
    ASSERT_EQ(regex_units_ere("a|b|c|d"), 4 + 2);
    ASSERT_EQ(regex_units_ere("(a|b|c|d){10}"), 60);
    /* Basic syntax: bare braces and parens are literals; `\{ \}` and `\( \)`
     * operate. No call site uses it today, but the guard is shared. */
    ASSERT_EQ(regex_units_bre("a{2}"), 4);
    ASSERT_EQ(regex_units_bre("a\\{2\\}"), 2);
    ASSERT_EQ(regex_units_bre("\\(ab\\)\\{3\\}"), 6);
    ASSERT_EQ(regex_units_bre("(ab){3}"), 7);
    PASS();
}

/* An index worker lowers its own priority (#2834), and never raises one that is
 * already lower. */
TEST(platform_lower_cpu_priority_never_raises) {
    HANDLE self = GetCurrentProcess();
    DWORD saved = GetPriorityClass(self);
    bool set = SetPriorityClass(self, NORMAL_PRIORITY_CLASS) != 0;
    bool lowered = cbm_lower_cpu_priority();
    DWORD after_normal = GetPriorityClass(self);
    set = SetPriorityClass(self, IDLE_PRIORITY_CLASS) != 0 && set;
    bool kept = cbm_lower_cpu_priority();
    DWORD after_idle = GetPriorityClass(self);
    (void)SetPriorityClass(self, saved);

    ASSERT_TRUE(set);
    ASSERT_TRUE(lowered);
    ASSERT_EQ(after_normal, BELOW_NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(kept);
    ASSERT_EQ(after_idle, IDLE_PRIORITY_CLASS);
    PASS();
}

SUITE(platform) {
    RUN_TEST(platform_file_apis_survive_max_path_overflow);
    RUN_TEST(platform_mkstemp_and_mkdtemp_survive_non_ascii_directory);
    RUN_TEST(platform_mkstemp_retained_files_exceed_crt_namespace);
    RUN_TEST(platform_mkdtemp_is_thread_safe);
    RUN_TEST(platform_thread_takes_no_memory_for_an_unused_stack);
    RUN_TEST(platform_counter_scaling_avoids_intermediate_overflow);
    RUN_TEST(platform_counter_scaling_preserves_monotonic_deadlines);
    RUN_TEST(platform_now_ns_concurrent_first_call);
    RUN_TEST(platform_now_ns);
    RUN_TEST(platform_now_ms);
    RUN_TEST(platform_file_exists);
    RUN_TEST(platform_is_dir);
    RUN_TEST(platform_file_size);
    RUN_TEST(platform_path_helpers_use_per_thread_storage);
    RUN_TEST(platform_cache_dir_rejects_truncated_override);
    RUN_TEST(platform_setenv_preserves_utf8_in_wide_environment);
    RUN_TEST(platform_windows_empty_environment_is_read_and_unset_idempotently);
    RUN_TEST(platform_default_workers_env_override);
    RUN_TEST(platform_default_workers_env_invalid);
    RUN_TEST(platform_default_workers_env_unset);
    RUN_TEST(platform_env_long_reads_a_clean_number);
    RUN_TEST(platform_env_long_refuses_what_it_cannot_read);
    RUN_TEST(platform_env_dup_returns_values_of_any_length);
    RUN_TEST(platform_system_info);
    RUN_TEST(platform_lower_cpu_priority_never_raises);
    RUN_TEST(regex_compile_refuses_oversized_expansion);
    RUN_TEST(regex_compile_accepts_expansion_under_budget);
    RUN_TEST(regex_compile_refuses_overlong_pattern);
    RUN_TEST(regex_compile_accepts_ordinary_intervals);
    RUN_TEST(regex_estimate_counts_brackets_and_escapes_literally);
}

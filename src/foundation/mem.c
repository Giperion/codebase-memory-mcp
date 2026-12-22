/*
 * mem.c — Unified memory management via mimalloc.
 *
 * Budget tracking based on actual RSS via mi_process_info(), with
 * GetProcessMemoryInfo as the fallback.
 */
#include "mem.h"
#include "mem_core.h" /* cbm_mem_tracked_live_bytes */
#include "platform.h"
#include "log.h"
#include "compat_thread.h"

#include "foundation/constants.h"

#define MAX_RAM_FRACTION 1.0
#define DEFAULT_RAM_FRACTION 0.5
#include <errno.h>
#include <mimalloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

/* Does THIS build ask mimalloc to replace ordinary malloc process-wide? Set by
 * the build system together with mimalloc's own MI_MALLOC_OVERRIDE, which
 * reaches only the mimalloc translation unit. */
#if defined(CBM_MEM_GLOBAL_OVERRIDE)
#define CBM_MEM_EXPECT_GLOBAL_OVERRIDE 1
#else
#define CBM_MEM_EXPECT_GLOBAL_OVERRIDE 0
#endif

/* mimalloc internals. Not in the public header, but the allocator is compiled
 * into this binary, so the symbols are present.
 *
 * WHY WE REACH FOR THEM: arena creation and arena purging are BOTH gated on
 * `_mi_preloading()`. If that flag never clears, no arena is ever created and
 * purge never runs — memory comes straight from the OS and is never given back,
 * and no amount of purge configuration helps (#581). The flag is cleared only
 * by `_mi_auto_process_init()`, which mimalloc invokes from a CRT callback, so
 * ask the allocator rather than assume. */
extern bool _mi_preloading(void);
extern void _mi_auto_process_init(void);

/* ── Static state ─────────────────────────────────────────────── */

static size_t g_budget;          /* budget in bytes */
static atomic_int g_initialized; /* init guard */
static atomic_int g_was_over;    /* pressure hysteresis */

#define MB_DIVISOR ((size_t)(CBM_SZ_1K * CBM_SZ_1K))

/* ── OS fallback for RSS ──────────────────────────────────────── */

static size_t os_rss(void) {
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return (size_t)pmc.WorkingSetSize;
    }
    return 0;
}

/* ── Pressure logging (hysteresis) ────────────────────────────── */

static void check_pressure(size_t rss) {
    if (g_budget == 0) {
        return;
    }

    bool over = rss > g_budget;
    int was = atomic_load(&g_was_over);

    if (over && !was) {
        atomic_store(&g_was_over, 1);
        char rss_mb[CBM_SZ_32];
        char budget_mb[CBM_SZ_32];
        char pct_str[CBM_SZ_16];
        snprintf(rss_mb, sizeof(rss_mb), "%zu", rss / MB_DIVISOR);
        snprintf(budget_mb, sizeof(budget_mb), "%zu", g_budget / MB_DIVISOR);
        snprintf(pct_str, sizeof(pct_str), "%zu",
                 g_budget > 0 ? (rss * CBM_PERCENT) / g_budget : 0);
        cbm_log_warn("mem.pressure.warn", "rss_mb", rss_mb, "budget_mb", budget_mb, "pct", pct_str);
    } else if (!over && was) {
        atomic_store(&g_was_over, 0);
        char rss_mb[CBM_SZ_32];
        char budget_mb[CBM_SZ_32];
        char pct_str[CBM_SZ_16];
        snprintf(rss_mb, sizeof(rss_mb), "%zu", rss / MB_DIVISOR);
        snprintf(budget_mb, sizeof(budget_mb), "%zu", g_budget / MB_DIVISOR);
        snprintf(pct_str, sizeof(pct_str), "%zu",
                 g_budget > 0 ? (rss * CBM_PERCENT) / g_budget : 0);
        cbm_log_info("mem.pressure.ok", "rss_mb", rss_mb, "budget_mb", budget_mb, "pct", pct_str);
    }
}

/* Allocator setup is not best-effort. A misconfigured allocator does not
 * degrade gracefully — it grows without bound until the OS kills the process
 * (#581 ran for months exactly this way, silently). So every step of the setup
 * is VERIFIED and a failure is fatal here rather than a slow death later.
 * There is deliberately no timeout or retry: these checks are synchronous, so
 * "not true yet" and "never going to be true" are the same answer. */
static void mem_setup_fatal(const char *what, const char *detail) {
    cbm_log_error("mem.allocator.setup_failed", "check", what, "detail", detail);
    /* Never continue with an allocator that cannot return memory: unbounded
     * growth is a worse failure than refusing to start. */
    abort();
}

/* Set an option and prove it took effect; a silently-ignored option is the
 * failure mode that made #581 invisible. */
static void mem_option_set_verified(mi_option_t option, long value, const char *name) {
    mi_option_set(option, value);
    if (mi_option_get(option) != value) {
        char detail[CBM_SZ_128];
        snprintf(detail, sizeof(detail), "%s did not take effect (wanted %ld, got %ld)", name,
                 value, mi_option_get(option));
        mem_setup_fatal("option", detail);
    }
}

/* ── Public API ────────────────────────────────────────────────── */

#define RAM_FRACTION_DEFAULT 0.5
#define RAM_FRACTION_16GB 0.25
#define RAM_FRACTION_32GB 0.35
#define RAM_BYTES_PER_GB (1024ULL * 1024 * 1024)

/* Bounds for the free-memory clamp (cbm_mem_clamp_to_available). */
#define CBM_MEM_AVAIL_HEADROOM_MIN ((size_t)RAM_BYTES_PER_GB)
#define CBM_MEM_AVAIL_HEADROOM_MAX ((size_t)(8ULL * RAM_BYTES_PER_GB))
#define CBM_MEM_BUDGET_FLOOR ((size_t)(RAM_BYTES_PER_GB / 2)) /* 512 MB */

double cbm_mem_ram_fraction_for_total(size_t total_ram_bytes) {
    if (total_ram_bytes <= 16ULL * RAM_BYTES_PER_GB) {
        return RAM_FRACTION_16GB;
    }
    if (total_ram_bytes <= 32ULL * RAM_BYTES_PER_GB) {
        return RAM_FRACTION_32GB;
    }
    return RAM_FRACTION_DEFAULT;
}

cbm_mem_budget_t cbm_mem_resolve_budget(size_t total_ram, double ram_fraction,
                                        const char *budget_mb) {
    if (ram_fraction <= 0.0 || ram_fraction > MAX_RAM_FRACTION) {
        ram_fraction = DEFAULT_RAM_FRACTION;
    }
    cbm_mem_budget_t result = {
        .budget = (size_t)((double)total_ram * ram_fraction),
        .source = "ram_fraction",
        .clamped = false,
        .invalid = false,
        .hard_capped = false,
    };

    if (budget_mb == NULL || budget_mb[0] == '\0') {
        return result; /* no override → fraction-derived budget */
    }

    /* Strict parse, matching the src/foundation/limits.c convention: reject
     * trailing garbage (`*end`), overflow (errno==ERANGE), and non-positive
     * values. This turns a fat-fingered value (e.g. "8GB", or a 20-digit typo)
     * into a clean fallback-with-warning rather than a silently wrong budget. */
    errno = 0;
    char *end = NULL;
    long long want_mb = strtoll(budget_mb, &end, CBM_DECIMAL_BASE);
    if (errno != 0 || end == budget_mb || *end != '\0' || want_mb <= 0) {
        result.invalid = true; /* keep the fraction-derived budget */
        return result;
    }

    result.source = "CBM_MEM_BUDGET_MB";
    size_t want = (size_t)want_mb;
    if (total_ram > 0) {
        /* Compare in MiB space so a valid-but-huge request (e.g. 2^44 MiB, which
         * would overflow the ×MiB byte multiply) clamps cleanly to total_ram. */
        if (want > total_ram / MB_DIVISOR) {
            result.budget = total_ram;
            result.clamped = true;
        } else {
            result.budget = want * MB_DIVISOR;
        }
    } else if (want > SIZE_MAX / MB_DIVISOR) {
        /* RAM detection failed (no clamp target) and the request is
         * astronomically large — cap at SIZE_MAX rather than wrap. */
        result.budget = SIZE_MAX;
    } else {
        result.budget = want * MB_DIVISOR;
    }
    return result;
}

/* A budget derived from TOTAL ram plans to use memory that may already belong
 * to something else. Measured 2026-09-18 on a 48 GB host: the default budget
 * (50% = 24 GB) was sized while a 12 GiB VM and a second VM were running, the
 * kernel index took its full 24.5 GB RSS, and the machine ran out — the same
 * run completed at the same budget once the VM was stopped. Total RAM is the
 * CEILING; what is free right now is the CONSTRAINT.
 *
 * Headroom is a quarter of what is free, held between 1 and 8 GB: enough that
 * the OS, its file cache and the user's editor are not squeezed out, without
 * making a large-memory machine behave like a small one. A budget is never
 * clamped below CBM_MEM_BUDGET_FLOOR — below that nothing indexes at all, and
 * refusing to start is worse than trying and spilling. available == 0 means
 * the platform could not answer, and a guess is not better than the ceiling. */
size_t cbm_mem_clamp_to_available(size_t budget, size_t available) {
    if (available == 0) {
        return budget;
    }
    size_t headroom = available / 4;
    if (headroom < CBM_MEM_AVAIL_HEADROOM_MIN) {
        headroom = CBM_MEM_AVAIL_HEADROOM_MIN;
    } else if (headroom > CBM_MEM_AVAIL_HEADROOM_MAX) {
        headroom = CBM_MEM_AVAIL_HEADROOM_MAX;
    }
    size_t cap = available > headroom ? available - headroom : 0;
    if (cap < CBM_MEM_BUDGET_FLOOR) {
        cap = CBM_MEM_BUDGET_FLOOR;
    }
    return budget < cap ? budget : cap;
}

cbm_mem_budget_t cbm_mem_resolve_budget_capped(size_t total_ram, double ram_fraction,
                                               const char *budget_mb, size_t hard_cap_bytes) {
    cbm_mem_budget_t result = cbm_mem_resolve_budget(total_ram, ram_fraction, budget_mb);
    /* The parent already divided the aggregate budget (env override or
     * ram_fraction) across job slots. That per-slot share is the hard cap:
     * N workers × a per-worker absolute override would oversubscribe the host
     * (#1654). A lower explicit value still wins. Keep CBM_MEM_BUDGET_MB as
     * the source when the env discriminator fired so the ceiling is visible
     * as the user's aggregate, not as a silent worker_cap rewrite. */
    if (hard_cap_bytes > 0 && (result.budget == 0 || result.budget > hard_cap_bytes)) {
        bool explicit_override =
            result.source != NULL && strcmp(result.source, "CBM_MEM_BUDGET_MB") == 0;
        result.budget = hard_cap_bytes;
        if (!explicit_override) {
            result.source = "worker_cap";
        }
        result.hard_capped = true;
    }
    return result;
}

void cbm_mem_init_with_cap(double ram_fraction, size_t hard_cap_bytes) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_initialized, &expected, 1)) {
        return;
    }

    if (ram_fraction <= 0.0 || ram_fraction > MAX_RAM_FRACTION) {
        ram_fraction = DEFAULT_RAM_FRACTION;
    }

    /* Reduce upfront memory: don't eagerly commit arenas.
     * Force decommit on purge so RSS
     * drops immediately instead of staying high until memory pressure. */
    /* Decisive check: is the allocator still "preloading"? If so its arena
     * machinery — including every purge path — is inert, and completing init
     * here is what turns the options above from decoration into behaviour. */
    if (_mi_preloading()) {
        _mi_auto_process_init();
        if (_mi_preloading()) {
            /* Arena creation and every purge path stay disabled while this is
             * set, so the process would grow until the OS killed it. Refuse. */
            mem_setup_fatal("preloading",
                            "allocator remained in preloading state after explicit process "
                            "init: arena creation and purging are disabled, memory would "
                            "never be returned to the OS");
        }
        cbm_log_info("mem.allocator.preloading_completed", "still_preloading", "false", "detail",
                     "allocator was still preloading, so arena creation and purging were "
                     "disabled; process init completed explicitly");
    } else {
        cbm_log_info("mem.allocator.preloading", "state", "already_complete");
    }

    /* Lazy arena commit: commit is not free on Windows, so arenas must not be
     * committed upfront (#581). */
    mem_option_set_verified(mi_option_arena_eager_commit, 0, "arena_eager_commit");
    mem_option_set_verified(mi_option_purge_decommits, SKIP_ONE, "purge_decommits");
    mem_option_set_verified(mi_option_purge_delay, 0, "purge_delay"); /* immediate */
    /* v3 (#832): reclaim abandoned pages on ANY thread's free (=1), restoring the
     * v2 behaviour. mimalloc v3 defaults page_reclaim_on_free=0, so pages a worker
     * thread abandons at exit are NOT reclaimed when the main thread later frees
     * their blocks (and mi_collect cannot touch abandoned pages) — RSS then
     * ratchets across repeated in-process index cycles. The supervised subprocess
     * is the primary cure (the child returns 100% RSS on exit); this is the
     * in-process fallback for any path that stays in-process. */
    mem_option_set_verified(mi_option_page_reclaim_on_free, 1, "page_reclaim_on_free");

    /* Every option above is inert unless ordinary malloc actually reaches this
     * allocator, and a static override can fail silently at link time (#581).
     * Probe it once, out loud: a real malloc asked whether mimalloc owns it.
     * Only a build that asked for the global override is expected to pass. */
    cbm_mem_ownership_audit_t audit;
    cbm_mem_audit_ownership(&audit);
    char owned_str[CBM_SZ_32];
    snprintf(owned_str, sizeof(owned_str), "%d/%d", audit.owned_count, audit.probed_count);
    if (!audit.all_owned && !CBM_MEM_EXPECT_GLOBAL_OVERRIDE) {
        /* Expected: this build never asked mimalloc to replace ordinary malloc,
         * so ordinary malloc reaching libc is the design, not a fault. Say what
         * IS allocator-served instead. Reported at INFO deliberately: a warning
         * that fires on every run of a correctly configured build is noise. */
        cbm_log_info("mem.allocator.bound_populations_only", "owned_classes", owned_str,
                     "populations", "sqlite,tree_sitter", "detail",
                     "ordinary malloc is served by the system allocator in this build by "
                     "design; allocator tuning applies to the bound populations");
    } else if (!audit.all_owned) {
        /* Name the classes that escaped, because "not owned" is actionable
         * only if you know WHICH sizes. A class listed here either bypasses
         * the override or is misclassified by the routing predicate, and both
         * mean freed pages will not come back. */
        char classes[CBM_SZ_256];
        int length = 0;
        for (int i = 0;
             i < CBM_MEM_OWNERSHIP_CLASSES && length >= 0 && (size_t)length < sizeof(classes);
             i++) {
            if (audit.allocated[i] && !audit.owned[i]) {
                int written = snprintf(classes + length, sizeof(classes) - (size_t)length, "%s%zu",
                                       length ? "," : "", audit.probe_bytes[i]);
                if (written < 0) {
                    break;
                }
                length += written;
            }
        }
        cbm_log_warn("mem.allocator.not_owned", "owned_classes", owned_str, "unowned_bytes",
                     length > 0 ? classes : "?", "detail",
                     "allocations in these size classes are not allocator-owned: purge and "
                     "reclaim options do not apply to them and freed pages stay committed");
    } else {
        cbm_log_info("mem.allocator.owned", "classes", "all");
    }

    /* CBM_MEM_BUDGET_MB env override (memory analogue of CBM_WORKERS).
     * Lets users cap the budget directly (#363). Explicit override > implicit
     * RAM detection. The budget
     * math (fraction default, override, clamp-to-total) lives in the pure,
     * testable cbm_mem_resolve_budget(); this path only reads the env and
     * emits the log/warn lines. */
    cbm_system_info_t info = cbm_system_info();

    char env_buf[CBM_SZ_32];
    const char *env = cbm_safe_getenv("CBM_MEM_BUDGET_MB", env_buf, sizeof(env_buf), NULL);
    cbm_mem_budget_t resolved =
        cbm_mem_resolve_budget_capped(info.total_ram, ram_fraction, env, hard_cap_bytes);

    /* A budget derived from total RAM is a plan made in ignorance of what the
     * machine is already doing. Clamp the DERIVED budget to what is actually
     * free; an explicit CBM_MEM_BUDGET_MB is the user's deliberate choice and
     * still wins, but it is warned about when it exceeds what is free, because
     * the failure it buys (the OS killing the worker) reads like a product bug
     * rather than a setting. */
    size_t available = cbm_system_available_ram();
    bool explicit_budget =
        resolved.source != NULL && strcmp(resolved.source, "CBM_MEM_BUDGET_MB") == 0;
    if (!explicit_budget) {
        size_t clamped = cbm_mem_clamp_to_available(resolved.budget, available);
        if (clamped < resolved.budget) {
            char want_mb[CBM_SZ_32];
            char avail_mb[CBM_SZ_32];
            snprintf(want_mb, sizeof(want_mb), "%zu", resolved.budget / MB_DIVISOR);
            snprintf(avail_mb, sizeof(avail_mb), "%zu", available / MB_DIVISOR);
            cbm_log_info("mem.budget.available_clamp", "from_mb", want_mb, "available_mb", avail_mb,
                         "detail", "budget reduced to fit memory that is actually free");
            resolved.budget = clamped;
            resolved.source = "available_ram";
        }
    } else if (available > 0 && resolved.budget > available) {
        char want_mb[CBM_SZ_32];
        char avail_mb[CBM_SZ_32];
        snprintf(want_mb, sizeof(want_mb), "%zu", resolved.budget / MB_DIVISOR);
        snprintf(avail_mb, sizeof(avail_mb), "%zu", available / MB_DIVISOR);
        cbm_log_warn("mem.budget.over_available", "budget_mb", want_mb, "available_mb", avail_mb,
                     "detail",
                     "explicit budget exceeds free memory: the OS may kill this process before "
                     "the budget is ever reached");
    }
    g_budget = resolved.budget;

    /* The resolver is the single source of truth for the parse + clamp; this
     * path only surfaces its outcome as log lines. */
    if (resolved.invalid) {
        cbm_log_warn("mem.budget.env.invalid", "value", env, "fallback", "ram_fraction");
    } else if (resolved.clamped) {
        char cap_mb[CBM_SZ_32];
        snprintf(cap_mb, sizeof(cap_mb), "%zu", info.total_ram / MB_DIVISOR);
        cbm_log_warn("mem.budget.clamped", "requested_mb", env, "cap_mb", cap_mb);
    }
    if (resolved.hard_capped) {
        char cap_bytes[CBM_SZ_32];
        snprintf(cap_bytes, sizeof(cap_bytes), "%zu", hard_cap_bytes);
        cbm_log_info("mem.budget.worker_cap", "cap_bytes", cap_bytes);
    }

    char budget_mb[CBM_SZ_32];
    char ram_mb[CBM_SZ_32];
    snprintf(budget_mb, sizeof(budget_mb), "%zu", g_budget / MB_DIVISOR);
    snprintf(ram_mb, sizeof(ram_mb), "%zu", info.total_ram / MB_DIVISOR);
    cbm_log_info("mem.init", "budget_mb", budget_mb, "total_ram_mb", ram_mb, "source",
                 resolved.source);
}

void cbm_mem_init(double ram_fraction) {
    cbm_mem_init_with_cap(ram_fraction, 0);
}

size_t cbm_mem_rss(void) {
    size_t current_rss = 0;
    size_t peak_rss = 0;
    mi_process_info(NULL, NULL, NULL, &current_rss, &peak_rss, NULL, NULL, NULL);
    if (current_rss > 0) {
        return current_rss;
    }
    /* mimalloc's current_rss is unavailable/zero. */
    return os_rss();
}

size_t cbm_mem_peak_rss(void) {
    size_t peak_rss = 0;
    mi_process_info(NULL, NULL, NULL, NULL, &peak_rss, NULL, NULL, NULL);
    /* Peak RSS is by definition >= current RSS; the two reads are independent,
     * so reconcile them. */
    size_t current = cbm_mem_rss();
    if (current > peak_rss) {
        peak_rss = current;
    }
    if (peak_rss > 0) {
        return peak_rss;
    }
    /* No OS fallback for peak — return current as best approximation */
    return os_rss();
}

size_t cbm_mem_budget(void) {
    return g_budget;
}

void cbm_mem_set_budget_for_tests(size_t bytes) {
    g_budget = bytes;
}

size_t cbm_mem_allocator_committed(void) {
    size_t commit = 0;
    mi_process_info(NULL, NULL, NULL, NULL, NULL, &commit, NULL, NULL);
    /* The statistic behind this is a signed counter merged per thread at
     * thread exit; a process whose long-lived thread commits what its
     * short-lived threads free reads it NEGATIVE, cast to size_t here. A negative reading is no
     * reading: report 0 so the charge falls back to the OS number instead of a 16 EB budget breach.
     */
    if (commit > (SIZE_MAX >> 1)) {
        return 0;
    }
    return commit;
}

static _Atomic size_t g_peak_charged;
static _Atomic size_t g_charged_for_tests; /* 0 = live reading */
void cbm_mem_set_charged_for_tests(size_t bytes) {
    atomic_store_explicit(&g_charged_for_tests, bytes, memory_order_relaxed);
}
size_t cbm_mem_charged(void) {
    size_t pinned = atomic_load_explicit(&g_charged_for_tests, memory_order_relaxed);
    if (pinned != 0) {
        return pinned;
    }
    /* The OS number (RSS) is the charge for everything the process maps, and the
     * memory core's own live bytes are its floor, so the larger of the two is
     * the honest reading.
     *
     * NOT the allocator's committed bytes: a purge can hand pages back to the
     * OS and leave that counter where it was, which would pin the budget at its
     * limit. It stays in the logs (commit_mb) as a diagnostic. */
    size_t os_charge = cbm_mem_rss();
    size_t tracked = cbm_mem_tracked_live_bytes();
    size_t charged = tracked > os_charge ? tracked : os_charge;
    /* High-water mark of the charge itself, at the granularity of the gate
     * that reads it (every file pull, every phase mark). */
    size_t seen = atomic_load_explicit(&g_peak_charged, memory_order_relaxed);
    while (charged > seen &&
           !atomic_compare_exchange_weak_explicit(&g_peak_charged, &seen, charged,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    return charged;
}
size_t cbm_mem_peak_charged(void) {
    return atomic_load_explicit(&g_peak_charged, memory_order_relaxed);
}

bool cbm_mem_over_budget(void) {
    size_t charged = cbm_mem_charged();
    check_pressure(charged);
    return charged > g_budget;
}

bool cbm_mem_would_exceed_budget(size_t additional_bytes) {
    if (g_budget == 0) {
        return false;
    }
    size_t charged = cbm_mem_charged();
    return charged > g_budget || additional_bytes > g_budget - charged;
}

/* "Give memory back now" — true when our own budget is exceeded OR the MACHINE
 * is short, whichever comes first.
 *
 * Deliberately separate from cbm_mem_over_budget(): the budget decides whether
 * the run may CONTINUE (and, as a last resort, aborts it), while this decides
 * whether to spill and reclaim. System pressure must never abort a run — it is
 * someone else's allocation spike as often as ours, and the honest response is
 * to hand memory back, not to fail. Keeping the two apart is what lets the
 * relief path be aggressive without making the failure path trigger-happy.
 *
 * Why it is needed at all: the budget is charged against OUR accounting, which
 * on 2026-09-18 read 22 GB against a 24 GB budget while the host had nothing
 * left and killed the worker. Our own number can be comfortably under budget
 * while the machine is dying. */
bool cbm_mem_should_relieve(void) {
    return cbm_mem_over_budget() || cbm_mem_system_under_pressure();
}

/* Reclaimable memory below this share of total RAM is where paging starts to
 * hurt, so it is the point at which pressing on stops being reasonable. */
enum { MEM_PRESSURE_AVAIL_DIVISOR = 8 }; /* 12.5% of total RAM */

bool cbm_mem_system_under_pressure(void) {
    size_t available = cbm_system_available_ram();
    if (available == 0) {
        return false; /* platform cannot answer - do not abort on a guess */
    }
    cbm_system_info_t info = cbm_system_info();
    if (info.total_ram == 0) {
        return false;
    }
    return available < info.total_ram / MEM_PRESSURE_AVAIL_DIVISOR;
}

size_t cbm_mem_worker_budget(int num_workers) {
    if (num_workers <= 0) {
        num_workers = SKIP_ONE;
    }
    return g_budget / (size_t)num_workers;
}

void cbm_mem_collect(void) {
    mi_collect(true);
}

size_t cbm_mem_footprint(void) {
    return os_rss();
}

void cbm_mem_release_to_os(void) {
    mi_collect(true);
}

/* ── Allocator ownership audit (see mem.h) ─────────────────────────── */

void cbm_mem_audit_ownership(cbm_mem_ownership_audit_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    /* Span the classes an allocator treats differently: small (bins), page
     * scale, medium, large, and past the point where allocators typically stop
     * using their own pages and go to the OS directly — the class most likely
     * to escape both an override and an ownership predicate. */
    static const size_t PROBES[CBM_MEM_OWNERSHIP_CLASSES] = {
        64, 4096, 65536, 262144, 1048576, 8388608,
    };
    for (int i = 0; i < CBM_MEM_OWNERSHIP_CLASSES; i++) {
        out->probe_bytes[i] = PROBES[i];
        void *block = malloc(PROBES[i]);
        if (!block) {
            continue;
        }
        ((char *)block)[0] = 1; /* touch it so it is really backed */
        out->allocated[i] = true;
        out->probed_count++;
        out->owned[i] = mi_is_in_heap_region(block);
        if (out->owned[i]) {
            out->owned_count++;
        }
        free(block);
    }
    out->all_owned = out->probed_count > 0 && out->owned_count == out->probed_count;
}

static atomic_int g_mem_phase_enabled = ATOMIC_VAR_INIT(-1); /* -1 = undecided */

bool cbm_mem_phases_enabled(void) {
    int state = atomic_load_explicit(&g_mem_phase_enabled, memory_order_acquire);
    if (state >= 0) {
        return state == 1;
    }
    char buf[CBM_SZ_16];
    bool on = cbm_safe_getenv("CBM_MEM_PHASES", buf, sizeof(buf), NULL) != NULL && buf[0] == '1';
    atomic_store_explicit(&g_mem_phase_enabled, on ? 1 : 0, memory_order_release);
    return on;
}

/* One line of mimalloc's stats table, logged as it comes. */
static void mem_allocator_stats_line(const char *msg, void *arg) {
    if (!msg || !msg[0]) {
        return;
    }
    char line[512];
    size_t n = 0;
    for (const char *p = msg; *p && n + 1 < sizeof(line); p++) {
        line[n++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : *p;
    }
    line[n] = '\0';
    /* trailing blanks make the log unreadable; trim */
    while (n > 0 && line[n - 1] == ' ') {
        line[--n] = '\0';
    }
    if (line[0] == '\0') {
        return;
    }
    cbm_log_info("mem.allocator.stats", "tag", (const char *)arg, "line", line);
}

void cbm_mem_allocator_stats_log(const char *tag) {
    char enabled[CBM_SZ_16];
    if (cbm_safe_getenv("CBM_MEM_ALLOCATOR_STATS", enabled, sizeof(enabled), NULL) == NULL) {
        return;
    }
    if (enabled[0] == '0' && enabled[1] == '\0') {
        return;
    }
    mi_stats_print_out(mem_allocator_stats_line, (void *)(tag ? tag : "-"));
}

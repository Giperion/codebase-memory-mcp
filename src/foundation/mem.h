/*
 * mem.h — Unified memory management via mimalloc.
 *
 * Provides budget tracking based on actual RSS.
 * Uses mi_process_info() as the single source of truth for memory pressure.
 */
#ifndef CBM_MEM_H
#define CBM_MEM_H

#include <stdbool.h>
#include <stddef.h>

/* Tiered default fraction for MCP startup: 25% on <=16GB, 35% on <=32GB, else 50%. */
double cbm_mem_ram_fraction_for_total(size_t total_ram_bytes);

/* Initialize memory budget = ram_fraction * total_physical_ram.
 * The CBM_MEM_BUDGET_MB env var, when set to a positive integer, overrides
 * this with an explicit budget in MiB (clamped to physical RAM).
 * Thread-safe: only the first call takes effect.
 * Configures mimalloc options for reduced upfront memory. */
void cbm_mem_init(double ram_fraction);

/* Worker-only initialization cap carried on the build-bound internal argv.
 * The existing user override is still resolved first; a lower explicit
 * CBM_MEM_BUDGET_MB wins, while a larger/default budget is capped. */
void cbm_mem_init_with_cap(double ram_fraction, size_t hard_cap_bytes);

/* Result of cbm_mem_resolve_budget: the resolved budget plus the metadata
 * cbm_mem_init logs — so the parse/clamp logic lives in exactly ONE place and
 * the caller never re-parses the env string. */
typedef struct {
    size_t budget;      /* resolved budget in bytes */
    const char *source; /* "ram_fraction" | "CBM_MEM_BUDGET_MB" | "worker_cap" */
    bool clamped;       /* override was valid but exceeded total_ram → clamped down */
    bool invalid;       /* override was present but unparseable / out-of-range / ≤0 */
    bool hard_capped;   /* internal worker hard cap reduced the resolved budget */
} cbm_mem_budget_t;

/* Pure budget resolver shared by cbm_mem_init (exposed for testing).
 * Returns ram_fraction * total_ram, unless `budget_mb` is a STRICTLY valid
 * positive integer string (the CBM_MEM_BUDGET_MB override) — then it returns
 * that many MiB, clamped to total_ram when total_ram > 0. Trailing garbage,
 * overflow (ERANGE), and non-positive values are rejected (invalid=true) and
 * fall back to the fraction-derived value. Reads no globals/env. */
cbm_mem_budget_t cbm_mem_resolve_budget(size_t total_ram, double ram_fraction,
                                        const char *budget_mb);

/* Pure capped variant used by supervised workers and deterministic tests. */
cbm_mem_budget_t cbm_mem_resolve_budget_capped(size_t total_ram, double ram_fraction,
                                               const char *budget_mb, size_t hard_cap_bytes);

/* Reduce a budget derived from TOTAL ram to something the machine can actually
 * spare right now, keeping a headroom reserve for the OS and other processes.
 * `available` of 0 means the platform could not answer and the budget stands.
 * Pure, so the policy is testable without a machine in a particular state. */
size_t cbm_mem_clamp_to_available(size_t budget, size_t available);

/* Current RSS in bytes via mi_process_info(), GetProcessMemoryInfo as fallback. */
size_t cbm_mem_rss(void);

/* Peak RSS in bytes. */
size_t cbm_mem_peak_rss(void);
/* High-water mark of cbm_mem_charged() as seen by its callers (the extract
 * gate reads it per file pull, the phase marks per pass): the peak of the
 * budget metric itself, next to the RSS peak that counts reclaimable pages. */
size_t cbm_mem_peak_charged(void);

/* The number the budget is enforced against: what the OS charges this
 * process (RSS), floored by the memory core's own live bytes. */
size_t cbm_mem_charged(void);

/* Bytes mimalloc currently has committed (its own counter). With the core
 * backed by mimalloc this is the allocator-level truth: tracked live bytes
 * plus fragmentation and metadata, minus nothing the OS may or may not have
 * reclaimed yet. 0 when unavailable. */
size_t cbm_mem_allocator_committed(void);

/* Total budget in bytes. */
size_t cbm_mem_budget(void);

/* TEST HOOK: overwrite the budget directly, bypassing cbm_mem_init's
 * init-once guard (a setenv+re-init dance in tests is a silent no-op once
 * some earlier init won the guard — the poisoned budget then leaks into
 * every later budget consumer in the process). Does NOT flip the init
 * guard: a later cbm_mem_init still initializes normally. Callers must
 * save cbm_mem_budget() first and restore it before their assertions.
 * Never call from production code. */
void cbm_mem_set_budget_for_tests(size_t bytes);

/* TEST HOOK: pin cbm_mem_charged() (and so cbm_mem_over_budget()) to `bytes`;
 * 0 restores the live reading. The charge is the process footprint, which a
 * test cannot steer, so a gate keyed to it ("extraction ended just under the
 * spill latch", #2184) is otherwise untestable. A pinned reading does not move
 * cbm_mem_peak_charged(). Callers restore 0 before their assertions. Never call
 * from production code. */
void cbm_mem_set_charged_for_tests(size_t bytes);

/* Returns true if current RSS exceeds the budget. */
bool cbm_mem_over_budget(void);

/* Reject a known upcoming allocation before touching its pages. A zero
 * budget means initialization has not run yet. Overflow-safe. */
bool cbm_mem_would_exceed_budget(size_t additional_bytes);

/* True when memory should be handed back NOW: our budget is exceeded, or the
 * machine itself is short. Use this for spill/reclaim decisions; use
 * cbm_mem_over_budget() for the decision to stop a run. System pressure must
 * relieve, never abort — the spike may not even be ours. */
bool cbm_mem_should_relieve(void);

/* Per-worker budget hint: budget / num_workers. */
size_t cbm_mem_worker_budget(int num_workers);

/* True only when the SYSTEM is genuinely short of memory, not merely when this
 * process is over its advisory budget.
 *
 * The budget is a static fraction of TOTAL ram, so on a large host it refuses
 * work the machine can plainly do: measured 2026-09-13, the linux kernel needs
 * 31.75 GB of a 48 GB host against a 24 GB budget, and the previous release
 * completed the very same index by overshooting to 33.56 GB. Aborting on the
 * budget alone therefore turned a working index into a refusal.
 *
 * So the budget keeps its job as the BACKPRESSURE trigger (workers park, peers
 * return transients) and this answers the different question of whether giving
 * up is warranted. Returns false when availability is unknown: never abort on
 * a guess. */
bool cbm_mem_system_under_pressure(void);

/* Return unused pages to the OS. Call between files to bound per-file peak. */
void cbm_mem_collect(void);

/* What the OS charges this process for memory-pressure purposes: its RSS.
 * 0 when unavailable. */
size_t cbm_mem_footprint(void);

/* Hand freed memory back to the OS (mi_collect). Costs a few ms; call at phase
 * boundaries after a bulk release, never per allocation. */
void cbm_mem_release_to_os(void);

/* ── Allocator ownership audit ───────────────────────────────────────
 *
 * "Does the allocator own our memory" is not one question, it is one per size
 * class. An override can capture small allocations while large or huge ones go
 * elsewhere, and the predicate used to route frees can itself be wrong for a
 * class — which silently hands real allocator blocks to the wrong deallocator.
 * That is a leak at best and undefined behaviour at worst, so it has to be
 * measured across the size range rather than probed once.
 *
 * Checked and logged at startup, so an unowned class is loud instead of a slow
 * ratchet nobody attributes for months (#581).
 */
enum { CBM_MEM_OWNERSHIP_CLASSES = 6 };

typedef struct {
    size_t probe_bytes[CBM_MEM_OWNERSHIP_CLASSES]; /* size probed per class */
    bool owned[CBM_MEM_OWNERSHIP_CLASSES];         /* predicate said "ours" */
    bool allocated[CBM_MEM_OWNERSHIP_CLASSES];     /* the probe itself worked */
    int owned_count;
    int probed_count;
    bool all_owned; /* every successfully probed class came back owned */
} cbm_mem_ownership_audit_t;

/* Allocate one block per size class, ask the routing predicate whether the
 * allocator owns it, then free it. Pure measurement: mutates no globals. */
void cbm_mem_audit_ownership(cbm_mem_ownership_audit_t *out);

/* True when CBM_MEM_PHASES=1 turned the memory diagnostics on for this process:
 * the charge probe of the parallel pass and the block ownership check of the
 * memory core. */
bool cbm_mem_phases_enabled(void);

/* CBM_MEM_ALLOCATOR_STATS=1: write the allocator's own reserved / committed /
 * purged table into the log at `tag`. The worker leaves through _Exit, so
 * mimalloc's at-exit statistics never appear; this is the way to see them.
 * Inert unless the variable is set. */
void cbm_mem_allocator_stats_log(const char *tag);

#endif /* CBM_MEM_H */

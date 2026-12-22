/*
 * repro_post_extract_spin.c — extraction of a LibTomCrypt LUT prefix must return.
 *
 * Indexing a repository with libtomcrypt/src/math/fp/ltc_ecc_fp_mulmod.c never
 * ended: the worker sat in cbm_extract_file with the stack
 * nearest_import_ancestor -> ts_node_parent -> ts_node_child_with_descendant.
 *
 * The committed input is the prefix of that file that already failed to return:
 * the includes, the LTC_MUTEX_GLOBAL call, and the nested lut_orders initializer
 * through the FP_LUT > 8 rows. It is stored as .txt so indexing this repository
 * does not parse it as C. Its origin: fixtures/ORIGIN.txt.
 */

#include "test_framework.h"
#include "repro_harness.h"
#include "foundation/subprocess.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The child prints nothing, so this is its whole budget. Extraction takes
 * milliseconds; the defect ran for hours. */
enum { SPIN_TIMEOUT_MS = 120000 };

/* The fixture next to this source file; NULL when it cannot be read. */
static char *read_fixture(void) {
    char path[1024];
    snprintf(path, sizeof(path), "%s", __FILE__);
    rh_to_fwd_slashes(path);
    char *slash = strrchr(path, '/');
    size_t dir = slash ? (size_t)(slash - path) + 1 : 0;
    snprintf(path + dir, sizeof(path) - dir, "fixtures/post_extract_spin_lut.c.txt");
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    enum { FIXTURE_CAP = 1 << 16 };
    char *buf = malloc(FIXTURE_CAP);
    size_t got = buf ? fread(buf, 1, FIXTURE_CAP - 1, f) : 0;
    fclose(f);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    return buf;
}

TEST_ROLE(post_extract_spin_child) {
    (void)argc;
    (void)argv;
    char *content = read_fixture();
    if (!content) {
        return 3;
    }
    RFile file = {"ltc_ecc_fp_mulmod.c", content};
    RProj lp;
    memset(&lp, 0, sizeof(lp));
    cbm_store_t *store = rh_index_files(&lp, &file, 1);
    /* The table and the functions around it are in the graph, not only the file. */
    int ok = store && cbm_store_count_nodes(store, lp.project) > 3;
    rh_cleanup(&lp, store);
    free(content);
    return ok ? 0 : 2;
}

TEST(repro_post_extract_spin_extract_returns) {
    const char *const argv[] = {cbm_test_program_path, "post_extract_spin_child", NULL};
    cbm_proc_opts_t opts = {
        .bin = cbm_test_program_path, .argv = argv, .quiet_timeout_ms = SPIN_TIMEOUT_MS};
    cbm_proc_result_t result;
    ASSERT_EQ(cbm_subprocess_run(&opts, &result), 0);
    ASSERT_NEQ(result.outcome, CBM_PROC_HANG);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_EQ(result.exit_code, 0);
    PASS();
}

SUITE(repro_post_extract_spin) {
    RUN_TEST(repro_post_extract_spin_extract_returns);
}

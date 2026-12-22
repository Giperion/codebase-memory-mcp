/*
 * test_str_util.c — RED phase tests for foundation/str_util.
 */
#include "test_framework.h"
#include "../src/foundation/str_util.h"
#include "foundation/json_writer.h"
#include <math.h>

static CBMArena a;

static void setup(void) {
    cbm_arena_init(&a);
}
static void teardown(void) {
    cbm_arena_destroy(&a);
}

TEST(str_split) {
    setup();
    int count = 0;
    char **parts = cbm_str_split(&a, "a/b/c/d", '/', &count);
    ASSERT_EQ(count, 4);
    ASSERT_STR_EQ(parts[0], "a");
    ASSERT_STR_EQ(parts[1], "b");
    ASSERT_STR_EQ(parts[2], "c");
    ASSERT_STR_EQ(parts[3], "d");
    teardown();
    PASS();
}

TEST(str_split_empty) {
    setup();
    int count = 0;
    char **parts = cbm_str_split(&a, "", '/', &count);
    ASSERT_EQ(count, 1);
    ASSERT_STR_EQ(parts[0], "");
    teardown();
    PASS();
}

TEST(str_split_no_delim) {
    setup();
    int count = 0;
    char **parts = cbm_str_split(&a, "hello", '/', &count);
    ASSERT_EQ(count, 1);
    ASSERT_STR_EQ(parts[0], "hello");
    teardown();
    PASS();
}

TEST(str_split_null_string) {
    setup();
    int count = 0;
    ASSERT_NULL(cbm_str_split(&a, NULL, '/', &count));
    teardown();
    PASS();
}

TEST(str_split_null_out_count) {
    setup();
    ASSERT_NULL(cbm_str_split(&a, "a/b", '/', NULL));
    teardown();
    PASS();
}

/* ── validate_shell_arg tests ─────────────────────────────────── */

TEST(validate_shell_arg_null) {
    ASSERT_FALSE(cbm_validate_shell_arg(NULL));
    PASS();
}

TEST(validate_shell_arg_safe) {
    ASSERT_TRUE(cbm_validate_shell_arg("hello-world_123"));
    PASS();
}

TEST(validate_shell_arg_single_quote) {
    ASSERT_FALSE(cbm_validate_shell_arg("it's bad"));
    PASS();
}

TEST(validate_shell_arg_semicolon) {
    ASSERT_FALSE(cbm_validate_shell_arg("cmd; rm -rf"));
    PASS();
}

TEST(validate_shell_arg_pipe) {
    ASSERT_FALSE(cbm_validate_shell_arg("cmd | evil"));
    PASS();
}

TEST(validate_shell_arg_ampersand) {
    ASSERT_FALSE(cbm_validate_shell_arg("cmd & bg"));
    PASS();
}

TEST(validate_shell_arg_dollar) {
    ASSERT_FALSE(cbm_validate_shell_arg("$HOME"));
    PASS();
}

TEST(validate_shell_arg_backtick) {
    ASSERT_FALSE(cbm_validate_shell_arg("`whoami`"));
    PASS();
}

TEST(validate_shell_arg_newline) {
    ASSERT_FALSE(cbm_validate_shell_arg("line1\nline2"));
    PASS();
}

TEST(validate_shell_arg_carriage_return) {
    ASSERT_FALSE(cbm_validate_shell_arg("line1\rline2"));
    PASS();
}

TEST(validate_shell_arg_backslash) {
    /* Backslash is allowed on Windows (path separator) */
    ASSERT_TRUE(cbm_validate_shell_arg("path\\to\\file"));
    PASS();
}

TEST(validate_shell_arg_empty) {
    ASSERT_TRUE(cbm_validate_shell_arg(""));
    PASS();
}

TEST(validate_shell_arg_spaces) {
    ASSERT_TRUE(cbm_validate_shell_arg("hello world with spaces"));
    PASS();
}

/* ── JSON Escaping tests ──────────────────────────────────────── */

TEST(json_escape_control_chars) {
    char buf[64];
    const char *input = "A\x01"
                        "B\n";
    int len = cbm_json_escape(buf, sizeof(buf), input);
    ASSERT_STR_EQ(buf, "A\\u0001B\\n");
    ASSERT_EQ(len, 10);
    PASS();
}

/* A truncated escape must never end inside a multibyte UTF-8 sequence: the
 * callee text of a CALLS edge is escaped into a fixed buffer, and a cut umlaut
 * persisted bytes SQLite could not decode as text (2026-09-16 probe: rust,
 * java and typescript stores). "aé" is a, 0xC3, 0xA9. */
TEST(json_escape_never_splits_utf8) {
    char buf[3]; /* room for two payload bytes + NUL: the lead byte would fit, its continuation not
                  */
    int len = cbm_json_escape(buf, sizeof(buf), "a\xC3\xA9");
    ASSERT_STR_EQ(buf, "a");
    ASSERT_EQ(len, 1);

    char whole[4];
    len = cbm_json_escape(whole, sizeof(whole), "a\xC3\xA9");
    ASSERT_STR_EQ(whole, "a\xC3\xA9");
    ASSERT_EQ(len, 3);

    /* A four-byte sequence cut after two bytes is dropped whole. */
    char emoji[3];
    len = cbm_json_escape(emoji, sizeof(emoji), "\xF0\x9F\x98\x80z");
    ASSERT_STR_EQ(emoji, "");
    ASSERT_EQ(len, 0);
    PASS();
}

/* ── SNPRINTF_APPEND tests ────────────────────────────────────── */

TEST(snprintf_append_basic) {
    char buf[64];
    int off = 0;
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, "hello");
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, " world");
    ASSERT_STR_EQ(buf, "hello world");
    ASSERT_EQ(off, 11);
    PASS();
}

TEST(snprintf_append_fills_exactly) {
    char buf[6];
    int off = 0;
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, "hello");
    ASSERT_STR_EQ(buf, "hello");
    ASSERT_EQ(off, 5);
    PASS();
}

TEST(snprintf_append_overflow) {
    char buf[8];
    int off = 0;
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, "hello world this is way too long");
    /* offset clamped to sizeof(buf) - 1 */
    ASSERT_EQ(off, 7);
    /* buffer is null-terminated and truncated */
    ASSERT_EQ(strlen(buf), 7);
    PASS();
}

TEST(snprintf_append_multiple_sequential) {
    char buf[32];
    int off = 0;
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, "a=%d", 1);
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, " b=%d", 2);
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, " c=%d", 3);
    CBM_SNPRINTF_APPEND(buf, sizeof(buf), off, " d=%d", 4);
    ASSERT_STR_EQ(buf, "a=1 b=2 c=3 d=4");
    ASSERT_EQ(off, 15);
    PASS();
}

/* A valid document keeps the strict writer's exact bytes. One the strict writer
 * refuses over bytes that are not UTF-8 is still strict JSON, each such byte an
 * escaped U+FFFD. Any other refusal stays a refusal. */
TEST(json_write_text_keeps_valid_documents_and_repairs_refused_ones) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    ASSERT(yyjson_mut_obj_add_strcpy(doc, root, "plain", "caf\xc3\xa9"));
    size_t length = 0;
    char *json = cbm_json_write_text(doc, cbm_json_writer_allocator(), &length);
    ASSERT_STR_EQ(json, "{\"plain\":\"caf\xc3\xa9\"}");
    ASSERT_EQ((int)length, (int)strlen(json));
    cbm_free(CBM_MEM_CLASS_OTHER, json);

    yyjson_mut_val *list = yyjson_mut_arr(doc);
    ASSERT(yyjson_mut_obj_add_val(doc, root, "list", list));
    ASSERT(yyjson_mut_arr_add_strcpy(doc, list, "x\xe9"));
    ASSERT(yyjson_mut_obj_add_strcpy(doc, root, "k\xe9y", "\xe2\x82"));
    ASSERT(yyjson_mut_write(doc, 0, NULL) == NULL);
    json = cbm_json_write_text(doc, cbm_json_writer_allocator(), &length);
    ASSERT_STR_EQ(json, "{\"plain\":\"caf\\u00E9\",\"list\":[\"x\\uFFFD\"],"
                        "\"k\\uFFFDy\":\"\\uFFFD\\uFFFD\"}");
    ASSERT_EQ((int)length, (int)strlen(json));
    yyjson_doc *strict = yyjson_read(json, length, 0);
    ASSERT_NOT_NULL(strict);
    yyjson_val *back = yyjson_doc_get_root(strict);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(back, "plain")), "caf\xc3\xa9");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(yyjson_obj_get(back, "list"), 0)), "x\xef\xbf\xbd");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(back, "k\xef\xbf\xbdy")),
                  "\xef\xbf\xbd\xef\xbf\xbd");
    yyjson_doc_free(strict);
    cbm_free(CBM_MEM_CLASS_OTHER, json);
    yyjson_mut_doc_free(doc);

    yyjson_mut_doc *not_finite = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *not_finite_root = yyjson_mut_obj(not_finite);
    yyjson_mut_doc_set_root(not_finite, not_finite_root);
    ASSERT(yyjson_mut_obj_add_real(not_finite, not_finite_root, "n", NAN));
    ASSERT(cbm_json_write_text(not_finite, NULL, NULL) == NULL);
    yyjson_mut_doc_free(not_finite);
    yyjson_mut_doc *empty = yyjson_mut_doc_new(NULL);
    ASSERT(cbm_json_write_text(empty, NULL, NULL) == NULL);
    yyjson_mut_doc_free(empty);
    PASS();
}

SUITE(str_util) {
    RUN_TEST(json_write_text_keeps_valid_documents_and_repairs_refused_ones);
    RUN_TEST(str_split);
    RUN_TEST(str_split_empty);
    RUN_TEST(str_split_no_delim);
    /* NULL safety */
    RUN_TEST(str_split_null_string);
    RUN_TEST(str_split_null_out_count);
    /* path_join edge cases */
    /* path_ext edge cases */
    /* path_base edge cases */
    /* validate_shell_arg */
    RUN_TEST(validate_shell_arg_null);
    RUN_TEST(validate_shell_arg_safe);
    RUN_TEST(validate_shell_arg_single_quote);
    RUN_TEST(validate_shell_arg_semicolon);
    RUN_TEST(validate_shell_arg_pipe);
    RUN_TEST(validate_shell_arg_ampersand);
    RUN_TEST(validate_shell_arg_dollar);
    RUN_TEST(validate_shell_arg_backtick);
    RUN_TEST(validate_shell_arg_newline);
    RUN_TEST(validate_shell_arg_carriage_return);
    RUN_TEST(validate_shell_arg_backslash);
    RUN_TEST(validate_shell_arg_empty);
    RUN_TEST(validate_shell_arg_spaces);
    /* JSON Escaping */
    RUN_TEST(json_escape_control_chars);
    RUN_TEST(json_escape_never_splits_utf8);
    /* SNPRINTF_APPEND */
    RUN_TEST(snprintf_append_basic);
    RUN_TEST(snprintf_append_fills_exactly);
    RUN_TEST(snprintf_append_overflow);
    RUN_TEST(snprintf_append_multiple_sequential);
}

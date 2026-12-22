/*
 * test_language.c — Language detection from file name, extension and content.
 */
#include "../src/foundation/compat.h"
#include "../src/foundation/compat_fs.h"
#include "test_framework.h"
#include "discover/discover.h"

static const struct {
    const char *ext;
    CBMLanguage expected;
} EXTENSIONS[] = {
    {".c", CBM_LANG_C},
    {".cpp", CBM_LANG_CPP},
    {".cc", CBM_LANG_CPP},
    {".cxx", CBM_LANG_CPP},
    {".h", CBM_LANG_CPP},
    {".hpp", CBM_LANG_CPP},
    {".hh", CBM_LANG_CPP},
    {".hxx", CBM_LANG_CPP},
    /* C++20 modules */
    {".ixx", CBM_LANG_CPP},
    {".cppm", CBM_LANG_CPP},
    {".ccm", CBM_LANG_CPP},
    /* inline and template implementations */
    {".inl", CBM_LANG_CPP},
    {".ipp", CBM_LANG_CPP},
    {".tpp", CBM_LANG_CPP},
    /* CUDA */
    {".cu", CBM_LANG_CPP},
    {".cuh", CBM_LANG_CPP},
    {".cs", CBM_LANG_CSHARP},
    /* Razor: the C# grammar recovers the code blocks */
    {".razor", CBM_LANG_CSHARP},
    {".cshtml", CBM_LANG_CSHARP},
    {".rs", CBM_LANG_RUST},
    /* not indexed */
    {".py", CBM_LANG_COUNT},
    {".go", CBM_LANG_COUNT},
    {".ts", CBM_LANG_COUNT},
    {".json", CBM_LANG_COUNT},
    {".xyz", CBM_LANG_COUNT},
    {".", CBM_LANG_COUNT},
    {"", CBM_LANG_COUNT},
};

TEST(lang_ext_table) {
    for (size_t i = 0; i < sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]); i++) {
        CBMLanguage got = cbm_language_for_extension(EXTENSIONS[i].ext);
        if (got != EXTENSIONS[i].expected) {
            printf("  extension '%s'\n", EXTENSIONS[i].ext);
        }
        ASSERT_EQ(got, EXTENSIONS[i].expected);
    }
    ASSERT_EQ(cbm_language_for_extension(NULL), CBM_LANG_COUNT);
    PASS();
}

/* The last extension decides; a file without one has no language. */
TEST(lang_filename) {
    ASSERT_EQ(cbm_language_for_filename("main.cpp"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_language_for_filename("actor.generated.h"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_language_for_filename("Program.cs"), CBM_LANG_CSHARP);
    ASSERT_EQ(cbm_language_for_filename("lib.rs"), CBM_LANG_RUST);
    ASSERT_EQ(cbm_language_for_filename("notes.c.txt"), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename("README"), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename("cpp"), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename("trailing."), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename(""), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename(NULL), CBM_LANG_COUNT);
    PASS();
}

TEST(lang_names) {
    ASSERT_STR_EQ(cbm_language_name(CBM_LANG_C), "C");
    ASSERT_STR_EQ(cbm_language_name(CBM_LANG_CPP), "C++");
    ASSERT_STR_EQ(cbm_language_name(CBM_LANG_CSHARP), "C#");
    ASSERT_STR_EQ(cbm_language_name(CBM_LANG_RUST), "Rust");
    ASSERT_STR_EQ(cbm_language_name(CBM_LANG_COUNT), "Unknown");
    ASSERT_STR_EQ(cbm_language_name((CBMLanguage)-1), "Unknown");
    PASS();
}

TEST(lang_all_have_names) {
    for (int i = 0; i < CBM_LANG_COUNT; i++) {
        const char *name = cbm_language_name((CBMLanguage)i);
        ASSERT_NOT_NULL(name);
        ASSERT_TRUE(strcmp(name, "Unknown") != 0);
    }
    PASS();
}

/* .inc is C++ only where its content says so: BitBake recipes, ObjectScript
 * includes and others share the extension. The recipe bodies deliberately
 * contain misleading C-like code. */
TEST(lang_inc_needs_c_family_content) {
    static const struct {
        const char *content;
        CBMLanguage expected;
    } cases[] = {
        {"#include \"sample.h\"\nextern \"C\" int sample_export() { return 0; }\n", CBM_LANG_CPP},
        {"extern \"C\" __declspec(dllexport) int sample_export() { return 0; }\n", CBM_LANG_CPP},
        {"#define SAMPLE_CALLBACK(T) T\nstatic SAMPLE_CALLBACK(int) sample() { return 0; }\n",
         CBM_LANG_CPP},
        {"/* in-function fragment */\n#ifdef SAMPLE_ENABLED\nif (check()) return 1;\n#endif\n",
         CBM_LANG_CPP},
        {"int sample(void) { return 0; }\n", CBM_LANG_CPP},
        {" \t# include <stdint.h>\r\n", CBM_LANG_CPP},
        {"/* example:\nextern \"C\" int example();\n*/\nSUMMARY = \"sample\"\n", CBM_LANG_COUNT},
        {"// extern \"C\" example only\n", CBM_LANG_COUNT},
        {"#include_extra \"sample.h\"\n", CBM_LANG_COUNT},
        {"#define Value 1\n", CBM_LANG_COUNT},
        {"#ifndef SAMPLE\n#define SAMPLE 1\n#endif\n", CBM_LANG_COUNT},
        {"ROUTINE Sample [Type=INC]\n#define Value 1\n", CBM_LANG_COUNT},
        {"#def1arg Value(%x) %x\n", CBM_LANG_COUNT},
        {"#; ObjectScript comment\n", CBM_LANG_COUNT},
        {"# recipe\nSUMMARY = \"sample\"\nrequire base.inc\n", CBM_LANG_COUNT},
        {"SRC_URI += \"file://sample.c\"\ndo_compile() {\nif (check) { return; }\n}\n",
         CBM_LANG_COUNT},
        {"python do_generate() {\nif (ready):\n    pass\n}\n", CBM_LANG_COUNT},
        {"do_compile() {\ncat <<'EOF'\n#include <stdio.h>\nstatic int sample;\nEOF\n}\n",
         CBM_LANG_COUNT},
        {"require base.inc\nextern \"C\" example in recipe text\n", CBM_LANG_COUNT},
        {"", CBM_LANG_COUNT},
    };
    char path[512];
    snprintf(path, sizeof(path), "%s/cbm_lang_inc_routing.inc", cbm_tmpdir());
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        FILE *f = fopen(path, "wb");
        ASSERT_NOT_NULL(f);
        ASSERT_GTE(fputs(cases[i].content, f), 0);
        ASSERT_EQ(fclose(f), 0);
        CBMLanguage by_probe = cbm_disambiguate_inc(path);
        CBMLanguage by_file = cbm_language_for_file("sample.inc", path);
        remove(path);
        ASSERT_EQ(by_probe, cases[i].expected);
        ASSERT_EQ(by_file, cases[i].expected);
    }
    ASSERT_EQ(cbm_disambiguate_inc(NULL), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_disambiguate_inc(path), CBM_LANG_COUNT); /* no longer there */
    PASS();
}

/* Only .inc is read; every other name decides without opening the file. */
TEST(lang_file_reads_only_inc) {
    ASSERT_EQ(cbm_language_for_file("main.cpp", "no/such/file.cpp"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_language_for_file("README", "no/such/README"), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_file("table.inc", "no/such/table.inc"), CBM_LANG_COUNT);
    PASS();
}

SUITE(language) {
    RUN_TEST(lang_ext_table);
    RUN_TEST(lang_filename);
    RUN_TEST(lang_names);
    RUN_TEST(lang_all_have_names);
    RUN_TEST(lang_inc_needs_c_family_content);
    RUN_TEST(lang_file_reads_only_inc);
}

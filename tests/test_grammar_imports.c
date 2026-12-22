/*
 * test_grammar_imports.c — IMPORTS extraction for every language.
 *
 * cbm_extract_file() must capture the include/using/use statements of each
 * language (imports.count >= N). The graph IMPORTS edge, which needs module
 * resolution, is covered by test_lang_contract.c.
 */
#include "test_framework.h"
#include "cbm.h"

#include <string.h>

typedef struct {
    const char *name;
    CBMLanguage lang;
    const char *filename;
    const char *content;
    int expected; /* imports.count must be >= this */
} ImportCase;

static const ImportCase IMPORT_CASES[] = {
    {"c", CBM_LANG_C, "imports_fixture.c",
     "#include <stdio.h>\n#include \"mymodule.h\"\n\nint main(void) {\n    return 0;\n}\n", 2},
    {"cpp", CBM_LANG_CPP, "main.cpp",
     "#include <iostream>\n#include \"widget.h\"\n\nint main() {\n    std::cout << \"hi\\n\";\n    return 0;\n}\n",
     2},
    {"csharp", CBM_LANG_CSHARP, "Imports.cs",
     "using System;\nusing static System.Math;\nusing Json = System.Text.Json;\n\nnamespace Demo;\n\nclass Program\n{\n    static void Main() => Console.WriteLine(Sqrt(4.0));\n}\n",
     3},
    {"rust", CBM_LANG_RUST, "imports.rs",
     "use std::collections::HashMap;\nuse std::fmt::{self, Display};\nuse serde::Serialize;\n\nfn main() {\n    let _m: HashMap<String, i32> = HashMap::new();\n}\n",
     3},
};

TEST(grammar_imports_extracted) {
    int n = (int)(sizeof(IMPORT_CASES) / sizeof(IMPORT_CASES[0]));
    int failures = 0;
    for (int i = 0; i < n; i++) {
        const ImportCase *c = &IMPORT_CASES[i];
        CBMFileResult *r = cbm_extract_file(c->content, (int)strlen(c->content), c->lang, "imp",
                                            c->filename, 0, NULL, NULL);
        if (!r) {
            fprintf(stderr, "  [IMPORTS] FAIL %-12s extract returned NULL\n", c->name);
            failures++;
            continue;
        }
        int got = r->imports.count;
        cbm_free_result(r);
        if (got < c->expected) {
            fprintf(stderr, "  [IMPORTS] FAIL %-12s imports=%d expected>=%d\n", c->name, got,
                    c->expected);
            failures++;
        }
    }
    ASSERT_EQ(failures, 0);
    PASS();
}

SUITE(grammar_imports) {
    RUN_TEST(grammar_imports_extracted);
}

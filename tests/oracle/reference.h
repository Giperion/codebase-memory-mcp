// The reference symbols of one source file, as stored in the cache folder.
#pragma once
#include "util.h"

enum SymbolFlag : unsigned {
    SYM_SPELLED = 1,    // the name stands in the file at this line and column
    SYM_DEFINITION = 2, // has a body
    SYM_FORWARD = 4,    // forward declaration of a type
    SYM_OPTIONAL = 8,   // a tool may report it or not: using-declarations, explicit instantiations, deduction guides
    SYM_QUALIFIED = 16, // written with its scope, "void A::f()"
    SYM_IN_CLASS_FRIEND = 32,
};

struct RefSymbol {
    std::string kind;                       // names as in cbm_sym_kind_name()
    int line = 0, column = 0, end_line = 0; // 1-based
    unsigned flags = 0;
    std::string scope; // "A::B" without unnamed parts; "?X" is made by a macro or named after its unnamed type, "?X|Y"
                       // is X written as macro Y
    std::string name;
    std::string macro;       // the macro invocation that produced it
    std::string pasted_from; // the macro argument that is a part of the made-up name, or the macro written instead
};

enum class Trust {
    CLEAN,     // no errors: also what is missing here can be trusted
    TOLERABLE, // some errors: what is listed is right, but something may be missing
    UNRELIABLE // a header was not found, or too many errors
};

struct Reference {
    std::string path, module, variant;
    int errors = 0, fatal = 0;
    std::vector<std::pair<int, std::string>> messages; // line and text of the first errors
    std::vector<std::pair<int, int>> inactive;         // lines switched off by the preprocessor, inclusive
    std::vector<int> friends;                          // lines with the keyword friend
    std::vector<RefSymbol> symbols;
    std::string failure; // no result at all: why

    Trust trust() const;
    bool is_inactive(int line) const;
    std::string to_text() const;
    bool from_text(const std::string &text);
};

std::string reference_file(const std::string &folder, const std::string &path);
bool load_reference(const std::string &folder, const std::string &path, Reference &out);

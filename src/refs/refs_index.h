// The parts of the index that the resolver needs, see names/name_internal.h.
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include "lang/cpp_tokens.h"
#include "names/name_internal.h"
}

namespace refs {

enum : uint32_t { NONE = NI_NO_ID };

struct Range {
    const uint32_t *first = nullptr, *last = nullptr;
    const uint32_t *begin() const {
        return first;
    }
    const uint32_t *end() const {
        return last;
    }
    size_t size() const {
        return size_t(last - first);
    }
    bool empty() const {
        return first == last;
    }
};

struct Links {
    const ni_link_t *first, *last;
    const ni_link_t *begin() const {
        return first;
    }
    const ni_link_t *end() const {
        return last;
    }
};

enum : uint8_t {
    FILE_HEADER = 1,         // others include it
    FILE_OTHER_PLATFORM = 2, // see cbm_refs_platform_folders
    FILE_CPP = 4,            // in the language that this resolver knows, and with tokens
    FILE_DIALECT = 8,        // see cbm_refs_dialect_tails
    FILE_ASIDE = 16,         // see cbm_refs_aside_folders
    FILE_THIRD_PARTY = 32    // CBM_FILEF_THIRD_PARTY: here it is quick to read for all files in any order
};

struct RefIndex {
    const cbm_name_index_t *index = nullptr;
    const ni_header_t *head = nullptr;
    const uint16_t *tokens = nullptr;
    const uint32_t *local_names = nullptr;
    const ni_file_t *files = nullptr;
    const ni_decl_t *decls = nullptr; // symbols, numbered in the order of the source: a "symbol" is a number of these
    const ni_scope_t *scopes = nullptr;
    std::vector<uint8_t> file_marks; // FILE_*
    size_t truncated_files = 0;      // see cbm_token_sink_t.truncated

    RefIndex() = default;
    RefIndex(const RefIndex &) = delete;
    ~RefIndex() {
        cbm_name_index_close(const_cast<cbm_name_index_t *>(index));
    }
    bool open(const char *path, const char **why);

    std::string_view name(uint32_t id) const {
        uint32_t len = 0;
        const char *text = id == NONE ? "" : ni_name(index, id, &len);
        return {text, len};
    }
    uint32_t find_name(std::string_view text) const {
        return ni_find_name(index, text.data(), text.size());
    }
    uint32_t kinds_of(uint32_t name) const {
        return name < head->names ? index->kinds[name] : 0;
    } // bit per kind
    uint32_t find_scope(uint32_t parent, uint32_t name) const;
    Range symbols_named(uint32_t name) const { // ordered by scope, forward declarations last in each
        return name < head->names
                   ? Range{index->by_scope + index->groups[name], index->by_scope + index->groups[name + 1]}
                   : Range();
    }
    Range symbols_in(uint32_t scope, uint32_t name) const;
    Range files_with(uint32_t name) const {
        return name == NONE
                   ? Range()
                   : Range{index->postings + index->name_files[name], index->postings + index->name_files[name + 1]};
    }
    Links links_of(uint32_t file) const {
        const ni_link_t *first = index->links + files[file].links;
        return {first, first + files[file].link_count};
    }
    // The headers that the build puts in front of the file: rows up to one with the file NONE.
    const ni_forced_t *forced_in(uint32_t file) const {
        return index->forced + files[file].forced;
    }
    const char *path(uint32_t file) const {
        return index->paths + files[file].path;
    }
    uint32_t find_file(const char *path) const {
        int32_t file = ni_find_file(index, path);
        return file < 0 ? uint32_t(NONE) : uint32_t(file);
    }
    // IMPLEMENT_SIMPLE_AUTOMATION_TEST(FName, ...); "TEST_CLASS(FName, ...) { ... };", but no "TEST(...) { statements
    // }"
    bool is_test_class(const ni_decl_t &s) const;
    bool is_class(const ni_decl_t &s) const {
        return (s.kind >= CBM_SYM_CLASS && s.kind <= CBM_SYM_INTERFACE) || is_test_class(s);
    }
    uint32_t line_of(uint32_t file, uint32_t token) const;
    std::string scope_text(uint32_t scope) const;
    std::string full_name(uint32_t symbol) const;
};

// Appends the numbers of the tokens [first, last] in a row of tokens.
void find_tokens(const uint16_t *tokens, uint32_t count, uint16_t first, uint16_t last, std::vector<uint32_t> &out);

inline bool is_type_kind(uint8_t kind) {
    return (kind >= CBM_SYM_CLASS && kind <= CBM_SYM_ENUM) || kind == CBM_SYM_ALIAS || kind == CBM_SYM_DELEGATE;
}
inline bool is_class_kind(uint8_t kind) {
    return kind >= CBM_SYM_CLASS && kind <= CBM_SYM_INTERFACE;
}
inline bool is_function_kind(uint8_t kind) {
    return kind == CBM_SYM_FUNCTION || kind == CBM_SYM_METHOD || kind == CBM_SYM_TEST;
}
inline bool is_value_kind(uint8_t kind) {
    return kind == CBM_SYM_FIELD || kind == CBM_SYM_VARIABLE || kind == CBM_SYM_ENUM_MEMBER;
}

// Calls use(word) for each word of a list with blanks between them.
template <class F> void each_word(const char *list, F use) {
    while (*list) {
        size_t len = strcspn(list, " ");
        if (len) {
            use(std::string_view(list, len));
        }
        list += len + (list[len] == ' ');
    }
}

} // namespace refs

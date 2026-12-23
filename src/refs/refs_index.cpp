#include "refs/refs_index.h"

#include "refs/refs_data.h"

#include <emmintrin.h>

#include <algorithm>

namespace refs {

static bool is_in(const char *path, const char *const *folders) {
    for (; *folders; folders++) {
        if (strstr(path, *folders)) {
            return true;
        }
    }
    return false;
}

static bool has_tail(const char *path, const char *const *tails) {
    const char *tail = strrchr(path, '.');
    for (; tail && *tails; tails++) {
        if (!_stricmp(tail, *tails)) {
            return true;
        }
    }
    return false;
}

static bool is_header(const char *path) {
    return strrchr(path, '.') && !has_tail(path, cbm_refs_source_tails);
}

void find_tokens(const uint16_t *tokens, uint32_t count, uint16_t first, uint16_t last, std::vector<uint32_t> &out) {
    const __m128i base = _mm_set1_epi16(short(first)), span = _mm_set1_epi16(short(last - first));
    uint32_t i = 0;
    auto outside = [&](uint32_t at) { // 0 where it fits
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(tokens + at));
        return _mm_subs_epu16(_mm_sub_epi16(v, base), span);
    };
    for (; i + 16 <= count; i += 16) {
        const __m128i zero = _mm_setzero_si128();
        __m128i fits = _mm_packs_epi16(_mm_cmpeq_epi16(outside(i), zero), _mm_cmpeq_epi16(outside(i + 8), zero));
        for (uint32_t m = uint32_t(_mm_movemask_epi8(fits)); m; m &= m - 1) {
            out.push_back(i + uint32_t(__builtin_ctz(m)));
        }
    }
    for (; i < count; i++) {
        if (tokens[i] >= first && tokens[i] <= last) {
            out.push_back(i);
        }
    }
}

// Does the index have the language of this resolver? NI_MAX_LANGS if not.
static uint32_t find_language(const cbm_name_index_t *ix) {
    for (uint32_t i = 0; i < ix->head->langs; i++) {
        if (!strcmp(ix->langs[i].name, "c++")) {
            return i;
        }
    }
    return NI_MAX_LANGS;
}

bool RefIndex::open(const char *path, const char **why) {
    index = cbm_name_index_open(path);
    if (!index) {
        *why = "there is no index, or it is damaged or of another version";
        return false;
    }
    if (!cbm_name_index_verify(index)) { // nothing below checks what it reads
        *why = "the index is damaged";
        return false;
    }
    head = index->head;
    tokens = index->tokens;
    local_names = index->local_names;
    files = index->files;
    decls = index->decls;
    scopes = index->scopes;
    uint32_t cpp = find_language(index);
    file_marks.resize(head->files);
    for (uint32_t i = 0; i < head->files; i++) {
        const char *text = this->path(i);
        bool known = files[i].lang == cpp && (files[i].marks & NI_FILE_TOKENS);
        file_marks[i] = uint8_t((is_header(text) ? FILE_HEADER : 0) | (known ? FILE_CPP : 0) |
                                (is_in(text, cbm_refs_platform_folders) ? FILE_OTHER_PLATFORM : 0) |
                                (has_tail(text, cbm_refs_dialect_tails) ? FILE_DIALECT : 0) |
                                (is_in(text, cbm_refs_aside_folders) ? FILE_ASIDE : 0) |
                                (files[i].flags & CBM_FILEF_THIRD_PARTY ? FILE_THIRD_PARTY : 0));
        truncated_files += (files[i].marks & NI_FILE_TRUNCATED) != 0;
    }
    return true;
}

// Scopes are sorted by parent and name.
uint32_t RefIndex::find_scope(uint32_t parent, uint32_t wanted) const {
    if (wanted == NONE || parent == NONE) {
        return NONE;
    }
    const ni_scope_t *end = scopes + head->scopes;
    const ni_scope_t *found =
        std::lower_bound(scopes + 1, end, ni_scope_t{parent, wanted}, [](const ni_scope_t &a, const ni_scope_t &b) {
            return a.parent != b.parent ? a.parent < b.parent : a.name < b.name;
        });
    return found < end && found->parent == parent && found->name == wanted ? uint32_t(found - scopes) : uint32_t(NONE);
}

Range RefIndex::symbols_in(uint32_t scope, uint32_t wanted) const {
    if (wanted == NONE || scope == NONE) {
        return {};
    }
    Range all = symbols_named(wanted);
    const uint32_t *first =
        std::lower_bound(all.first, all.last, scope, [&](uint32_t s, uint32_t v) { return decls[s].scope < v; });
    const uint32_t *last = first;
    if (first != all.last && decls[*first].scope == scope) {
        last = std::upper_bound(first, all.last, scope, [&](uint32_t v, uint32_t s) { return v < decls[s].scope; });
    }
    return {first, last};
}

bool RefIndex::is_test_class(const ni_decl_t &s) const {
    if (s.kind != CBM_SYM_TEST || s.body_token == NONE) {
        return s.kind == CBM_SYM_TEST;
    }
    const ni_decl_t *end = decls + files[s.file].first + files[s.file].count;
    for (const ni_decl_t *m = &s + 1; m < end && m->decl_token < s.end_token; m++) {
        if (m->parent == uint32_t(&s - decls) &&
            (m->kind == CBM_SYM_METHOD || m->kind == CBM_SYM_FIELD || m->kind == CBM_SYM_TEST)) {
            return true;
        }
    }
    return false;
}

uint32_t RefIndex::line_of(uint32_t f, uint32_t token) const {
    const uint8_t *p = index->lines + files[f].lines, *end = p + files[f].line_count;
    uint32_t line = 1, count = 0;
    for (; p < end; p++) {
        count += *p;
        if (count > token) {
            break;
        }
        line += *p != 255;
    }
    return line;
}

std::string RefIndex::scope_text(uint32_t scope) const {
    std::string text;
    for (; scope && scope != NONE; scope = scopes[scope].parent) {
        text.insert(0, std::string(name(scopes[scope].name)) + (text.empty() ? "" : "::"));
    }
    return text;
}

std::string RefIndex::full_name(uint32_t symbol) const {
    if (symbol == NONE) {
        return "?";
    }
    std::string scope = decls[symbol].kind == CBM_SYM_MACRO ? "" : scope_text(decls[symbol].scope);
    return scope + (scope.empty() ? "" : "::") + std::string(name(decls[symbol].name));
}

} // namespace refs

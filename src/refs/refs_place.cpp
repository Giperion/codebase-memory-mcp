#include "refs/refs_place.h"

#include "refs/refs_data.h"

extern "C" {
#include "names/name_source.h"
#include "names/name_text.h"
}

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <tuple>

namespace refs {

namespace {

// ---- the text as it is now, beside the file of the index ----

// Its tokens have the names of the index. A name that the index does not have gets the number of a
// word that means nothing in it and does not stand in the file: so new local variables are found.
class TextNow {
  public:
    TextNow(const RefIndex &ix, uint32_t file) : ix(ix), file(file) {
        cbm_sym_sink_init(&symbols);
        cbm_token_sink_init(&tokens);
    }
    TextNow(const TextNow &) = delete;
    ~TextNow() {
        cbm_sym_sink_free(&symbols);
        cbm_token_sink_free(&tokens);
        cbm_source_free(&source);
    }
    bool load(const cbm_ref_place_t &place, const char **why);

    const RefIndex &ix;
    const uint32_t file;
    const char *text = "";
    size_t len = 0;
    cbm_sym_sink_t symbols;
    cbm_token_sink_t tokens;           // `places` has one entry per symbol
    View view, old;                    // `old`: of the index
    bool same = false;                 // both have the same tokens
    std::vector<uint32_t> old_symbols; // for each symbol the same one of the index, or NONE

    uint32_t token_at(size_t offset) const { // NONE if none starts there
        const uint32_t *start = tokens.positions, *end = start + tokens.count;
        const uint32_t *found = std::lower_bound(start, end, uint32_t(offset));
        return found < end && *found == offset ? uint32_t(found - start) : uint32_t(NONE);
    }
    bool equal(uint32_t now, uint32_t then) const {
        return view.is_name(now) ? old.is_name(then) && view.name(now) == old.name(then) : view.t[now] == old.t[then];
    }
    bool equal(uint32_t now, uint32_t now_end, uint32_t then, uint32_t then_end) const {
        if (now_end - now != then_end - then || then_end > old.count || now_end > view.count) {
            return false;
        }
        for (uint32_t i = 0; now + i < now_end; i++) {
            if (!equal(now + i, then + i)) {
                return false;
            }
        }
        return true;
    }
    // The innermost symbol around a token, -1 at file level.
    int32_t around(uint32_t token) const;
    std::string scope_of(uint32_t symbol) const;
    cbm_ref_spot_t spot(size_t offset, size_t size, std::deque<std::string> &texts) const;

  private:
    cbm_source_t source = {};
    std::string given;
    std::vector<uint32_t> names;
    void find_names();
    void find_old_symbols();
};

bool TextNow::load(const cbm_ref_place_t &place, const char **why) {
    enum { PADDING = 32, LARGEST = 64 << 20 };
    if (place.text) {
        if (place.len > LARGEST) {
            *why = "the text is too large";
            return false;
        }
        given.assign(place.text, place.len);
        given.append(PADDING, '\0');
        source.text = given.data();
        source.len = place.len;
    } else {
        std::string path = std::string(ix.index->root) + "/" + ix.path(file);
        wchar_t *wide = cbm_path_to_wide(path.c_str());
        cbm_source_status_t status = wide ? cbm_source_read(&source, wide, ix.files[file].size) : CBM_SOURCE_NO_MEMORY;
        free(wide);
        if (status != CBM_SOURCE_OK) {
            *why = cbm_source_status_text(status);
            return false;
        }
    }
    text = source.text;
    len = source.len;
    const cbm_lang_module_t *lang = cbm_source_lang(ix.path(file), &source);
    if (!lang || !lang->tokenize) {
        *why = "this file is no C or C++";
        return false;
    }
    if (!cbm_source_scan_tokens(lang, ix.path(file), &source, &symbols, &tokens) || tokens.failed || symbols.failed ||
        tokens.place_count != symbols.count) {
        *why = "the file cannot be read as C or C++";
        return false;
    }
    find_names();
    view = {tokens.tokens, tokens.count, names.data(), nullptr};
    old = {ix.tokens + ix.files[file].tokens, ix.files[file].token_count, ix.local_names + ix.files[file].names,
           nullptr};
    same = equal(0, view.count, 0, old.count);
    find_old_symbols();
    return true;
}

void TextNow::find_names() {
    std::unordered_set<uint32_t> used;
    std::vector<uint32_t> unknown;
    for (uint32_t i = 0; i < tokens.name_count; i++) {
        uint32_t name = ix.find_name({tokens.names[i].text, tokens.names[i].len});
        names.push_back(name);
        name == NONE ? unknown.push_back(i) : void(used.insert(name));
    }
    uint32_t word = ix.head->names + ix.head->words;
    for (uint32_t i : unknown) {
        while (word > ix.head->names && names[i] == NONE) {
            word--;
            std::string_view text = ix.name(word);
            bool plain = std::any_of(text.begin(), text.end(), [](char c) { return c >= 'a' && c <= 'z'; });
            names[i] = plain && !used.count(word) ? word : uint32_t(NONE);
        }
    }
    names.push_back(NONE); // never empty
}

std::string TextNow::scope_of(uint32_t symbol) const {
    char text[4096];
    cbm_sym_scope(&symbols, int32_t(symbol), "::", text, sizeof(text));
    return text;
}

// The first one of a name and scope is the first one there, and so on; where the tokens are the
// same, their numbers say it better.
void TextNow::find_old_symbols() {
    const ni_file_t &f = ix.files[file];
    old_symbols.assign(symbols.count, NONE);
    std::map<std::pair<std::string, std::string>, std::vector<uint32_t>> by_name;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> by_token; // and name
    for (uint32_t s = f.first + f.count; s-- > f.first;) {
        const ni_decl_t &d = ix.decls[s];
        if (same) {
            by_token[{d.name_token, d.name}] = s;
        } else {
            by_name[{std::string(ix.name(d.name)), ix.scope_text(d.shown)}].push_back(s);
        }
    }
    for (uint32_t i = 0; i < symbols.count; i++) {
        const cbm_symbol_t &s = symbols.items[i];
        std::string_view name(s.name, s.name_len);
        if (same) {
            auto it = by_token.find({tokens.places[i].name, ix.find_name(name)});
            old_symbols[i] = it == by_token.end() ? uint32_t(NONE) : it->second;
            continue;
        }
        auto it = by_name.find({std::string(name), scope_of(i)});
        if (it != by_name.end() && !it->second.empty()) {
            old_symbols[i] = it->second.back();
            it->second.pop_back();
        }
    }
}

int32_t TextNow::around(uint32_t token) const {
    int32_t best = -1;
    for (uint32_t i = 0; i < symbols.count; i++) {
        const cbm_token_place_t &p = tokens.places[i];
        if (p.decl <= token && token < p.end && (best < 0 || p.decl >= tokens.places[best].decl)) {
            best = int32_t(i);
        }
    }
    return best;
}

cbm_ref_spot_t TextNow::spot(size_t offset, size_t size, std::deque<std::string> &texts) const {
    size_t indent, length, start = offset;
    const char *line = cbm_text_trimmed_line(text, len, offset, &indent, &length);
    while (start && text[start - 1] != '\n') {
        start--;
    }
    texts.emplace_back(line, length);
    cbm_ref_spot_t s = {};
    s.line = uint32_t(std::count(text, text + start, '\n')) + 1;
    s.column = cbm_text_units(text + start, offset - start) + 1;
    s.length = cbm_text_units(text + offset, size);
    s.text = texts.back().c_str();
    s.indent = uint32_t(indent);
    return s;
}

// ---- the word that was asked for ----

struct Word {
    size_t offset = 0, size = 0;
    std::string text;
    bool include = false; // the path of an #include
};

bool find_include(const char *line, size_t len, Word &word) {
    size_t i = 0;
    auto skip_blanks = [&] {
        while (i < len && (line[i] == ' ' || line[i] == '\t')) {
            i++;
        }
    };
    skip_blanks();
    if (i >= len || line[i++] != '#') {
        return false;
    }
    skip_blanks();
    static constexpr std::string_view directive = "include";
    if (std::string_view(line + i, len - i).substr(0, directive.size()) != directive) {
        return false;
    }
    i += directive.size();
    skip_blanks();
    if (i >= len || (line[i] != '"' && line[i] != '<')) {
        return false;
    }
    const char *end = static_cast<const char *>(memchr(line + i + 1, line[i] == '<' ? '>' : '"', len - i - 1));
    if (!end) {
        return false;
    }
    word.offset = i + 1;
    word.size = size_t(end - line) - i - 1;
    word.include = true;
    return true;
}

Word find_word(const TextNow &now, const cbm_ref_place_t &place) {
    Word word;
    size_t start = cbm_text_line(now.text, now.len, place.line);
    size_t len = cbm_text_line_length(now.text, now.len, start);
    const char *line = now.text + start;
    if (!place.column && place.name && *place.name) {
        size_t first = cbm_text_find(line, len, 0, place.name);
        for (size_t at = first; at < len; at = cbm_text_find(line, len, at + 1, place.name)) {
            uint32_t token = now.token_at(start + at);
            for (uint32_t i = 0; token != NONE && i < now.symbols.count; i++) {
                if (now.symbols.items[i].name_offset == start + at) {
                    first = at;
                    at = len;
                    break;
                }
            }
        }
        if (first < len) {
            word.offset = first;
            word.size = strlen(place.name);
        }
    } else if (place.column && !find_include(line, len, word)) {
        size_t at = cbm_text_bytes(line, len, place.column - 1), end;
        if ((at >= len || !cbm_text_is_word(line[at])) && at && cbm_text_is_word(line[at - 1])) {
            at--; // behind the name
        }
        for (end = at; end < len && cbm_text_is_word(line[end]); end++) {}
        while (at && end > at && cbm_text_is_word(line[at - 1])) {
            at--;
        }
        word.offset = at;
        word.size = end - at;
    }
    word.text.assign(line + word.offset, word.size);
    word.offset += start;
    return word;
}

} // namespace

// ---- the answer ----

struct MeaningMemory {
    std::deque<std::string> texts;
    std::deque<cbm_ref_symbol_t> symbols;
    std::vector<cbm_ref_declaration_t> declarations;
    std::vector<cbm_ref_spot_t> spots;
    std::vector<cbm_ref_symbol_t> types, bases;
    const char *keep(std::string text) {
        texts.push_back(std::move(text));
        return texts.back().c_str();
    }
};

void free_meaning(void *memory) {
    delete static_cast<MeaningMemory *>(memory);
}

// How it is asked about later; see cbm_ref_query_t.symbol.
std::vector<Target> Engine::targets_of(const cbm_ref_id_t &id) {
    classes_without = false;
    if (id.symbol != NONE && id.symbol < ix.head->symbols) {
        Target t = target_of(id.symbol);
        if (id.owner != NONE && resolver().real_class(id.owner) != id.owner) {
            t.as_class = id.owner;
        }
        return {t};
    }
    if (id.owner == NONE || id.owner >= ix.head->symbols || id.made == NONE) {
        return {};
    }
    std::string name = ix.full_name(id.owner) + "::" + std::string(ix.name(id.made));
    std::vector<Target> found = find(name.c_str(), {0, 0, NONE});
    for (Target &t : found) { // several classes can have the name
        if (std::find(t.symbols.begin(), t.symbols.end(), id.owner) != t.symbols.end() ||
            t.scope == ix.decls[id.owner].inner) {
            return {t};
        }
    }
    return found.empty() ? found : std::vector<Target>{found[0]};
}

// The declarations of the symbol that the user means; of functions those with the same parameters.
std::vector<uint32_t> Engine::declarations_of(uint32_t symbol) {
    Target t = target_of(symbol);
    std::vector<uint32_t> all;
    if (!is_function_kind(ix.decls[symbol].kind)) {
        std::copy_if(t.symbols.begin(), t.symbols.end(), std::back_inserter(all),
                     [&](uint32_t s) { return !(ix.decls[s].flags & CBM_SYMF_FORWARD); });
        return all.empty() ? t.symbols : all;
    }
    auto defines = [&](uint32_t s) { return (ix.decls[s].flags & CBM_SYMF_DEFINITION) != 0; };
    uint64_t key = parameter_key(symbol);
    std::vector<uint32_t> functions, others;
    std::copy_if(t.symbols.begin(), t.symbols.end(), std::back_inserter(functions),
                 [&](uint32_t s) { return is_function_kind(ix.decls[s].kind); });
    std::partition_copy(functions.begin(), functions.end(), std::back_inserter(all), std::back_inserter(others),
                        [&](uint32_t s) { return s == symbol || parameter_key(s) == key; });
    // A definition can write the parameters in another way: "TArray<int32>" and "FIds".
    for (bool wanted : {true, false}) {
        if (std::any_of(all.begin(), all.end(), [&](uint32_t s) { return defines(s) == wanted; })) {
            continue;
        }
        std::vector<uint32_t> fit;
        Function own = resolver().function(symbol);
        std::copy_if(others.begin(), others.end(), std::back_inserter(fit), [&](uint32_t s) {
            Function f = resolver().function(s);
            return defines(s) == wanted && f.known && own.known && f.max_args == own.max_args;
        });
        // Those that have a partner of their own belong to that.
        std::erase_if(fit, [&](uint32_t s) {
            uint64_t other = parameter_key(s);
            return std::any_of(others.begin(), others.end(),
                               [&](uint32_t o) { return defines(o) != wanted && parameter_key(o) == other; });
        });
        if (fit.size() == 1) {
            all.push_back(fit[0]);
        }
    }
    return all;
}

namespace {

class Finder {
  public:
    Finder(Engine &engine, uint32_t file, cbm_ref_meaning_t &out, MeaningMemory &memory)
        : engine(engine), ix(engine.ix), now(engine.ix, file), out(out), memory(memory) {}
    bool find(const cbm_ref_place_t &place, const char **why);

  private:
    Engine &engine;
    const RefIndex &ix;
    TextNow now;
    cbm_ref_meaning_t &out;
    MeaningMemory &memory;
    Word word;
    bool types = false; // asked for

    void unknown(const char *why) {
        out.means = CBM_MEANS_UNKNOWN;
        out.why = why;
    }
    const cbm_ref_symbol_t *symbol(uint32_t number);
    void find_file();
    bool find_declared(uint32_t token);
    void resolve_name(uint32_t token);
    void resolve_word(uint32_t token);
    Written written_around(uint32_t token, int32_t around) const;
    uint32_t scope_named(const std::string &scope);
    void take(const Use &use, uint32_t constructor);
    void take_symbol(uint32_t symbol, uint32_t owner);
    void take_local(Body &body, const std::vector<uint32_t> &at, const std::vector<uint32_t> &places);
    void add_classes(const Type &t, std::vector<uint32_t> &all) const;
    void list_classes(const std::vector<uint32_t> &all, std::vector<cbm_ref_symbol_t> &list);
    void add_types_of(uint32_t symbol);
    void list_declarations(const std::vector<uint32_t> &all);
};

const cbm_ref_symbol_t *Finder::symbol(uint32_t number) {
    const ni_decl_t &d = ix.decls[number];
    memory.symbols.push_back({memory.keep(std::string(ix.name(d.name))), memory.keep(ix.scope_text(d.shown)),
                              memory.keep(ix.path(d.file)), d.line, d.end_line, d.flags, d.kind});
    cbm_ref_symbol_t &s = memory.symbols.back();
    if (d.file == now.file) {
        auto it = std::find(now.old_symbols.begin(), now.old_symbols.end(), number);
        if (it != now.old_symbols.end()) {
            const cbm_symbol_t &here = now.symbols.items[it - now.old_symbols.begin()];
            s.line = here.line;
            s.end_line = here.end_line;
        }
    }
    return &s;
}

void Finder::find_file() {
    out.means = CBM_MEANS_FILE;
    std::string wanted = word.text;
    std::replace(wanted.begin(), wanted.end(), '\\', '/');
    for (const ni_link_t &link : ix.links_of(now.file)) {
        std::string name(ix.name(link.name));
        std::replace(name.begin(), name.end(), '\\', '/');
        if (link.file < ix.head->files && name == wanted) {
            out.file = memory.keep(ix.path(link.file));
            return;
        }
    }
    while (wanted.starts_with("../") || wanted.starts_with("./")) { // a new line in the text
        wanted.erase(0, wanted.find('/') + 1);
    }
    int nearest = -1;
    for (uint32_t f = 0; !wanted.empty() && f < ix.head->files; f++) {
        std::string_view path = ix.path(f);
        size_t start = path.size() - std::min(path.size(), wanted.size());
        if (path.size() < wanted.size() || (start && path[start - 1] != '/') ||
            _strnicmp(path.data() + start, wanted.data(), wanted.size()) != 0) {
            continue;
        }
        int common = common_folders(ix.path(f), ix.path(now.file));
        if (common > nearest) {
            nearest = common;
            out.file = ix.path(f);
        }
    }
    out.file = out.file ? memory.keep(out.file) : nullptr;
}

void Finder::list_declarations(const std::vector<uint32_t> &all) {
    enum { MOST = 100 };
    auto rank = [&](uint32_t s) {
        const ni_decl_t &d = ix.decls[s];
        bool foreign =
            (ix.files[d.file].flags & CBM_FILEF_THIRD_PARTY) && !(ix.files[now.file].flags & CBM_FILEF_THIRD_PARTY);
        return (foreign ? 4 : 0) + ((ix.file_marks[d.file] & FILE_ASIDE) ? 2 : 0) +
               ((ix.file_marks[d.file] & FILE_OTHER_PLATFORM) ? 1 : 0);
    };
    struct Row {
        uint32_t symbol;
        bool declares;
        int rank, distance;
        bool operator<(const Row &o) const {
            return std::tie(declares, rank, distance, symbol) < std::tie(o.declares, o.rank, o.distance, o.symbol);
        }
    };
    // "static int Count;" in a class defines it only if nothing else does.
    bool outside = std::any_of(all.begin(), all.end(), [&](uint32_t s) {
        return !is_function_kind(ix.decls[s].kind) && (ix.decls[s].marks & CBM_PLACE_QUALIFIED);
    });
    auto defines = [&](uint32_t s) {
        const ni_decl_t &d = ix.decls[s];
        return (d.flags & CBM_SYMF_DEFINITION) &&
               !(outside && (d.flags & CBM_SYMF_STATIC) && !(d.marks & CBM_PLACE_QUALIFIED));
    };
    std::vector<Row> rows;
    for (uint32_t s : all) {
        const ni_decl_t &d = ix.decls[s];
        rows.push_back({s, !defines(s), rank(s),
                        d.file == now.file ? -1000 : -common_folders(ix.path(d.file), ix.path(now.file))});
    }
    std::sort(rows.begin(), rows.end());
    rows.resize(std::min(rows.size(), size_t(MOST)));
    uint32_t here = NONE;
    for (uint32_t i = 0; i < now.symbols.count; i++) {
        size_t at = now.symbols.items[i].name_offset;
        bool there = at == word.offset || (at + 1 == word.offset && now.text[at] == '~');
        if (there && std::find(all.begin(), all.end(), now.old_symbols[i]) != all.end()) {
            here = now.old_symbols[i];
        }
    }
    for (const Row &row : rows) {
        memory.declarations.push_back({*symbol(row.symbol), !row.declares, row.symbol == here, row.rank});
    }
}

// "TArray<AActor *>": both.
void Finder::add_classes(const Type &t, std::vector<uint32_t> &all) const {
    enum { MOST = 6 };
    if (t.kind == T_CLASS && t.symbol != NONE && all.size() < MOST) {
        if (std::find(all.begin(), all.end(), t.symbol) == all.end()) {
            all.push_back(t.symbol);
        }
        for (int i = 0; i < t.arg_count; i++) {
            add_classes(t.args[i], all);
        }
    }
}

void Finder::list_classes(const std::vector<uint32_t> &all, std::vector<cbm_ref_symbol_t> &list) {
    for (uint32_t s : all) {
        std::vector<uint32_t> places = engine.declarations_of(s);
        bool there = places.empty() || std::find(places.begin(), places.end(), s) != places.end();
        list.push_back(*symbol(there ? s : places[0]));
    }
}

void Finder::add_types_of(uint32_t number) {
    Resolver &r = engine.resolver();
    const ni_decl_t &d = ix.decls[number];
    std::vector<uint32_t> all;
    if (ix.is_class(d)) {
        r.try_hard([&] {
            all.clear();
            for (const Type &base : r.bases(r.real_class(number))) {
                if (base.kind == T_CLASS && base.symbol != NONE) {
                    all.push_back(base.symbol);
                }
            }
        });
        list_classes(all, memory.bases);
    } else if (is_function_kind(d.kind) || d.kind == CBM_SYM_FIELD || d.kind == CBM_SYM_VARIABLE ||
               d.kind == CBM_SYM_PROPERTY) {
        add_classes(r.symbol_value(number), all);
        list_classes(all, memory.types);
    }
}

void Finder::take_symbol(uint32_t number, uint32_t owner) {
    out.means = CBM_MEANS_SYMBOL;
    out.id.symbol = number;
    out.id.owner = owner;
    list_declarations(engine.declarations_of(number));
    cbm_ref_symbol_t meant = memory.declarations.empty() ? *symbol(number) : memory.declarations[0].symbol;
    if (owner != NONE && engine.resolver().real_class(owner) != owner) { // FString::Len() of "class UE_STRING_CLASS"
        meant.scope = memory.keep(ix.full_name(owner));
    }
    memory.symbols.push_back(meant);
    out.symbol = &memory.symbols.back();
    if (types) {
        add_types_of(number);
    }
}

void Finder::take(const Use &use, uint32_t constructor) {
    Resolver &r = engine.resolver();
    out.likely = use.likely;
    if (use.symbol == NONE) {
        if (use.made == NONE || use.owner == NONE) {
            unknown(use.kind == USE_MACRO ? "the build defines this macro" : reason_names[WHY_NOT_FOUND]);
            return;
        }
        uint32_t meant = NONE;
        if (use.made == r.super_name()) {
            r.try_hard([&] {
                const std::vector<Type> &above = r.bases(use.owner);
                meant = above.empty() ? uint32_t(NONE) : above[0].symbol;
            });
        } else if (ix.name(use.made) == cbm_refs_names.this_class) {
            meant = use.owner;
        }
        if (meant != NONE) {
            take_symbol(meant, NONE);
            return;
        }
        // The class has it from a macro or the header tool: it is shown instead.
        out.means = CBM_MEANS_SYMBOL;
        out.id = {NONE, use.owner, use.made};
        list_declarations({use.owner});
        cbm_ref_symbol_t made = memory.declarations[0].symbol;
        made.name = memory.keep(std::string(ix.name(use.made)));
        made.scope = memory.keep(ix.full_name(use.owner));
        made.kind = use.kind == USE_CALL || use.kind == USE_FUNCTION ? CBM_SYM_METHOD : CBM_SYM_FIELD;
        made.flags = CBM_SYMF_VIA_MACRO;
        memory.symbols.push_back(made);
        out.symbol = &memory.symbols.back();
        return;
    }
    uint32_t meant = use.symbol;
    if (use.kind == USE_CONSTRUCT && is_function_kind(ix.decls[meant].kind)) { // the name of the class stands there
        const ni_decl_t &d = ix.decls[meant];
        uint32_t cls = use.owner != NONE ? use.owner : d.parent != NONE ? d.parent : r.class_of_scope(d.scope, d.file);
        if (cls != NONE) {
            constructor = meant;
            meant = cls;
        }
    }
    take_symbol(meant, meant == use.symbol ? use.owner : uint32_t(NONE));
    if (constructor != NONE) {
        std::vector<uint32_t> all = engine.declarations_of(constructor);
        auto it = std::find_if(all.begin(), all.end(),
                               [&](uint32_t s) { return (ix.decls[s].flags & CBM_SYMF_DEFINITION) != 0; });
        out.constructor = symbol(it == all.end() ? constructor : *it);
    }
}

// `at`: the token of the text for each one of the body.
void Finder::take_local(Body &body, const std::vector<uint32_t> &at, const std::vector<uint32_t> &places) {
    Resolver &r = engine.resolver();
    out.means = CBM_MEANS_LOCAL;
    for (uint32_t i : places) {
        size_t offset = now.tokens.positions[at[i]];
        memory.spots.push_back(now.spot(offset, word.size, memory.texts));
        memory.spots.back().written = r.is_local_changed(body, i);
    }
    if (types) {
        std::vector<uint32_t> all;
        add_classes(r.local_value(body, places[0]), all);
        list_classes(all, memory.types);
    }
}

// Is it declared here? The class rather than its constructor, and a definition rather than "class
// A;".
bool Finder::find_declared(uint32_t token) {
    int32_t best = -1;
    auto rank = [&](uint32_t i) {
        const cbm_symbol_t &s = now.symbols.items[i];
        return (now.old_symbols[i] != NONE) * 4 + !(s.flags & CBM_SYMF_FORWARD) * 2 + is_type_kind(s.kind);
    };
    for (uint32_t i = 0; i < now.symbols.count; i++) {
        const cbm_symbol_t &s = now.symbols.items[i];
        std::string_view name(s.name, s.name_len);
        bool destructor = s.name_offset + 1 == word.offset && Resolver::is_destructor(name);
        if ((s.name_offset == word.offset || destructor) && name.substr(destructor) == word.text &&
            (best < 0 || rank(i) > rank(uint32_t(best)))) {
            best = int32_t(i);
        }
    }
    if (best < 0) {
        return false;
    }
    if (uint32_t old = now.old_symbols[size_t(best)]; old != NONE) {
        take_symbol(old, NONE);
        return true;
    }
    const cbm_symbol_t &s = now.symbols.items[best]; // new in this text
    out.means = CBM_MEANS_SYMBOL;
    memory.symbols.push_back({memory.keep({s.name, s.name_len}), memory.keep(now.scope_of(uint32_t(best))),
                              memory.keep(ix.path(now.file)), s.line, s.end_line, s.flags, s.kind});
    out.symbol = &memory.symbols.back();
    memory.declarations.push_back({*out.symbol, (s.flags & CBM_SYMF_DEFINITION) != 0, true, 0});
    return true;
}

// The scope of the index with this name that the file can mean; 0 if there is none.
uint32_t Finder::scope_named(const std::string &scope) {
    const ni_file_t &f = ix.files[now.file];
    for (uint32_t s = f.first; s < f.first + f.count; s++) {
        if ((ix.decls[s].marks & CBM_PLACE_QUALIFIED) && ix.scope_text(ix.decls[s].shown) == scope) {
            return ix.decls[s].scope;
        }
    }
    size_t cut = scope.rfind("::");
    uint32_t name = ix.find_name(cut == scope.npos ? scope : scope.substr(cut + 2));
    uint32_t best = 0;
    int nearest = -1;
    for (uint32_t s : ix.symbols_named(name)) {
        const ni_decl_t &d = ix.decls[s];
        bool opens = is_class_kind(d.kind) || d.kind == CBM_SYM_NAMESPACE;
        if (!opens || (d.flags & CBM_SYMF_FORWARD) || !(ix.file_marks[d.file] & FILE_CPP) ||
            !("::" + ix.full_name(s)).ends_with("::" + scope)) {
            continue;
        }
        int common =
            common_folders(ix.path(d.file), ix.path(now.file)) + (engine.resolver().sees(now.file, d.file) ? 1000 : 0);
        if (common > nearest) {
            nearest = common;
            best = d.inner;
        }
    }
    return best;
}

Written Finder::written_around(uint32_t token, int32_t around) const {
    enum { REACH = 400 };
    Written w;
    w.text = now.view;
    const cbm_symbol_t *s = around < 0 ? nullptr : &now.symbols.items[around];
    bool holds_others = s && (is_type_kind(s->kind) || s->kind == CBM_SYM_NAMESPACE) && s->kind != CBM_SYM_ALIAS &&
                        s->kind != CBM_SYM_DELEGATE;
    w.old = around < 0 ? uint32_t(NONE) : now.old_symbols[size_t(around)];
    if (s && !holds_others) {
        const cbm_token_place_t &p = now.tokens.places[around];
        w.whole = true;
        w.kind = s->kind;
        w.first = p.decl;
        w.last = std::min(p.end + is_function_kind(s->kind), now.view.count);
        w.name = p.name;
        w.body = p.body;
        return w;
    }
    auto ends = [&](uint16_t t) { return t == ';' || t == '{' || t == '}' || t == TK_LINE_END; };
    w.first = token;
    w.last = token + 1;
    while (w.first > 0 && token - w.first < REACH && !ends(now.view.t[w.first - 1])) {
        w.first--;
    }
    while (w.last < now.view.count && w.last - token < REACH && !ends(now.view.t[w.last])) {
        w.last++;
    }
    return w;
}

void Finder::resolve_name(uint32_t token) {
    Resolver &r = engine.resolver();
    r.any_overload = false;
    Body body;
    std::vector<uint32_t> at; // tokens of the text
    uint32_t i = NONE;
    Use use;
    // The function is as it was: then ask as everybody else does.
    int32_t around = now.around(token);
    uint32_t then = now.same ? token : uint32_t(NONE);
    const Written w = written_around(token, around);
    if (then == NONE && w.whole && w.old != NONE) {
        const ni_decl_t &d = ix.decls[w.old];
        const cbm_token_place_t &p = now.tokens.places[around];
        then = now.equal(p.decl, p.end, d.decl_token, d.end_token) ? token - p.decl + d.decl_token : uint32_t(NONE);
    }
    if (then != NONE) {
        r.load(now.file, then, r.enclosing(now.file, then), body);
        use = r.resolve(body, then);
        i = body.index_of(then);
        for (uint32_t origin : body.origin) {
            at.push_back(origin + token - then);
        }
    } else {
        Written fresh = w;
        if (w.old == NONE && around >= 0) {
            const cbm_symbol_t &s = now.symbols.items[around];
            uint32_t parent = s.parent < 0 ? uint32_t(NONE) : now.old_symbols[size_t(s.parent)];
            if (s.qualifier_len) {
                fresh.scope = scope_named(now.scope_of(uint32_t(around)));
            } else if (parent != NONE) {
                fresh.scope = ix.decls[parent].inner;
                fresh.self = ix.is_class(ix.decls[parent]) ? parent : uint32_t(NONE);
            } else if (s.parent >= 0) {
                fresh.scope = scope_named(now.scope_of(uint32_t(around)));
            }
        }
        r.load(now.file, fresh, body, at);
        i = uint32_t(std::lower_bound(at.begin(), at.end(), token) - at.begin());
        i = i < at.size() && at[i] == token ? i : uint32_t(NONE);
        use = i == NONE ? r.resolve_macro(now.file, now.view.name(token)) : r.resolve_at(body, i); // "#if NAME"
    }
    if (use.kind == USE_NONE) {
        std::vector<uint32_t> places = i == NONE ? std::vector<uint32_t>() : r.local_places(body, i);
        if (!places.empty()) {
            take_local(body, at, places);
        } else {
            unknown(use.in_text      ? "a macro makes a string of it"
                    : use.annotation ? "a word for the header tool or an attribute"
                                     : "a local name, or a template parameter");
        }
        return;
    }
    if (use.kind == USE_UNKNOWN) {
        unknown(reason_names[use.why]);
        return;
    }
    uint32_t constructor = NONE;
    if (use.kind == USE_TYPE && then != NONE) {
        Use object = r.resolve_object(body, then);
        bool declared = object.kind == USE_CONSTRUCT && object.symbol != NONE;
        constructor = declared && is_function_kind(ix.decls[object.symbol].kind) ? object.symbol : uint32_t(NONE);
    }
    take(use, constructor);
}

// A word of the language, or FORCEINLINE and its sisters.
void Finder::resolve_word(uint32_t token) {
    out.means = CBM_MEANS_NOTHING;
    if (now.view.t[token] == K_FORCEINLINE) { // others are words of the language, whatever some header makes of them
        Use use = engine.resolver().resolve_macro(now.file, ix.find_name(word.text));
        if (use.kind == USE_MACRO && use.symbol != NONE) {
            take(use, NONE);
        }
    }
}

bool Finder::find(const cbm_ref_place_t &place, const char **why) {
    if (!now.load(place, why)) {
        return false;
    }
    word = find_word(now, place);
    types = place.types;
    out.word = memory.keep(word.text);
    out.id = {NONE, NONE, NONE};
    bool number = !word.size || (word.text[0] >= '0' && word.text[0] <= '9');
    if (word.include) {
        find_file();
    } else if (!number) {
        uint32_t token = now.token_at(word.offset);
        if (token == NONE) {
            unknown("it stands in a comment, a text, or a branch of the preprocessor that is "
                    "switched off");
        } else if (find_declared(token)) {
        } else if (!now.view.is_name(token)) {
            resolve_word(token);
        } else {
            resolve_name(token);
        }
    }
    if (word.size) {
        out.spot = now.spot(word.offset, word.size, memory.texts);
    }
    if (out.means == CBM_MEANS_UNKNOWN) { // new in this text?
        for (uint32_t i = 0; i < now.symbols.count; i++) {
            const cbm_symbol_t &s = now.symbols.items[i];
            if (now.old_symbols[i] == NONE && std::string_view(s.name, s.name_len) == word.text) {
                memory.symbols.push_back({memory.keep(word.text), memory.keep(now.scope_of(i)),
                                          memory.keep(ix.path(now.file)), s.line, s.end_line, s.flags, s.kind});
                memory.declarations.push_back({memory.symbols.back(), (s.flags & CBM_SYMF_DEFINITION) != 0, false, 0});
                out.symbol = out.symbol ? out.symbol : &memory.symbols.back();
                out.means = CBM_MEANS_SYMBOL;
                out.likely = true;
                out.why = nullptr;
            }
        }
    }
    out.declarations = memory.declarations.data();
    out.declaration_count = int(memory.declarations.size());
    out.spots = memory.spots.data();
    out.spot_count = int(memory.spots.size());
    out.types = memory.types.data();
    out.type_count = int(memory.types.size());
    out.bases = memory.bases.data();
    out.base_count = int(memory.bases.size());
    return true;
}

} // namespace

bool find_meaning(Engine &engine, const cbm_ref_place_t &place, cbm_ref_meaning_t &out, const char **why) {
    auto memory = std::make_unique<MeaningMemory>();
    std::string path = place.path ? place.path : "";
    std::replace(path.begin(), path.end(), '\\', '/');
    std::string root = engine.ix.index->root;
    if (path.size() > root.size() && !_strnicmp(path.c_str(), root.c_str(), root.size()) && path[root.size()] == '/') {
        path.erase(0, root.size() + 1);
    }
    uint32_t file = engine.ix.find_file(path.c_str());
    if (file == NONE || !(engine.ix.file_marks[file] & FILE_CPP)) {
        *why = file == NONE ? "the file is not in the index" : "this file is no C or C++";
        return false;
    }
    engine.begin_question();
    Finder finder(engine, file, out, *memory);
    if (!finder.find(place, why)) {
        return false;
    }
    out.memory = memory.release();
    return true;
}

} // namespace refs

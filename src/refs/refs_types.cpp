// Syntax of names and types, lookup of names, types of declarations.
#include "refs/refs_shared.h"

#include "refs/refs_data.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <tuple>

namespace refs {

const char *const reason_names[WHY_COUNT] = {"",
                                             "depends on a template parameter",
                                             "type outside of the index",
                                             "object not found",
                                             "class has no such member",
                                             "result type unknown",
                                             "expression not understood",
                                             "several candidates",
                                             "nothing of this name is visible",
                                             "too much work",
                                             "unbalanced preprocessor branch",
                                             "source has changed"};

// ---- memory for types ----

void *Resolver::Memory::take(size_t bytes) {
    enum : size_t { CHUNK = 1u << 18 };
    bytes = (bytes + 7) & ~size_t(7);
    if (chunks.empty() || used + bytes > CHUNK) {
        chunk += !chunks.empty();
        if (chunk >= chunks.size()) {
            chunks.push_back(std::make_unique<char[]>(CHUNK));
            chunk = chunks.size() - 1;
        }
        used = 0;
    }
    void *p = chunks[chunk].get() + used;
    used += bytes;
    return p;
}

// ---- facts ----

bool Resolver::begin_fact(FactKind kind, uint32_t symbol) {
    for (uint32_t i = 0; i < pending.size(); i++) {
        if (pending[i].symbol == symbol && pending[i].kind == kind) {
            lowest = std::min(lowest, i);
            return false;
        }
    }
    if (pending.size() == MOST_PENDING || total > MOST_TOTAL) {
        blocked = blocked.symbol == NONE ? Blocked{kind, symbol} : blocked;
        hit_limit();
        return false;
    }
    pending.push_back({kind, symbol, work, lowest, depth, limited});
    limited = false;
    work = 0;
    depth = 0;
    lowest = NONE;
    return true;
}

bool Resolver::end_fact() {
    uint32_t own = uint32_t(pending.size() - 1);
    const Pending &p = pending.back();
    bool sound = lowest == NONE && !limited; // a circle looks different from each of its members: not even kept there
    lowest = std::min(p.lowest, lowest >= own ? uint32_t(NONE) : lowest);
    limited |= p.limited;
    work = p.work;
    depth = p.depth;
    pending.pop_back();
    learnt += sound;
    return sound;
}

// The fact that was in the way of the last try, and those that are in the way of this one: each with a fresh limit.
void Resolver::unblock() {
    for (int i = 0; i < MOST_TRIES && spent < MOST_SPENT && blocked.symbol != NONE; i++) {
        Blocked b = blocked;
        blocked = Blocked();
        start_place();
        std::vector<Type> own;
        switch (b.kind) {
        case FACT_ALIAS:
            alias_target(b.symbol, nullptr, nullptr, 0);
            break;
        case FACT_VALUE:
            is_function_kind(ix.decls[b.symbol].kind) ? result_type(b.symbol, nullptr) : value_type(b.symbol, nullptr);
            break;
        case FACT_BASES:
            bases(b.symbol);
            break;
        case FACT_MADE:
            made_member(b.symbol, NONE);
            break;
        case FACT_PARAMETERS:
            parameters(b.symbol, Type(), own);
            break;
        case FACT_SPECIAL:
            special_arguments(b.symbol, own);
            break;
        case FACT_LAYOUT:
            layout(b.symbol);
            break;
        }
        if (blocked.kind == b.kind && blocked.symbol == b.symbol) { // too much by itself
            break;
        }
    }
    blocked = Blocked();
}

bool Resolver::is_stranger(uint32_t file) {
    if (!(ix.files[file].flags & CBM_FILEF_THIRD_PARTY)) {
        return false;
    }
    std::atomic<int8_t> &known = shared.strangers[file];
    if (!known) {
        const std::vector<uint32_t> &all = included(file);
        // Ours all lead to the core. Others may only have the name of a header of theirs, "util.h".
        bool alone = std::none_of(all.begin(), all.end(), [&](uint32_t f) { return is_core(ix.path(f)); });
        known = alone ? 1 : 2;
    }
    return known == 1;
}

Type Resolver::lasting(const Type &t, int level) {
    enum { DEEPEST = 6 };
    Type copy = t;
    copy.args = copy.outer = nullptr;
    copy.arg_count = 0;
    if (level > DEEPEST) {
        return copy;
    }
    uint32_t count = t.kind == T_FUNCTION || t.kind == T_LAMBDA ? t.args != nullptr : t.arg_count;
    if (count) {
        Type *args = (Type *)permanent.take(count * sizeof(Type));
        for (uint32_t i = 0; i < count; i++) {
            args[i] = lasting(t.args[i], level + 1);
        }
        copy.args = args;
        copy.arg_count = t.arg_count;
    }
    if (t.outer) {
        copy.outer = new (permanent.take(sizeof(Type))) Type(lasting(*t.outer, level + 1));
    }
    return copy;
}

const Type *Resolver::keep(const Type &t) {
    return new (allocate(sizeof(Type))) Type(t);
}

const Env *Resolver::bind(uint32_t name, const Type &t, const Env *next) {
    return new (allocate(sizeof(Env))) Env{name, t, next};
}

View Resolver::file_view(uint32_t file) const {
    const ni_file_t &f = ix.files[file];
    return {ix.tokens + f.tokens, f.token_count, ix.local_names + f.names, nullptr};
}

Range Resolver::group(uint32_t scope, uint32_t name) {
    uint64_t key = uint64_t(scope) << 32 | name;
    Cached &c = cache[(key * 0x9E3779B97F4A7C15ull) >> 48];
    if (c.key != key) {
        c = {key, ix.symbols_in(scope, name)};
    }
    return c.group;
}

// ---- syntax ----

uint32_t Resolver::skip_group(const View &v, uint32_t i) const {
    if (v.match) {
        return v.match[i] == NONE ? v.count : v.match[i];
    }
    enum { REACH = 100000 };
    uint16_t open = v.t[i], close = open == '(' ? ')' : open == '[' ? ']' : '}';
    uint32_t level = 0;
    for (uint32_t end = std::min(v.count, i + REACH); i < end; i++) {
        level += v.t[i] == open;
        if (v.t[i] == close && --level == 0) {
            return i;
        }
    }
    return v.count;
}

uint32_t Resolver::skip_angles(const View &v, uint32_t i, bool header) const {
    enum { LONGEST = 600 };
    uint32_t level = 0;
    for (uint32_t end = std::min(v.count, i + LONGEST); i < end; i++) {
        uint16_t t = v.t[i];
        if (t == '<') {
            level++;
        } else if (t == '>') {
            if (--level == 0) {
                return i + 1;
            }
        } else if (t == '(' || t == '[' || t == '{') {
            i = skip_group(v, i);
        } else if (t == ';' || t == ')' || t == ']' || t == '}' || t == '?' || t == TK_ASSIGN_OP || t == K_RETURN ||
                   (!header && (t == TK_AND || t == TK_OR || t == '=' || t == TK_STRING))) {
            if (t == TK_AND && (v.at(i + 1) == '>' || v.at(i + 1) == ',')) {
                continue; // TFoo<T&&>
            }
            return 0;
        }
    }
    return 0;
}

uint32_t Resolver::angles_start(const View &v, uint32_t i) const {
    enum { LONGEST = 600 };
    uint32_t level = 0;
    for (uint32_t stop = i > LONGEST ? i - LONGEST : 0; i > stop; i--) {
        uint16_t t = v.t[i];
        if (t == '>') {
            level++;
        } else if (t == '<') {
            if (--level == 0) {
                return i;
            }
        } else if (t == ')' || t == ']' || t == '}') {
            uint32_t open = v.match ? v.match[i] : NONE;
            if (open == NONE || !open) {
                return 0;
            }
            i = open;
        } else if (t == ';' || t == '(' || t == '{' || t == '[' || t == TK_OR || t == '?') {
            return 0;
        }
    }
    return 0;
}

// "[::] A [<...>] :: B [<...>]". In expressions '<' may also mean "less than".
bool Resolver::parse_path(const View &v, uint32_t i, bool expression, Path &path) const {
    path.count = 0;
    path.global = v.at(i) == TK_SCOPE;
    i += path.global;
    for (;;) {
        i += v.at(i) == K_TEMPLATE;
        if (!v.is_name(i) || path.count == 12) {
            break;
        }
        Path::Part &part = path.parts[path.count++];
        part = {i++, 0, 0};
        if (v.at(i) == '<') {
            uint32_t behind = skip_angles(v, i);
            uint16_t next = v.at(behind);
            bool plausible = behind && (!expression || next == '(' || next == TK_SCOPE || next == '{' || next == ')' ||
                                        next == ',' || next == ';' || next == '>' || next == '*' || next == '&' ||
                                        next == TK_AND || next == TK_END || next >= CBM_FIRST_NAME || next == ']' ||
                                        next == '}' || next == K_CONST || next == TK_ELLIPSIS || next == ':');
            if (plausible) {
                part.args = i + 1;
                part.args_end = behind - 1;
                i = behind;
            }
        }
        if (v.at(i) != TK_SCOPE || !(v.is_name(i + 1) || v.at(i + 1) == K_TEMPLATE)) {
            break;
        }
        i++;
    }
    path.next = i;
    return path.count != 0;
}

uint32_t Resolver::count_arguments(const View &v, uint32_t open) const {
    uint32_t close = skip_group(v, open);
    if (close == open + 1) {
        return 0;
    }
    uint32_t count = 1;
    for (uint32_t i = open + 1; i < close; i++) {
        uint16_t t = v.t[i];
        if (t == ',') {
            count++;
        } else if (t == '(' || t == '[' || t == '{') {
            i = skip_group(v, i);
        } else if (t == '<' &&
                   (v.t[i - 1] >= CBM_FIRST_NAME || (v.t[i - 1] >= K_DYNAMIC_CAST && v.t[i - 1] <= K_CONST_CAST))) {
            uint32_t behind = skip_angles(v, i);
            uint16_t next = v.at(behind);
            if (behind && behind <= close + 1 &&
                (next == '(' || next == TK_SCOPE || next == '{' || next == ')' || next == ',' || next == '*' ||
                 next == '&')) {
                i = behind - 1;
            }
        }
    }
    return count;
}

std::vector<Resolver::Parameter> Resolver::template_parameters(uint32_t symbol) const {
    std::vector<Parameter> out;
    const ni_decl_t &s = ix.decls[symbol];
    View v = file_view(s.file);
    uint32_t i = s.decl_token;
    while (v.at(i) == '<' || (v.at(i) == K_TEMPLATE && v.at(i + 1) == '<')) {
        i += v.at(i) == K_TEMPLATE;
        uint32_t behind = skip_angles(v, i, true);
        if (!behind) {
            break;
        }
        uint32_t start = i + 1;
        while (start < behind - 1) {
            uint32_t end = start, value = 0, last_name = NONE;
            for (; end < behind - 1 && v.t[end] != ','; end++) {
                uint16_t t = v.t[end];
                if (t == '(' || t == '[' || t == '{') {
                    end = skip_group(v, end);
                } else if (t == '<') {
                    uint32_t inner = skip_angles(v, end, true);
                    end = inner ? inner - 1 : end;
                } else if (t == '=' && !value) {
                    value = end + 1;
                } else if (t >= CBM_FIRST_NAME && !value && v.at(end + 1) != '(') { // T UE_REQUIRES(...)
                    last_name = v.name(end);
                }
            }
            uint16_t key = v.t[start];
            out.push_back({last_name, value, end,
                           key == K_TYPENAME || key == K_CLASS || key == K_TEMPLATE ||
                               (key >= CBM_FIRST_NAME && end > start + 1)});
            start = end + 1;
        }
        i = behind;
    }
    return out;
}

// ---- lookup ----

bool Resolver::wanted(uint32_t symbol, uint32_t want, uint32_t file) const {
    const ni_decl_t &s = ix.decls[symbol];
    bool kind = ((want & WANT_TYPE) && (is_type_kind(s.kind) || ix.is_test_class(s))) ||
                (is_value_kind(s.kind) && (want & WANT_VALUE)) ||
                (is_function_kind(s.kind) && (want & WANT_FUNCTION)) ||
                (s.kind == CBM_SYM_NAMESPACE && (want & WANT_NAMESPACE));
    if (!kind || (s.flags & CBM_SYMF_MIRROR) ||
        ((ix.file_marks[s.file] & FILE_DIALECT) && file != NONE && !(ix.file_marks[file] & FILE_DIALECT))) {
        return false;
    }
    // What another .cpp file declares cannot be seen. A member of a class can, and then the class itself was visible.
    return s.file == file || file == NONE || (ix.file_marks[s.file] & FILE_HEADER) ||
           (s.parent != NONE && ix.is_class(ix.decls[s.parent])) || (s.marks & CBM_PLACE_QUALIFIED);
}

bool Resolver::any_wanted(Range g, uint32_t want, uint32_t file) {
    enum { FEW = 16 };
    auto look = [&] { return std::any_of(g.begin(), g.end(), [&](uint32_t s) { return wanted(s, want, file); }); };
    if (g.size() <= FEW) {
        return look();
    }
    uint32_t key = want | 0x40000000u; // a namespace is opened in thousands of files
    CachedChoice &c = choice(g, file, key ^ uint32_t(g.size()) << 5);
    if (c.first != g.first || c.file != file || c.want != (key ^ uint32_t(g.size()) << 5)) {
        c = {g.first, file, key ^ uint32_t(g.size()) << 5, look(), false};
    }
    return c.symbol != 0;
}

int common_folders(const char *a, const char *b) {
    int count = 0;
    for (; *a && *a == *b; a++, b++) {
        count += *a == '/';
    }
    return count;
}

// "UCLASS(Within = APlayerController)" makes GetOuterAPlayerController(). The class, NONE for other names.
uint32_t Resolver::outer_class(uint32_t name) const {
    std::string_view text = name == NONE ? std::string_view() : ix.name(name), start = cbm_refs_names.outer_start;
    if (!text.starts_with(start)) {
        return NONE;
    }
    for (uint32_t s : ix.symbols_named(ix.find_name(text.substr(start.size())))) {
        const ni_decl_t &d = ix.decls[s];
        if (is_class_kind(d.kind) && d.body_token != NONE && d.parent == NONE) {
            return s;
        }
    }
    return NONE;
}

bool Resolver::is_generated(uint32_t name) const {
    return name != NONE && (name == n_static_class || name == n_static_struct ||
                            ix.name(name).starts_with(cbm_refs_names.generated_start) || outer_class(name) != NONE);
}

// "#include <regex.h>" in third-party code is the header of the system, not our Regex.h, though the index has only
// that.
static bool is_accident(const RefIndex &ix, uint32_t file, const ni_link_t &link) {
    auto foreign = [&](uint32_t f) { return (ix.files[f].flags & CBM_FILEF_THIRD_PARTY) != 0; };
    std::string_view written = ix.name(link.name), path = ix.path(link.file);
    written = written.substr(written.find_last_of("/\\") + 1);
    return foreign(file) && !foreign(link.file) && path.substr(path.rfind('/') + 1) != written;
}

const std::vector<uint32_t> &Resolver::includes_of(uint32_t file) {
    if (const std::vector<uint32_t> *known = shared.includes.find(file)) {
        return *known;
    }
    std::vector<uint32_t> out, lines;
    Links links = ix.links_of(file);
    if (links.first != links.last) {
        View v = file_view(file);
        find_tokens(v.t, v.count, TK_INCLUDE, TK_INCLUDE, lines);
        const ni_link_t *link = links.first;
        for (uint32_t i : lines) {
            for (const ni_link_t *l = link; l < links.last; l++) { // they have the same order
                if (l->name == v.name(i + 1)) {
                    link = l + 1;
                    if (l->file != NONE && !is_inactive(file, i) && !is_accident(ix, file, *l) &&
                        !shared.is_guess(file, *l)) {
                        out.push_back(l->file);
                    } else if (l->file == NONE && shared.is_generated(l->name)) {
                        out.insert(out.end(), shared.generated_includes.begin(), shared.generated_includes.end());
                    }
                    break;
                }
            }
        }
    }
    return *shared.includes.store(file, std::move(out));
}

const std::vector<uint32_t> &Resolver::included(uint32_t file) {
    enum : uint32_t { KEPT = 512 };
    if (closures.empty()) {
        closures.resize(KEPT);
    }
    Closure &c = closures[(file * 0x9E3779B1u) >> 23];
    if (c.file == file) {
        return c.files;
    }
    c.file = file;
    c.files.clear();
    seen_stamp.resize(ix.head->files);
    seen_now++;
    auto add = [&](uint32_t other) {
        if (seen_stamp[other] != seen_now) {
            seen_stamp[other] = seen_now;
            c.files.push_back(other);
        }
    };
    add(file);
    for (const ni_forced_t *h = ix.forced_in(file); h->file != NONE; h++) {
        if (!h->likely) {
            add(h->file); // only here: who includes this file does not get the header with it
        }
    }
    for (size_t i = 0; i < c.files.size(); i++) {
        for (uint32_t other : includes_of(c.files[i])) {
            add(other);
        }
    }
    std::sort(c.files.begin(), c.files.end());
    return c.files;
}

// Who gets to know what the file declares, through #includes in any branch. The index takes the nearest file for the
// name in an #include, but that may mean another one of this name, too: near `file` that counts.
const Reach &Resolver::reach_of(uint32_t file) {
    enum : size_t { FEW = 2000, NAMED = 16 };
    if (const Reach *known = shared.reaches.find(file)) {
        return *known;
    }
    // It can take milliseconds, and all threads ask for the same ones first.
    std::lock_guard<std::mutex> only_one(shared.reach_locks[file % std::size(shared.reach_locks)]);
    if (const Reach *known = shared.reaches.find(file)) {
        return *known;
    }
    std::vector<uint32_t> out = {file};
    seen_stamp.resize(ix.head->files);
    seen_now++;
    seen_stamp[file] = seen_now;
    auto add = [&](uint32_t from, uint32_t to) {
        if (seen_stamp[from] != seen_now && !(shared.is_foreign(from) && !shared.is_foreign(to))) {
            seen_stamp[from] = seen_now;
            out.push_back(from);
        }
    };
    std::string_view own = ix.path(file);
    for (const auto &[folder, files] : shared.outside) {
        bool inside = own.find(folder) != own.npos;
        for (size_t i = 0; inside && i < files.size(); i++) {
            add(files[i], file);
        }
    }
    for (size_t i = 0; i < out.size(); i++) {
        for (uint32_t from : shared.included_by(out[i])) {
            add(from, out[i]);
        }
        if (i >= NAMED) { // there can be very many
            continue;
        }
        std::string_view path = ix.path(out[i]);
        for (size_t cut = path.rfind('/'); cut && cut != path.npos; cut = path.rfind('/', cut - 1)) {
            uint32_t name = ix.find_name(path.substr(cut + 1));
            for (uint32_t from : ix.files_with(name)) {
                Links links = shared.is_foreign(from) ? Links() : ix.links_of(from);
                bool library = std::any_of(links.begin(), links.end(), [&](const ni_link_t &l) {
                    return l.name == name && l.file != NONE && shared.is_foreign(l.file);
                });
                if (shared.is_foreign(from) == shared.is_foreign(out[i]) || library) {
                    add(from, out[i]);
                }
            }
        }
    }
    for (size_t i = 0, all = shared.forced.empty() ? 0 : out.size(); i < all; i++) {
        if (auto files = shared.forced.find(out[i]); files != shared.forced.end()) {
            for (uint32_t from : files->second) {
                add(from, out[i]);
            }
        }
    }
    Reach r;
    r.count = uint32_t(out.size());
    if (out.size() < FEW) {
        std::sort(out.begin(), out.end());
        r.few = std::move(out);
    } else {
        r.all.resize(ix.head->files);
        for (uint32_t f : out) {
            r.all[f] = true;
        }
    }
    return *shared.reaches.store(file, std::move(r));
}

// "Foo.inl" and old headers need what stands in front of them where they are included.
bool Resolver::is_around(uint32_t file, uint32_t other) {
    enum { LONGEST = 4 };
    const Reach &r = reach_of(other);
    if (r.has(file)) {
        return true;
    }
    Range above = shared.included_by(file);
    for (int i = 0; i < LONGEST && above.size() == 1; i++) {
        if (r.has(*above.begin())) {
            return true;
        }
        above = shared.included_by(*above.begin());
    }
    return !above.empty() && std::all_of(above.begin(), above.end(), [&](uint32_t f) { return r.has(f); });
}

// "void f(class FName *);" declares it, though the index has no symbol for that.
bool Resolver::mentions_type(uint32_t name, uint32_t file) const {
    const ni_file_t &f = ix.files[file];
    const uint32_t *names = ix.local_names + f.names;
    uint32_t local = uint32_t(std::find(names, names + f.name_count, name) - names);
    if (local == f.name_count) {
        return false;
    }
    const uint16_t *t = ix.tokens + f.tokens;
    std::vector<uint32_t> places;
    find_tokens(t, f.token_count, uint16_t(CBM_FIRST_NAME + local), uint16_t(CBM_FIRST_NAME + local), places);
    return std::any_of(places.begin(), places.end(),
                       [&](uint32_t i) { return i && t[i - 1] >= K_CLASS && t[i - 1] <= K_ENUM; });
}

// How well the file knows one of the group.
Resolver::Sight Resolver::visibility(Range g, uint32_t want, uint32_t file) {
    uint32_t key = want | 0x80000000u;
    CachedChoice &c = choice(g, file, key);
    if (c.first != g.first || c.file != file || c.want != key) {
        Sight best = NOT_THERE;
        uint32_t type = NONE, last = NONE;
        auto each = [&](auto look) {
            last = NONE;
            for (const uint32_t *s = g.begin(); s < g.end() && best != VISIBLE; s++) {
                uint32_t there = ix.decls[*s].file;
                if (there != last && wanted(*s, want, file)) {
                    last = there;
                    type = is_type_kind(ix.decls[*s].kind) ? *s : type;
                    look(there);
                }
            }
        };
        each([&](uint32_t there) {
            bool other = (ix.file_marks[there] & FILE_OTHER_PLATFORM) && there != file;
            best = !knows(file, there) ? std::max(best, HIDDEN) : other ? AROUND : VISIBLE;
        });
        if (best == HIDDEN && type != NONE && mentions_type(ix.decls[type].name, file)) {
            best = VISIBLE;
        }
        if (best == HIDDEN) {
            each([&](uint32_t there) { best = best == AROUND || is_around(file, there) ? AROUND : HIDDEN; });
        }
        c = {g.first, file, key, uint32_t(best), false};
    }
    return Sight(c.symbol);
}

uint32_t Resolver::choose(Range g, uint32_t want, uint32_t file, bool *ambiguous, bool *guess) {
    CachedChoice own, &c = g.size() < 2 ? own : choice(g, file, want);
    if (g.size() < 2 || c.first != g.first || c.file != file || c.want != (want | uint32_t(g.size()) << 4)) {
        bool several = false, unsure = false;
        uint32_t symbol = choose_uncached(g, want, file, several, unsure);
        c = {g.first, file, want | uint32_t(g.size()) << 4, symbol, several, unsure};
    }
    if (ambiguous) {
        *ambiguous = c.ambiguous;
    }
    if (guess) {
        *guess = c.guess;
    }
    return c.symbol;
}

bool Resolver::is_self_alias(uint32_t symbol) const {
    const ni_decl_t &s = ix.decls[symbol];
    if (s.kind != CBM_SYM_ALIAS || s.name_token < 2) {
        return false;
    }
    View v = file_view(s.file);
    return v.name(s.name_token - 1) == s.name && v.t[s.name_token - 2] != TK_SCOPE;
}

// The file has only "class FName;", or a specialization, and no #include of its own leads to `best`. If all files that
// include it see one definition, or half of them and the others none, that is the one. Else it is a guess: the
// definition that more of these files see, then the nearest one, as in two copies of a project. But one that hardly
// anybody sees is no rival for a famous class.
uint32_t Resolver::choose_unseen(Range g, uint32_t want, uint32_t file, uint32_t best, bool &guess) {
    std::vector<uint32_t> all, around;
    uint32_t special = NONE;
    auto counts = [&](uint32_t s) {
        const ni_decl_t &d = ix.decls[s];
        return !(ix.file_marks[d.file] & FILE_OTHER_PLATFORM) && !is_inactive(d.file, d.decl_token);
    };
    for (uint32_t s : g) {
        const ni_decl_t &d = ix.decls[s];
        if ((d.flags & CBM_SYMF_FORWARD) || !is_type_kind(d.kind) || !wanted(s, want, file) || is_self_alias(s)) {
            continue;
        }
        if (is_class_kind(d.kind) && is_specialization(s)) {
            special = special == NONE && knows(file, d.file) ? s : special;
        } else if (s == best || (counts(s) && std::none_of(all.begin(), all.end(), [&](uint32_t other) {
                                     return ix.decls[other].file == d.file;
                                 }))) {
            all.push_back(s);
        }
    }
    if (all.empty()) {
        return best;
    }
    auto is_switched_off = [&](uint32_t s) { return reach_of(ix.decls[s].file).has(file); };
    // An #include in a branch that does not count is no proof. To look at each of a thousand files takes too long.
    enum { SOME = 8 };
    Range above = shared.included_by(file);
    above.last = above.first + std::min<size_t>(above.size(), SOME);
    auto is_seen_around = [&](uint32_t s) {
        uint32_t there = ix.decls[s].file;
        const Reach &reach = reach_of(there);
        return !reach.has(file) && is_around(file, there) && std::all_of(above.begin(), above.end(), [&](uint32_t f) {
            return sees(f, there) || (above.size() == 1 && !reach.has(f)); // a file further up the chain has it
        });
    };
    std::copy_if(all.begin(), all.end(), std::back_inserter(around), is_seen_around);
    if (around.size() == 1) {
        return around[0];
    }
    if (around.empty() && special != NONE) { // of a class of the standard library, whose header is not in the index
        guess = true;
        return special;
    }
    const std::vector<uint32_t> &some = around.empty() ? all : around;
    bool own_library = shared.is_foreign(file);
    enum { FAR_MORE = 8 };
    uint32_t most = 0;
    for (uint32_t s : some) {
        most = std::max(most, reach_of(ix.decls[s].file).count);
    }
    auto votes_for = [&](uint32_t s) {
        return std::count_if(above.begin(), above.end(), [&](uint32_t f) { return sees(f, ix.decls[s].file); });
    };
    auto rank = [&](uint32_t s) {
        uint32_t there = ix.decls[s].file, count = reach_of(there).count;
        bool foreign = shared.is_foreign(there) && !own_library;
        bool aside = (ix.file_marks[there] & FILE_ASIDE) && !(ix.file_marks[file] & FILE_ASIDE);
        return std::tuple(!foreign, !aside, own_library && is_switched_off(s), votes_for(s), count >= most / FAR_MORE,
                          common_folders(ix.path(there), ix.path(file)), count);
    };
    uint32_t found = some[0];
    for (uint32_t s : some) {
        found = rank(s) > rank(found) ? s : found;
    }
    bool only_one = size_t(votes_for(found)) * 2 >= above.size() && !above.empty() &&
                    std::all_of(some.begin(), some.end(), [&](uint32_t s) { return s == found || !votes_for(s); });
    enum { ONE_LIBRARY = 5 };
    uint32_t there = ix.decls[found].file;
    guess = (some.size() > 1 && !only_one) ||
            (shared.is_foreign(there) && common_folders(ix.path(there), ix.path(file)) < ONE_LIBRARY);
    return found;
}

// The same class as the file `file` knows it: who writes "FName *Field;" often sees only "class FName;".
Type Resolver::known_here(Type t, uint32_t file) {
    if (t.kind != T_CLASS || file == NONE || !(t.guessed || (ix.decls[t.symbol].flags & CBM_SYMF_FORWARD))) {
        return t;
    }
    const ni_decl_t &d = ix.decls[t.symbol];
    bool guess = false;
    uint32_t better = choose(group(d.scope, d.name), WANT_TYPE, file, nullptr, &guess);
    if (better != NONE && !(ix.decls[better].flags & CBM_SYMF_FORWARD)) {
        bool special = t.arg_count && is_class_kind(ix.decls[better].kind) && !is_specialization(better);
        t.symbol = special ? specialization(better, t.args, t.arg_count) : better;
        t.guessed = guess;
    }
    return t;
}

// The best one of a group: the definition that is nearest to the file.
uint32_t Resolver::choose_uncached(Range g, uint32_t want, uint32_t file, bool &ambiguous, bool &guess) {
    uint32_t best = NONE;
    int best_score = -100000;
    bool tie = false;
    bool distant = g.size() > 1 && file != NONE && visibility(g, want, file) == AROUND;
    for (uint32_t s : g) {
        const ni_decl_t &sym = ix.decls[s];
        if (!wanted(s, want, file)) {
            continue;
        }
        bool forward = sym.flags & CBM_SYMF_FORWARD;
        if (forward && best != NONE) {
            break; // they come last
        }
        uint32_t flags = ix.file_marks[sym.file];
        int score = (sym.file == file      ? 1000
                     : flags & FILE_HEADER ? 500
                                           : 0) +
                    (flags & FILE_OTHER_PLATFORM && sym.file != file ? -3000 : 100) +
                    (sym.body_token != NONE || sym.kind == CBM_SYM_ALIAS ? 50 : 0) -
                    (sym.marks & CBM_PLACE_MADE ? 90 : 0) - (is_self_alias(s) ? 5000 : 0) -
                    (g.size() > 1 && is_class_kind(sym.kind) && is_specialization(s) ? 4000 : 0);
        if (g.size() > 1 && file != NONE) {
            bool aside = (flags & FILE_ASIDE) && !(ix.file_marks[file] & FILE_ASIDE);
            score += common_folders(ix.path(sym.file), ix.path(file)) * 4 - (aside ? 600 : 0) +
                     (sees(file, sym.file)                   ? 2000
                      : is_core(ix.path(sym.file))           ? 1500
                      : distant && is_around(file, sym.file) ? 1000
                                                             : 0);
            score -= !forward && is_inactive(sym.file, sym.decl_token) ? 400 : 0;
        }
        if (score > best_score) {
            tie = false;
            best_score = score;
            best = s;
        } else if (score == best_score && sym.file != ix.decls[best].file) {
            // Who sees two aliases of one name sees the same type twice: else it would not compile.
            bool same = sym.kind == CBM_SYM_ALIAS && ix.decls[best].kind == CBM_SYM_ALIAS && file != NONE &&
                        sees(file, sym.file) && sees(file, ix.decls[best].file);
            tie |= !same;
        }
    }
    ambiguous = tie;
    if (g.size() > 1 && file != NONE && best != NONE && is_type_kind(ix.decls[best].kind) &&
        !(ix.decls[best].flags & CBM_SYMF_FORWARD) && !knows(file, ix.decls[best].file)) {
        ambiguous = false;
        return choose_unseen(g, want, file, best, guess);
    }
    return best;
}

uint32_t Resolver::class_of_scope(uint32_t scope, uint32_t file) {
    if (!scope || scope == NONE) {
        return NONE;
    }
    uint32_t known = shared.scope_class[scope].load(std::memory_order_relaxed);
    if (known == Shared::SEVERAL) {
        return choose(group(ix.scopes[scope].parent, ix.scopes[scope].name), WANT_TYPE, file);
    }
    if (known != Shared::NOT_ASKED) {
        return known == Shared::NO_CLASS ? NONE : known;
    }
    uint32_t found = Shared::NO_CLASS;
    for (uint32_t s : group(ix.scopes[scope].parent, ix.scopes[scope].name)) {
        const ni_decl_t &sym = ix.decls[s];
        if (sym.kind == CBM_SYM_NAMESPACE) {
            found = Shared::NO_CLASS;
            break;
        }
        if ((is_type_kind(sym.kind) || ix.is_test_class(sym)) && !(sym.flags & (CBM_SYMF_FORWARD | CBM_SYMF_MIRROR))) {
            found = found == Shared::NO_CLASS ? s : uint32_t(Shared::SEVERAL);
        }
    }
    shared.scope_class[scope].store(found, std::memory_order_relaxed);
    return found == Shared::SEVERAL ? class_of_scope(scope, file) : found == Shared::NO_CLASS ? NONE : found;
}

bool Resolver::is_specialization(uint32_t cls) const {
    return file_view(ix.decls[cls].file).at(ix.decls[cls].name_token + 1) == '<';
}

// Looks into the class and then into its bases.
bool Resolver::find_member(const Type &cls, uint32_t name, uint32_t want, uint32_t file, Found &out, int level) {
    enum { DEEPEST = 24 };
    if (cls.kind != T_CLASS) {
        return false;
    }
    if (level > DEEPEST || too_much()) {
        hit_limit();
        out.why = WHY_TOO_MUCH;
        return false;
    }
    if (!level) {
        size_t start = visited.size();
        visited.push_back(NONE); // the lookups before this one do not count
        Type known = known_here(cls, file);
        bool found = find_member(known, name, want, file, out, 1);
        out.likely |= found && known.guessed;
        visited.resize(start);
        return found;
    }
    for (size_t i = visited.size(); i-- > 0 && visited[i] != NONE;) {
        if (visited[i] == cls.symbol) {
            return false;
        }
    }
    visited.push_back(cls.symbol);
    if (ix.decls[cls.symbol].flags & CBM_SYMF_FORWARD) { // the file that asks may know more than the one that declares
        uint32_t better = choose(group(ix.decls[cls.symbol].scope, ix.decls[cls.symbol].name), WANT_TYPE, file);
        if (better != NONE && better != cls.symbol && !(ix.decls[better].flags & CBM_SYMF_FORWARD)) {
            Type known = cls;
            known.symbol = better; // not visited yet
            return find_member(known, name, want, file, out, level + 1);
        }
    }
    uint32_t real = real_class(cls.symbol);
    const ni_decl_t &c = ix.decls[real];
    Range g = group(c.inner, name);
    if (c.kind == CBM_SYM_ENUM && g.empty()) {
        g = group(c.scope, name); // a plain enum
        if (std::none_of(g.begin(), g.end(), [&](uint32_t s) { return ix.decls[s].parent == real; })) {
            g = {};
        }
    }
    Range later;
    if (!g.empty()) {
        // Several classes may share a name: take the members of this one if there are any.
        Range own = {};
        for (const uint32_t *s = g.first; s < g.last; s++) {
            if (ix.decls[*s].parent == real && wanted(*s, want, file) && !(ix.decls[*s].flags & CBM_SYMF_FORWARD)) {
                own.first = own.first ? own.first : s;
                own.last = s + 1;
            }
        }
        if (own.first) {
            out.group = own;
        } else if (is_specialization(real) && any_wanted(g, want, file)) {
            later = g; // of the other ones; the bases come first
        } else if (any_wanted(g, want, file) && std::any_of(g.begin(), g.end(), [&](uint32_t s) {
                       const ni_decl_t &sym = ix.decls[s]; // a specialization, or a definition outside of the class
                       return (sym.marks & CBM_PLACE_QUALIFIED) || sym.file == c.file;
                   })) {
            out.group = g;
        }
        if (!out.group.empty() && !(ix.file_marks[c.file] & FILE_OTHER_PLATFORM) && !is_switched_off() &&
            std::all_of(out.group.begin(), out.group.end(),
                        [&](uint32_t s) { return is_inactive(ix.decls[s].file, ix.decls[s].name_token); })) {
            later = out.group; // a base class may have it in a branch that counts
            out.group = {};
        }
        if (!out.group.empty()) {
            out.owner = cls;
            out.scope = c.inner;
            out.likely |= cls.likely;
            return true;
        }
    }
    if (want & (WANT_FUNCTION | WANT_VALUE)) {
        if (const Made *made = made_member(real, name)) {
            out.made = made;
            out.owner = cls;
            out.scope = c.inner;
            return true;
        }
    }
    const std::vector<Type> *b = &bases(real);
    std::vector<Type> special;
    if (cls.arg_count || cls.outer) {
        depth++;
        special = read_bases_in(real, context_of(real, &cls)); // once more, now with the arguments
        depth--;
        b = &special;
    }
    for (Type base : *b) {
        base.constant = cls.constant;
        base.ref = cls.ref;
        if (base.kind == T_CLASS && base.symbol != cls.symbol && find_member(base, name, want, file, out, level + 1)) {
            return true;
        }
        if (base.kind != T_CLASS && out.why == WHY_NOT_FOUND) {
            out.why = base.kind == T_PARAM ? WHY_DEPENDENT : WHY_TYPE_UNKNOWN; // it may be in there
        }
    }
    if (!later.empty()) {
        out.group = later;
        out.owner = cls;
        out.scope = c.inner;
        out.likely |= cls.likely;
        return true;
    }
    if ((c.flags & CBM_SYMF_TEMPLATE) && level < 5) { // specializations have bases of their own
        for (uint32_t s : group(c.scope, c.name)) {
            const ni_decl_t &sym = ix.decls[s];
            if (s == real || sym.file != c.file || !is_class_kind(sym.kind) || sym.body_token == NONE) {
                continue;
            }
            for (const Type &base : bases(s)) {
                if (base.kind == T_CLASS && base.symbol != real &&
                    find_member(base, name, want, file, out, level + 20)) {
                    out.likely = true;
                    return true;
                }
            }
        }
    }
    return false;
}

// "using namespace A;" and "using A::B;" of one file.
const std::vector<Using> &Resolver::usings_of(uint32_t file) {
    if (const std::vector<Using> *known = shared.usings.find(file)) {
        return *known;
    }
    std::vector<Using> out;
    std::vector<uint32_t> places;
    View v = file_view(file);
    find_tokens(v.t, v.count, K_USING, K_USING, places);
    for (uint32_t i : places) {
        bool whole = v.at(i + 1) == K_NAMESPACE;
        Path p;
        if (!parse_path(v, i + 1 + whole, false, p) || v.at(p.next) != ';') {
            continue;
        }
        // Names are relative to the scope around; most are written in full.
        uint32_t scope = 0, within = enclosing_scope(file, i);
        uint32_t parts = p.count - (whole ? 0 : 1);
        for (uint32_t k = 0; k < parts && scope != NONE; k++) {
            scope = ix.find_scope(scope, v.name(p.parts[k].at));
        }
        if (scope == NONE && !p.global) { // namespace UE::A { using namespace B; }
            for (uint32_t around = within; around && scope == NONE; around = ix.scopes[around].parent) {
                scope = around;
                for (uint32_t k = 0; k < parts && scope != NONE; k++) {
                    scope = ix.find_scope(scope, v.name(p.parts[k].at));
                }
            }
        }
        if (scope == NONE || !parts) {
            continue;
        }
        uint32_t around = enclosing(file, i);
        bool open = around == NONE || ix.decls[around].kind == CBM_SYM_NAMESPACE;
        out.push_back({whole ? uint32_t(NONE) : v.name(p.parts[p.count - 1].at), scope, within, open});
    }
    return *shared.usings.store(file, std::move(out));
}

// Those of the file itself, and those that stand outside of functions and classes in what it includes.
void Resolver::read_usings(uint32_t file) {
    if (usings_file == file) {
        return;
    }
    usings_file = file;
    usings = usings_of(file);
    for (Using &u : usings) {
        u.within = 0; // it may be in a function
    }
    size_t own = usings.size();
    for (uint32_t other : included(file)) {
        for (const Using &u : usings_of(other)) {
            auto same = [&](const Using &x) { return x.name == u.name && x.scope == u.scope && x.within == u.within; };
            if (u.open && other != file && std::none_of(usings.begin() + ptrdiff_t(own), usings.end(), same)) {
                usings.push_back(u);
            }
        }
    }
}

bool Resolver::is_within(uint32_t scope, uint32_t outer) const {
    while (scope != outer && scope) {
        scope = ix.scopes[scope].parent;
    }
    return scope == outer;
}

Resolver::Found Resolver::lookup(uint32_t name, uint32_t want, const Context &c) {
    if (c.self.arg_count || c.self.outer) {
        return lookup_uncached(name, want, c);
    }
    uint32_t self = c.self.kind == T_CLASS ? c.self.symbol : uint32_t(NONE);
    uint64_t h =
        (uint64_t(name) << 32 | c.scope) * 0x9E3779B97F4A7C15ull ^ uint64_t(c.file ^ self << 8) * 0xE7037ED1A0B428DBull;
    uint32_t key = want | (is_switched_off() ? WANT_OFF : 0);
    CachedLookup &e = lookups[(h ^ key) >> 50];
    if (e.name != name || e.scope != c.scope || e.file != c.file || e.want != key || e.self != self) {
        uint32_t before = lowest;
        bool limited_before = limited;
        lowest = NONE;
        limited = false;
        Found f = lookup_uncached(name, want, c);
        bool sound = lowest == NONE && !limited;
        lowest = std::min(lowest, before);
        limited |= limited_before;
        if (!sound || f.owner.arg_count || f.owner.outer) { // or it points into the memory of this body
            return f;
        }
        e = {name, c.scope, c.file, key, self, f};
    }
    return e.found;
}

// From the inside out: class, its bases, the classes and namespaces around it, "using", file level.
Resolver::Found Resolver::lookup_uncached(uint32_t name, uint32_t want, const Context &c) {
    Found f;
    if (name == NONE) {
        return f;
    }
    Reason why = WHY_NOT_FOUND;
    Found around; // see Sight
    auto take = [&](uint32_t scope) {
        Range g = group(scope, name);
        Sight known = g.empty() ? NOT_THERE : visibility(g, want, c.file);
        if (known < AROUND) {
            return false;
        }
        f.group = g;
        f.scope = scope;
        if (known == VISIBLE) {
            return true;
        }
        if (!around) {
            around = f;
            around.likely = true;
        }
        f.group = {};
        return false;
    };
    for (uint32_t scope = c.scope;; scope = ix.scopes[scope].parent) {
        uint32_t cls = class_of_scope(scope, c.file);
        if (cls != NONE && c.self.kind == T_CLASS && ix.decls[c.self.symbol].inner == scope) {
            cls = c.self.symbol; // one of several specializations
        }
        if (cls != NONE) {
            Type self;
            self.kind = T_CLASS;
            self.symbol = cls;
            for (const Type *t = &c.self; t; t = t->outer) {
                if (t->kind == T_CLASS && t->symbol == cls && (t->arg_count || t->outer)) { // else it goes to the cache
                    self = *t;
                    break;
                }
            }
            if (find_member(self, name, want, c.file, f)) {
                return f;
            }
            why = f.why != WHY_NOT_FOUND ? f.why : why;
        } else if (take(scope)) {
            return f;
        }
        if (!scope) {
            break;
        }
    }
    read_usings(c.file);
    for (const Using &u : usings) {
        if (Found there;
            u.name == name && is_within(c.scope, u.within) && (there = look_into(u.scope, name, want, c.file))) {
            f = there;
            uint32_t cls = class_of_scope(u.scope, c.file);
            if (cls != NONE) {
                f.owner.kind = T_CLASS;
                f.owner.symbol = cls;
            }
            return f;
        }
    }
    for (const Using &u : usings) {
        if (u.name == NONE && is_within(c.scope, u.within) && take(u.scope)) {
            return f;
        }
    }
    if (around) {
        return is_vague(around.group, want, c.file) ? Found::unclear() : around;
    }
    f = Found();
    f.why = why;
    return f;
}

// Several files define it, and nothing tells which one is meant: two versions of a library.
bool Resolver::is_vague(Range g, uint32_t want, uint32_t file) {
    uint32_t first = NONE;
    for (uint32_t s : g) {
        const ni_decl_t &d = ix.decls[s];
        bool defines = is_type_kind(d.kind) || is_value_kind(d.kind);
        if (defines && !(d.flags & CBM_SYMF_FORWARD) && wanted(s, want, file) && is_around(file, d.file)) {
            if (first != NONE && first != d.file) {
                return true;
            }
            first = d.file;
        }
    }
    return false;
}

// "namespace A { using namespace B; using C::Name; }": A::Name means theirs, too.
Resolver::Found Resolver::look_through_usings(uint32_t scope, uint32_t name, uint32_t want, uint32_t file, int level) {
    enum { DEEPEST = 4 };
    Found f;
    if (level == DEEPEST) {
        return f;
    }
    read_usings(file);
    const std::vector<Using> &own = usings_of(file); // the first ones in `usings` have lost their place
    for (size_t i = 0; i < usings.size() && !f; i++) {
        const Using u = i < own.size() ? own[i] : usings[i];
        if (u.open && u.within == scope && u.scope != scope && (u.name == NONE || u.name == name)) {
            f = look_into(u.scope, name, want, file, level + 1);
        }
    }
    return f;
}

// The file does not see it, but writes it with its scope, and nothing else has this name there: the build puts headers
// in front of a source that nobody finds in the text. Libraries have their own names for the same things.
bool Resolver::is_only_one(Range g, uint32_t want, uint32_t file) {
    if (shared.is_foreign(file)) {
        return false;
    }
    uint32_t there = NONE;
    bool spaces = false;
    for (uint32_t s : g) {
        const ni_decl_t &d = ix.decls[s];
        if (!wanted(s, want, file) || (d.flags & CBM_SYMF_FORWARD) || (d.marks & CBM_PLACE_QUALIFIED)) {
            continue;
        }
        bool space = d.kind == CBM_SYM_NAMESPACE, aside = ix.file_marks[d.file] & ~ix.file_marks[file] & FILE_ASIDE;
        if (shared.is_foreign(d.file)) {
            return false;
        }
        if (aside || (ix.file_marks[d.file] & FILE_OTHER_PLATFORM) || is_inactive(d.file, d.name_token)) {
            continue;
        }
        if (there != NONE && (space != spaces || (!space && there != d.file))) {
            return false;
        }
        there = d.file;
        spaces = space;
    }
    return there != NONE;
}

Resolver::Found Resolver::look_into(uint32_t scope, uint32_t name, uint32_t want, uint32_t file, int level) {
    Found f;
    Range g = group(scope, name);
    Sight known = g.empty() ? NOT_THERE : visibility(g, want, file);
    if (known == AROUND && is_vague(g, want, file)) {
        return Found::unclear();
    }
    if (known >= AROUND) {
        f.group = g;
        f.scope = scope;
        f.likely = known == AROUND;
        return f;
    }
    f = look_through_usings(scope, name, want, file, level);
    if (!f && scope && known == HIDDEN && is_only_one(g, want, file)) { // "::Name" is too little to go by
        f = Found();
        f.group = g;
        f.scope = scope;
        f.likely = f.unseen = true;
    }
    return f;
}

// Which of the wanted things of the group count: those that the file knows best. Two programs can use one name, for a
// function and for a type.
uint32_t Resolver::best_known(const Found &f, uint32_t want, uint32_t file) {
    if (f.owner.kind == T_CLASS || f.group.size() < 2) {
        return want;
    }
    uint32_t best = 0;
    Sight most = NOT_THERE;
    for (uint32_t one : {WANT_TYPE, WANT_VALUE, WANT_FUNCTION, WANT_NAMESPACE}) {
        Sight known = want & one ? visibility(f.group, one, file) : NOT_THERE;
        best = known > most ? one : known == most && known != NOT_THERE ? best | one : best;
        most = std::max(most, known);
    }
    return best;
}

// The scope rules found nothing: headers have "using" directives of their own, functions are found by their arguments,
// macros open namespaces. Accepted if all candidates are in one scope.
Resolver::Found Resolver::lookup_anywhere(uint32_t name, uint32_t want, const Context &c, int args) {
    enum : uint32_t { ANYWHERE = 1u << 20 };
    uint64_t h = (uint64_t(name) << 32 | c.file) * 0x9E3779B97F4A7C15ull ^ uint64_t(args + 2) * 0xE7037ED1A0B428DBull;
    CachedLookup &e = lookups[h >> 50];
    if (e.name != name || e.file != c.file || e.want != (want | ANYWHERE) || e.scope != uint32_t(args)) {
        Found f = lookup_anywhere_uncached(name, want, c, args); // may use the cache
        e = {name, uint32_t(args), c.file, want | ANYWHERE, NONE, f};
    }
    return e.found;
}

Resolver::Found Resolver::lookup_anywhere_uncached(uint32_t name, uint32_t want, const Context &c, int args) {
    enum { MOST = 4000 };
    Found f;
    Range all = ix.symbols_named(name);
    if (all.size() > MOST) {
        f.why = WHY_AMBIGUOUS;
        return f;
    }
    uint32_t scope = NONE;
    bool scope_visible = false;
    for (uint32_t s : all) {
        const ni_decl_t &sym = ix.decls[s];
        if (!wanted(s, want, c.file) || (sym.flags & CBM_SYMF_FORWARD) || (sym.marks & CBM_PLACE_QUALIFIED)) {
            continue;
        }
        if (sym.parent != NONE && ix.decls[sym.parent].kind != CBM_SYM_NAMESPACE) {
            continue; // a member of a class that has nothing to do with this place
        }
        if (is_value_kind(sym.kind)) {
            continue;
        }
        bool visible = knows(c.file, sym.file);
        if (!visible && (scope_visible || f.why == WHY_AMBIGUOUS || scope == sym.scope)) {
            continue; // it cannot change anything
        }
        const ni_file_t &there = ix.files[sym.file];
        if ((there.flags & CBM_FILEF_THIRD_PARTY) && common_folders(ix.path(sym.file), ix.path(c.file)) < 5) {
            continue;
        }
        if (args >= 0) {
            Function fn = function(s);
            if (fn.known && (args < fn.min_args || args > fn.max_args)) {
                continue;
            }
        }
        if (!visible && !is_around(c.file, sym.file)) {
            continue;
        }
        if (visible && !scope_visible) {
            scope = NONE; // what was found before was only a guess
            f.why = WHY_NOT_FOUND;
            scope_visible = true;
        }
        if (scope != NONE && scope != sym.scope) {
            f.why = WHY_AMBIGUOUS;
            if (scope_visible) {
                break;
            }
        }
        scope = sym.scope;
    }
    if (scope != NONE && f.why != WHY_AMBIGUOUS) {
        f.group = group(scope, name);
        f.scope = scope;
        f.likely = true;
    }
    return f;
}

// ---- template parameters ----

const Env *Resolver::env_of(const Type &t, const Env *next, int level) {
    if (level < 4 && t.outer) {
        next = env_of(*t.outer, next, level + 1);
    }
    uint32_t cls = t.kind == T_CLASS && t.arg_count ? real_class(t.symbol) : uint32_t(NONE);
    if (cls == NONE || !(ix.decls[cls].flags & CBM_SYMF_TEMPLATE)) {
        return next;
    }
    std::vector<Parameter> params = template_parameters(cls);
    const ni_decl_t &s = ix.decls[cls];
    for (size_t i = 0; i < params.size(); i++) {
        if (params[i].name == NONE) {
            continue;
        }
        if (i < t.arg_count) {
            next = bind(params[i].name, t.args[i], next);
        } else if (params[i].value && params[i].is_type && !too_deep(MOST_DEPTH)) {
            depth++;
            Context c;
            c.file = s.file;
            c.scope = s.scope;
            c.env = next;
            uint32_t behind;
            next = bind(params[i].name, parse_type(file_view(s.file), params[i].value, params[i].end, c, behind), next);
            depth--;
        }
    }
    return next;
}

// Where the names of a declaration are looked up. `owner`: the class with its arguments, or NULL.
Context Resolver::context_of(uint32_t symbol, const Type *owner) {
    const ni_decl_t &s = ix.decls[symbol];
    Context c;
    c.file = s.file;
    c.scope = s.scope;
    c.declaration = symbol;
    if (owner && owner->kind == T_CLASS && (owner->arg_count || owner->outer)) {
        c.self = *owner;
        c.env = env_of(*owner, nullptr);
    } else if (s.parent != NONE && is_class_kind(ix.decls[s.parent].kind)) { // whoever asks: others get the same answer
        c.self.kind = T_CLASS;
        c.self.symbol = s.parent;
    }
    c.self.likely = c.self.constant = false; // that is for the one who asks to add
    return c;
}

bool Resolver::is_template_parameter(uint32_t name, const Context &c, bool *is_type) {
    auto declares = [&](uint32_t symbol) {
        if (symbol == NONE || !(ix.decls[symbol].flags & CBM_SYMF_TEMPLATE)) {
            return false;
        }
        for (const Parameter &p : template_parameters(symbol)) {
            if (p.name == name) {
                *is_type = p.is_type;
                return true;
            }
        }
        return false;
    };
    if (declares(c.declaration)) {
        return true;
    }
    for (uint32_t scope = c.scope; scope; scope = ix.scopes[scope].parent) {
        uint32_t cls = class_of_scope(scope, c.file);
        if (cls == NONE) {
            break;
        }
        if (cls != c.declaration && declares(cls)) {
            return true;
        }
    }
    return false;
}

// ---- types ----

// The number of token i in the file of the context, NONE if the view is not of that file.
uint32_t Resolver::place_in_file(const View &v, uint32_t i, const Context &c) const {
    if (body && v.t == body->view.t) {
        return body->file == c.file ? body->origin[i] : uint32_t(NONE);
    }
    uint64_t start = ix.files[c.file].tokens, place = v.t >= ix.tokens ? uint64_t(v.t - ix.tokens) + i : 0;
    return place >= start && place < start + ix.files[c.file].token_count ? uint32_t(place - start) : uint32_t(NONE);
}

const Type *Resolver::parse_args(const View &v, const Path::Part &part, const Context &c, uint32_t &count) {
    enum { MOST = 16 };
    Type found[MOST];
    count = 0;
    for (uint32_t i = part.args; i < part.args_end && count < MOST;) {
        uint32_t end = i;
        for (; end < part.args_end && v.t[end] != ','; end++) {
            uint16_t t = v.t[end];
            if (t == '(' || t == '[' || t == '{') {
                end = skip_group(v, end);
            } else if (t == '<') {
                uint32_t behind = skip_angles(v, end);
                end = behind ? behind - 1 : end;
            }
        }
        end = std::min(end, part.args_end);
        uint32_t next = end;
        if (end == i + 1 && v.t[i] >= TK_NUMBER && v.t[i] <= TK_ONE) {
            found[count].kind = T_NUMBER;
            bool small = v.t[i] == TK_ZERO || v.t[i] == TK_ONE;
            uint32_t place = place_in_file(v, i, c);
            found[count].symbol = small ? uint32_t(NONE) : c.file;
            found[count].name = small ? uint32_t(v.t[i] == TK_ONE) : place;
            if (!small && place == NONE) {
                found[count] = Type();
            }
        } else {
            found[count] = parse_type(v, i, end, c, next);
        }
        if (next < end && v.at(next) == '(') { // void(int)
            Type f;
            f.kind = T_FUNCTION;
            f.args = keep(found[count]);
            f.symbol = c.file;
            f.name = place_in_file(v, next, c);
            found[count] = f;
        }
        count++;
        i = end + 1;
    }
    if (!count) {
        return nullptr;
    }
    Type *kept = (Type *)allocate(count * sizeof(Type));
    std::copy(found, found + count, kept);
    return kept;
}

// Helpers that compute a type from others. Reading their definitions would need the whole template machinery.
bool Resolver::transform(uint32_t name, const Type *args, uint32_t count, Type &out) const {
    auto it = shared.transforms.find(name);
    if (it == shared.transforms.end() || it->second.arg >= count) {
        return false;
    }
    out = args[it->second.arg];
    if (it->second.pointers < 0 && out.pointers) {
        out.pointers--;
    }
    out.pointers = uint8_t(out.pointers + (it->second.pointers > 0));
    out.likely |= it->second.likely;
    return true;
}

Type Resolver::type_from(const Found &f, uint32_t name, const Type *args, uint32_t arg_count, const Context &c) {
    Type t;
    t.why = f.why;
    bool ambiguous = false, guess = false;
    uint32_t s = f ? choose(f.group, WANT_TYPE | WANT_NAMESPACE, c.file, &ambiguous, &guess) : NONE;
    if (s == NONE) {
        t.kind = T_NAMED;
        t.name = name;
        t.args = args; // std::initializer_list<FType>
        t.arg_count = uint8_t(arg_count);
        t.why = f.why == WHY_NONE || f.why == WHY_NOT_FOUND ? WHY_TYPE_UNKNOWN : f.why;
        return t;
    }
    const ni_decl_t &sym = ix.decls[s];
    const Type *owner = f.owner.kind == T_CLASS && (f.owner.arg_count || f.owner.outer) ? keep(f.owner) : nullptr;
    if (sym.kind == CBM_SYM_NAMESPACE) {
        t.kind = T_NAMESPACE;
        t.symbol = sym.inner;
        t.why = WHY_NONE;
        return t;
    }
    if (sym.kind == CBM_SYM_ALIAS) {
        t = alias_target(s, owner ? owner : f.owner.kind == T_CLASS ? &f.owner : nullptr, args, arg_count);
        t.likely |= f.likely || ambiguous || guess;
        return t;
    }
    t.kind = T_CLASS;
    t.why = WHY_NONE;
    t.symbol = arg_count && (sym.flags & CBM_SYMF_TEMPLATE) ? specialization(s, args, arg_count) : s;
    if (guess && is_class_kind(sym.kind) && is_specialization(s) && !is_specialized_for(t.symbol, args, arg_count)) {
        t = Type(); // only a specialization for something else is known: std::atomic
        t.kind = T_NAMED;
        t.name = name;
        t.why = WHY_TYPE_UNKNOWN;
        return t;
    }
    t.args = args;
    t.arg_count = uint8_t(arg_count);
    t.outer = owner;
    t.likely = f.likely || ambiguous;
    t.guessed = guess;
    return t;
}

std::string_view Resolver::number_text(const Type &n) {
    if (n.symbol == NONE) {
        return n.name ? "1" : "0";
    }
    // Two numbers to compare are mostly from two files: without this each comparison would read both of them.
    auto [known, is_new] = number_texts.try_emplace(uint64_t(n.symbol) << 32 | n.name);
    if (is_new) {
        if (!number_source.load(ix, n.symbol)) {
            number_texts.erase(known);
            return {};
        }
        const char *at = number_source.at(n.name), *end = at;
        while (isalnum(static_cast<unsigned char>(*end))) {
            end++;
        }
        known->second.assign(at, end);
    }
    return known->second;
}

// -1: no; else how special it is.
int Resolver::fits_specialization(const Type &wanted, const Type &given) {
    if (wanted.kind == T_PARAM && !wanted.pointers) {
        return 0;
    }
    if (wanted.kind == T_NUMBER && given.kind == T_NUMBER) {
        std::string_view text = number_text(wanted);
        return !text.empty() && text == number_text(given) ? 2 : -1;
    }
    bool known = given.kind == T_CLASS || given.kind == T_BUILTIN || given.kind == T_FUNCTION;
    if (!known || wanted.kind != given.kind || wanted.ref != given.ref || wanted.constant != given.constant ||
        !can_be_same(wanted, given)) {
        return -1;
    }
    for (int i = 0; i < wanted.arg_count && i < given.arg_count; i++) {
        if (fits_specialization(wanted.args[i], given.args[i]) < 0) {
            return -1;
        }
    }
    return 2;
}

// What stands behind the name of a specialization: "<T *, 3>".
const std::vector<Type> &Resolver::special_arguments(uint32_t cls, std::vector<Type> &own) {
    if (const std::vector<Type> *known = shared.special_arguments.find(cls)) {
        return *known;
    }
    const ni_decl_t &d = ix.decls[cls];
    View v = file_view(d.file);
    if (begin_fact(FACT_SPECIAL, cls)) {
        uint32_t behind = skip_angles(v, d.name_token + 1), count = 0;
        Path::Part part = {d.name_token, d.name_token + 2, behind - 1};
        const Type *args = behind ? parse_args(v, part, context_of(cls, nullptr), count) : nullptr;
        own.assign(args, args + count);
        if (end_fact()) {
            return *shared.special_arguments.store(cls, lasting(own));
        }
    }
    return own;
}

bool Resolver::is_specialized_for(uint32_t cls, const Type *args, uint32_t count) {
    std::vector<Type> own;
    const std::vector<Type> &known = special_arguments(cls, own);
    bool fits = !known.empty() && known.size() <= count;
    for (size_t i = 0; fits && i < known.size(); i++) {
        fits = fits_specialization(known[i], args[i]) >= 0;
    }
    return fits;
}

uint32_t Resolver::specialization(uint32_t cls, const Type *args, uint32_t count) {
    enum { FEW = 100 };
    uint32_t best = cls, seen = 0;
    int best_score = 0;
    // Libraries like Boost compute with specializations: following that would take forever.
    if (too_deep(MOST_DEPTH) || (ix.files[ix.decls[cls].file].flags & CBM_FILEF_THIRD_PARTY)) {
        return cls;
    }
    for (uint32_t s : group(ix.decls[cls].scope, ix.decls[cls].name)) {
        const ni_decl_t &d = ix.decls[s];
        View v = file_view(d.file);
        if (!is_class_kind(d.kind) || d.body_token == NONE || (d.flags & CBM_SYMF_MIRROR) || !d.name_token ||
            v.at(d.name_token + 1) != '<') {
            continue;
        }
        if (is_inactive(d.file, d.name_token)) {
            continue;
        }
        if (++seen > FEW) {
            return cls;
        }
        std::vector<Type> own;
        const std::vector<Type> &known = special_arguments(s, own);
        size_t own_count = known.size();
        int score = own_count && own_count <= count ? 1 : -1;
        for (uint32_t i = 0; i < own_count && score > 0; i++) {
            int fit = fits_specialization(known[i], args[i]);
            score = fit < 0 ? -1 : score + fit;
        }
        if (score > best_score) {
            best_score = score;
            best = s;
        }
    }
    return best;
}

// The type or namespace that the first `parts` parts of a path name.
Type Resolver::type_of_path(const View &v, const Path &p, uint32_t parts, const Context &c) {
    if (parts == 1 || (parts == 2 && v.name(p.parts[0].at) == shared.n_standard)) {
        auto number = shared.numbers.find(v.name(p.parts[parts - 1].at));
        if (number != shared.numbers.end()) {
            return number->second;
        }
    }
    Type t;
    t.why = WHY_NAME_UNKNOWN;
    uint32_t want = WANT_TYPE | (p.count > 1 || parts < p.count ? WANT_NAMESPACE : 0);
    for (uint32_t k = 0; k < parts; k++) {
        const Path::Part &part = p.parts[k];
        uint32_t name = v.name(part.at);
        uint32_t arg_count = 0;
        const Type *args = part.args ? parse_args(v, part, c, arg_count) : nullptr;
        if (arg_count && transform(name, args, arg_count, t)) {
            if (k + 1 < p.count) {
                k++; // ::Type
            }
            continue;
        }
        Found f;
        if (k == 0 && p.global) {
            t = type_from(look_into(0, name, want, c.file), name, args, arg_count, c);
            continue;
        }
        if (k > 0) {
            if (t.kind == T_NAMESPACE) {
                Context inner = c;
                bool likely = t.likely;
                t = type_from(look_into(t.symbol, name, want, c.file), name, args, arg_count, inner);
                t.likely |= likely;
                continue;
            }
            if (t.kind == T_CLASS) {
                Type cls = t;
                cls.pointers = 0;
                if (find_member(cls, name, WANT_TYPE, c.file, f)) {
                    t = type_from(f, name, args, arg_count, c);
                } else if (name == n_super) {
                    const std::vector<Type> &b = bases(cls.symbol);
                    t = b.empty() ? Type() : b[0];
                } else if (name == n_this_class) {
                    t = cls;
                } else {
                    Type none;
                    none.kind = T_NAMED;
                    none.name = name;
                    none.why = f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why;
                    t = none;
                }
                continue;
            }
            Type none;
            none.why = t.kind == T_PARAM ? WHY_DEPENDENT : t.why ? t.why : WHY_TYPE_UNKNOWN;
            none.kind = t.kind == T_PARAM ? T_PARAM : T_NAMED;
            none.name = name;
            if (none.kind == T_NAMED && k + 1 == p.count) { // std::initializer_list<FType>, and "std" is not known
                none.args = args;
                none.arg_count = uint8_t(arg_count);
            }
            return none;
        }
        if (place_in_body(v, part.at) != NONE) {
            Local *local = find_local(name, place_in_body(v, part.at));
            if (local && local->kind == LOCAL_ALIAS) {
                t = local_type(*local);
                continue;
            }
            if (local && local->kind == LOCAL_CLASS) {
                t = Type();
                t.symbol = local_class(*local);
                t.kind = t.symbol == NONE ? T_LOCAL : T_CLASS;
                t.symbol = t.symbol == NONE ? local->init : t.symbol;
                continue;
            }
        }
        bool bound = false;
        for (const Env *e = c.env; e; e = e->next) {
            if (e->name == name) {
                t = e->type;
                bound = true;
                break;
            }
        }
        if (bound) {
            continue;
        }
        bool is_type = false;
        if (is_template_parameter(name, c, &is_type)) {
            t = Type();
            t.kind = T_PARAM;
            t.name = name;
            t.why = WHY_DEPENDENT;
            continue;
        }
        if (!args && c.self.kind == T_CLASS && ix.decls[c.self.symbol].name == name) { // within TFoo<int> it means that
            t = c.self;
            t.pointers = 0;
            t.ref = NO_REF;
            continue;
        }
        if (name == n_super || name == n_this_class) {
            uint32_t cls = c.self.kind == T_CLASS ? c.self.symbol : class_of_scope(c.scope, c.file);
            f = lookup(name, WANT_TYPE, c);
            if (!f && cls != NONE) {
                t = Type();
                t.kind = T_CLASS;
                t.symbol = cls;
                if (name == n_super) {
                    const std::vector<Type> &b = bases(cls);
                    t = b.empty() ? Type() : b[0];
                }
                continue;
            }
        } else {
            f = lookup(name, want, c);
        }
        if (!f && shared.is_macro(name)) {
            uint32_t other = renamed(name, c.file);
            if (other != NONE) {
                f = lookup(other, want, c);
            }
        }
        if (!f) {
            f = lookup_anywhere(name, want, c, -1);
        }
        if (!f && k + 1 < p.count && is_only_one(group(0, name), want, c.file)) {
            f = Found();
            f.group = group(0, name);
            f.scope = 0;
            f.likely = f.unseen = true;
        }
        t = type_from(f, name, args, arg_count, c);
    }
    return t;
}

// MY_API, UE_NODEBUG: capital letters, and a macro or an export macro of the build tool.
bool Resolver::is_annotation(uint32_t name) const {
    std::string_view text = ix.name(name);
    return is_caps(text) && (text.ends_with(cbm_refs_api_tail) || shared.is_macro(name));
}

// "const Type<...> *const &", with everything that may stand in front. `next`: behind it.
Type Resolver::parse_type(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next, bool pointers) {
    Type t;
    t.why = WHY_EXPRESSION;
    next = i;
    if (depth > 40 || too_much()) {
        hit_limit();
        t.why = WHY_TOO_MUCH;
        return t;
    }
    end = std::min(end, v.count);
    bool found = false, constant = false;
    while (i < end && !found) {
        uint16_t k = v.t[i];
        constant |= k == K_CONST;
        if (k >= K_VOID && k <= K_AUTO) {
            uint16_t type = 0;
            uint32_t longs = 0, detail = 0;
            for (; i < end && ((v.t[i] >= K_VOID && v.t[i] <= K_AUTO) || v.t[i] == K_CONST); i++) {
                uint16_t word = v.t[i];
                if (word == K_CONST) {
                    constant = true;
                } else if (word == K_SIGNED || word == K_UNSIGNED) {
                    detail |= word == K_UNSIGNED ? 1 : 2;
                } else if (!type || type == K_INT) { // "int" adds nothing to "short" and "long"
                    type = word;
                }
                longs += word == K_LONG;
            }
            t = Type();
            t.kind = type == K_AUTO ? T_AUTO : T_BUILTIN;
            t.symbol = type ? type : uint32_t(K_INT);
            t.name = (t.symbol == K_CHAR ? detail : detail & 1) | (longs > 1 ? 4 : 0);
            found = true;
        } else if ((k >= K_CONST && k <= K_TYPEDEF && k != K_FRIEND) || k == K_FRIEND || k == K_TYPENAME ||
                   (k >= K_CLASS && k <= K_ENUM) || k == K_FORCEINLINE || k == K_USING) {
            i++;
            if (k == K_EXPLICIT && v.at(i) == '(') {
                i = skip_group(v, i) + 1;
            }
        } else if (k == '[' && v.at(i + 1) == '[') {
            i = skip_group(v, i) + 1;
        } else if (k == K_ALIGNAS || k == K_REQUIRES) {
            i++;
            if (v.at(i) == '(') {
                i = skip_group(v, i) + 1;
            } else {
                break;
            }
        } else if (k == '<' && i == next) { // the header of a template
            uint32_t behind = skip_angles(v, i, true);
            if (!behind) {
                break;
            }
            i = behind;
            next = v.at(i + 1) == '<' && v.at(i) == K_TEMPLATE ? i + 1 : next;
            i = v.at(i + 1) == '<' && v.at(i) == K_TEMPLATE ? i + 1 : i;
        } else if (k == K_DECLTYPE) {
            if (v.at(i + 1) != '(') {
                break;
            }
            uint32_t close = skip_group(v, i + 1), behind;
            depth++;
            t = v.at(i + 2) == K_AUTO ? Type() : expression(v, i + 2, close, c, behind);
            depth--;
            i = close + 1;
            found = true;
        } else if (k >= CBM_FIRST_NAME || k == TK_SCOPE) {
            uint16_t after = v.at(i + 1);
            if (k >= CBM_FIRST_NAME && (after >= CBM_FIRST_NAME || after == '(' || after == TK_SCOPE || after == '[' ||
                                        (after >= K_VOID && after <= K_ENUM) || after == K_FORCEINLINE)) {
                // MY_API Type, UE_DEPRECATED(5.0, "") Type
                bool is_type, macro = i + 1 < end && is_annotation(v.name(i)) &&
                                      !is_template_parameter(v.name(i), c, &is_type); // T A
                if (macro && after == '(') {
                    i = skip_group(v, i + 1) + 1;
                    continue;
                }
                if (macro && !(after == TK_SCOPE && !(v.is_name(i + 2)))) {
                    i++;
                    continue;
                }
            }
            Path p;
            if (!parse_path(v, i, false, p)) {
                break;
            }
            depth++;
            t = type_of_path(v, p, p.count, c);
            depth--;
            i = p.next;
            found = true;
        } else {
            break;
        }
    }
    if (!found) {
        next = i;
        return t;
    }
    if (t.kind == T_NAMESPACE) {
        t = Type();
        t.why = WHY_EXPRESSION;
    }
    uint8_t before = t.pointers;
    for (; i < end && v.t[i] == K_CONST; i++) { // "TArray<X> const &"
        constant = true;
    }
    for (; pointers && i < end; i++) {
        uint16_t k = v.t[i];
        if (k == '*') {
            t.pointers++;
        } else if (k == '&' || k == TK_AND) {
            t.ref = k == '&' ? LVALUE_REF : t.ref == LVALUE_REF ? LVALUE_REF : RVALUE_REF;
        } else if (k == K_CONST) {
            constant |= t.pointers == before;
        } else if (k != K_VOLATILE && k != TK_ELLIPSIS) {
            break;
        }
    }
    t.constant |= constant && !before; // "const X" where X is a pointer is no pointer to something constant
    next = i;
    return t;
}

Type Resolver::alias_target(uint32_t symbol, const Type *owner, const Type *args, uint32_t arg_count) {
    Type t;
    t.why = WHY_TYPE_UNKNOWN;
    const ni_decl_t &s = ix.decls[symbol];
    bool plain = !arg_count && !(owner && (owner->arg_count || owner->outer));
    if (const Type *known = plain ? shared.alias_types.find(symbol) : nullptr) {
        return *known;
    }
    if (plain ? !begin_fact(FACT_ALIAS, symbol) : depth > 24) {
        t.why = WHY_TOO_MUCH;
        if (!plain) {
            hit_limit();
        }
        return t;
    }
    depth++;
    View v = file_view(s.file);
    Context c = context_of(symbol, owner);
    if (arg_count && (s.flags & CBM_SYMF_TEMPLATE)) {
        std::vector<Parameter> params = template_parameters(symbol);
        for (size_t i = 0; i < params.size() && i < arg_count; i++) {
            c.env = bind(params[i].name, args[i], c.env);
        }
    }
    uint32_t next;
    uint32_t behind = s.name_token + 1;
    while (v.at(behind) == '[' || shared.is_macro(v.name(behind))) { // using X [[deprecated]] = ...
        behind = v.at(behind) == '[' ? skip_group(v, behind) + 1 : behind + 1;
    }
    if ((s.marks & CBM_PLACE_MADE) || (s.flags & CBM_SYMF_VIA_MACRO)) { // UE_DECLARE_LWC_TYPE(Box2,, FBox2D)
        std::vector<Type> made = !too_deep(MOST_DEPTH) ? made_bases(symbol, c) : std::vector<Type>();
        t = made.empty() ? t : made[0];
    } else if (v.at(behind) == '=') { // using X = ...; namespace X = ...;
        if (v.at(s.name_token - 1) == K_NAMESPACE) {
            Path p;
            if (parse_path(v, behind + 1, false, p)) {
                Path longer = p;
                longer.count++; // so that a namespace is good enough
                t = type_of_path(v, longer, p.count, c);
            }
        } else {
            t = parse_type(v, behind + 1, s.end_token, c, next);
            if (v.at(next) == '(') {
                Type f;
                f.kind = T_FUNCTION;
                f.args = keep(t);
                t = f;
            }
        }
    } else {
        t = parse_type(v, s.decl_token, s.name_token, c, next, false);
        if (v.at(next) == '{') { // typedef struct { ... } X;
            uint32_t close = skip_group(v, next);
            next = close + 1;
            uint32_t own = class_of_scope(ix.find_scope(s.scope, s.name), s.file);
            if (own != NONE && own != symbol) {
                t = Type();
                t.kind = T_CLASS;
                t.symbol = own;
            }
        }
        for (uint32_t i = s.name_token - 1; i > next - 1 && i > s.decl_token; i--) {
            if (v.t[i] == '*') {
                t.pointers++;
            } else if (v.t[i] == '(') {
                Type f;
                f.kind = T_FUNCTION;
                f.args = keep(t);
                t = f;
                break;
            } else if (v.t[i] != K_CONST && v.t[i] != '&') {
                break;
            }
        }
    }
    depth--;
    if (t.kind == T_CLASS && t.symbol == symbol) {
        t = Type();
    }
    if (plain && end_fact()) {
        return *shared.alias_types.store(symbol, lasting(t));
    }
    return t;
}

// "#define UE_STRING_CLASS FString", "#define TMAP UE_JOIN(PREFIX, Map)": the latter is TMap, as the scanner has it.
uint32_t Resolver::renamed(uint32_t name, uint32_t file) {
    bool ambiguous;
    uint32_t s = macro_definition(name, file, &ambiguous);
    if (s == NONE || ambiguous) { // UE_STRING_CHARTYPE is something else for each string class
        return NONE;
    }
    View v = file_view(ix.decls[s].file);
    uint32_t i = ix.decls[s].name_token + 1;
    if (v.is_name(i) && v.at(i + 1) == TK_LINE_END) {
        return v.name(i);
    }
    if (!v.is_name(i) || v.at(i + 1) != '(' || v.at(i + 3) != ',' || !v.is_name(i + 4) || v.at(i + 5) != ')') {
        return NONE;
    }
    std::string text(ix.name(name));
    std::string_view suffix = ix.name(v.name(i + 4));
    if (suffix.size() >= text.size()) {
        return NONE;
    }
    text.replace(text.size() - suffix.size(), suffix.size(), suffix);
    return ix.find_name(text);
}

uint32_t Resolver::real_class(uint32_t cls) const {
    const ni_decl_t &s = ix.decls[cls];
    if (!(s.flags & CBM_SYMF_VIA_MACRO) || s.body_token != NONE || !is_class_kind(s.kind) || !s.name_token) {
        return cls;
    }
    View v = file_view(s.file);
    uint32_t macro = v.name(s.name_token - 1), best = cls;
    if (macro == NONE || v.at(s.name_token - 2) != TK_DEFINE) {
        return cls;
    }
    int nearest = -1;
    for (uint32_t c : ix.symbols_named(macro)) {
        if (is_class_kind(ix.decls[c].kind) && ix.decls[c].body_token != NONE) {
            int close = common_folders(ix.path(s.file), ix.path(ix.decls[c].file));
            if (close > nearest) {
                nearest = close;
                best = c;
            }
        }
    }
    return best;
}

bool Resolver::is_mutable(uint32_t field) const {
    const ni_decl_t &s = ix.decls[field];
    View v = file_view(s.file);
    for (uint32_t i = s.decl_token; i < s.name_token; i++) {
        if (v.t[i] == K_MUTABLE) {
            return true;
        }
    }
    return false;
}

// Of a field or variable.
Type Resolver::value_type(uint32_t symbol, const Type *owner) {
    const ni_decl_t &s = ix.decls[symbol];
    Type t;
    bool plain = !(owner && (owner->arg_count || owner->outer));
    if (const Type *known = plain ? shared.value_types.find(symbol) : nullptr) {
        return *known;
    }
    if (s.kind == CBM_SYM_ENUM_MEMBER) {
        t.kind = T_CLASS;
        t.symbol = s.parent;
        return s.parent == NONE || ix.decls[s.parent].kind != CBM_SYM_ENUM ? Type() : t;
    }
    if (s.flags & CBM_SYMF_VIA_MACRO) {
        return made_type(s.file, s.decl_token, s.name, false, context_of(symbol, owner));
    }
    if (s.marks & CBM_PLACE_MADE) {
        t.why = WHY_NO_RESULT;
        return t;
    }
    if (plain ? !begin_fact(FACT_VALUE, symbol) : depth > 24) {
        t.why = WHY_TOO_MUCH;
        if (!plain) {
            hit_limit();
        }
        return t;
    }
    depth++;
    View v = file_view(s.file);
    Context c = context_of(symbol, owner);
    if (s.parent != NONE && !plain) {
        c.self = *owner;
    }
    uint32_t next, first = s.name_token;
    while (first >= s.decl_token + 2 && v.t[first - 1] == TK_SCOPE) { // FType A::Name
        first -= 2;
    }
    t = parse_type(v, s.decl_token, first, c, next, false);
    if (v.at(next) == ':' || v.at(next) == '{') { // struct X { ... } Name;
        const ni_decl_t *type = nullptr;
        for (uint32_t k = symbol; k-- > ix.files[s.file].first && !type;) {
            type = is_class_kind(ix.decls[k].kind) && ix.decls[k].decl_token == s.decl_token ? &ix.decls[k] : nullptr;
        }
        if (type) {
            t = Type();
            t.kind = T_CLASS;
            t.symbol = uint32_t(type - ix.decls);
        } else if (v.at(next) == '{' && next < first) {
            t = Type();
            t.kind = T_UNNAMED;
            t.symbol = symbol;
        }
    }
    for (uint32_t i = first - 1; i >= next && i > s.decl_token; i--) {
        uint16_t k = v.t[i];
        if (k == '*') {
            t.pointers++;
        } else if (k == '&' || k == TK_AND) {
            t.ref = k == '&' ? LVALUE_REF : t.ref == LVALUE_REF ? LVALUE_REF : RVALUE_REF;
        } else if (k == '(') { // void (*Name)(int)
            Type f;
            f.kind = T_FUNCTION;
            f.args = keep(t);
            t = f;
            break;
        } else if (k != K_CONST) {
            break;
        }
    }
    t.dimensions = dimensions(v, s.name_token + 1);
    t.pointers = uint8_t(t.pointers + t.dimensions);
    if (t.kind == T_AUTO && v.at(s.name_token + 1) == '=') {
        t = expression(v, s.name_token + 2, s.end_token, c, next);
    }
    depth--;
    if (plain && end_fact()) {
        return *shared.value_types.store(symbol, lasting(t));
    }
    return t;
}

Function Resolver::function(uint32_t symbol) {
    Function f;
    if (const Function *known = shared.functions.find(symbol)) {
        return *known;
    }
    const ni_decl_t &s = ix.decls[symbol];
    View v = file_view(s.file);
    uint32_t i = s.name_token;
    if (!(s.marks & CBM_PLACE_MADE) || v.at(i) == K_OPERATOR || v.at(i) == '~') {
        if (v.at(i) == K_OPERATOR && v.at(i + 1) == '(' && v.at(i + 2) == ')') {
            i += 3;
        }
        while (i < s.end_token && v.at(i) != '(') {
            i++;
        }
        uint32_t close = v.at(i) == '(' ? skip_group(v, i) : v.count;
        if (close < v.count) {
            f.known = true;
            f.open = i;
            f.close = close;
            bool empty = close == i + 1 || (close == i + 2 && v.t[i + 1] == K_VOID);
            uint32_t params = empty ? 0 : 1, defaults = 0;
            bool endless = false, has_default = false;
            for (uint32_t k = i + 1; k < close && !empty; k++) {
                uint16_t t = v.t[k];
                if (t == ',') {
                    params++;
                    has_default = false;
                } else if (t == '=' && !has_default) {
                    has_default = true;
                    defaults++;
                } else if (t == TK_ELLIPSIS) {
                    endless = true;
                } else if (t == '(' || t == '[' || t == '{') {
                    k = skip_group(v, k);
                } else if (t == '<') {
                    uint32_t behind = skip_angles(v, k);
                    k = behind ? behind - 1 : k;
                }
            }
            f.pack = endless && v.at(close - 1) != TK_ELLIPSIS;
            f.min_args = uint16_t(params - defaults - (endless ? 1 : 0));
            f.max_args = endless ? uint16_t(0xFFFF) : uint16_t(params);
        }
    }
    shared.functions.store(symbol, f);
    return f;
}

// Finds template parameters: `parameter` is a declared type with T_PARAM in it.
void Resolver::unify(const Type &parameter, const Type &argument, const Env **env) {
    if (parameter.kind == T_PARAM) {
        for (const Env *e = *env; e; e = e->next) {
            if (e->name == parameter.name) {
                return;
            }
        }
        if (argument.kind == T_UNKNOWN || argument.kind == T_NAMED || argument.kind == T_PARAM ||
            argument.pointers < parameter.pointers) {
            return;
        }
        Type t = argument;
        t.pointers = uint8_t(t.pointers - parameter.pointers);
        t.ref = NO_REF;
        t.constant = t.constant && !parameter.constant && (t.pointers || parameter.pointers || parameter.ref);
        *env = bind(parameter.name, t, *env);
        return;
    }
    if (parameter.kind == T_CLASS && argument.kind == T_CLASS && parameter.arg_count) {
        if (parameter.symbol == argument.symbol) {
            for (uint32_t i = 0; i < parameter.arg_count && i < argument.arg_count; i++) {
                unify(parameter.args[i], argument.args[i], env);
            }
        }
    }
}

Type Resolver::result_type(uint32_t symbol, const Type *owner, const Type *args, uint32_t arg_count,
                           const std::vector<Type> *given) {
    const ni_decl_t &s = ix.decls[symbol];
    Type t;
    t.why = WHY_NO_RESULT;
    bool is_template = s.flags & CBM_SYMF_TEMPLATE;
    bool plain = !(owner && (owner->arg_count || owner->outer)) && !is_template;
    if (s.parent != NONE && s.name == ix.decls[s.parent].name && is_class_kind(ix.decls[s.parent].kind)) {
        Type cls; // a constructor
        cls.kind = T_CLASS;
        cls.symbol = s.parent;
        return owner && owner->symbol == s.parent ? *owner : cls;
    }
    if (const Type *known = plain ? shared.value_types.find(symbol) : nullptr) {
        return *known;
    }
    if (s.flags & CBM_SYMF_VIA_MACRO) {
        return made_type(s.file, s.decl_token, s.name, true, context_of(symbol, owner));
    }
    if (s.marks & CBM_PLACE_MADE && ix.files[s.file].token_count > s.name_token &&
        file_view(s.file).at(s.name_token) != K_OPERATOR) {
        return t;
    }
    if (plain ? !begin_fact(FACT_VALUE, symbol) : depth > 24) {
        t.why = WHY_TOO_MUCH;
        if (!plain) {
            hit_limit();
        }
        return t;
    }
    depth++;
    View v = file_view(s.file);
    Context c = context_of(symbol, owner);
    Function f = function(symbol);
    if (is_template) {
        std::vector<Parameter> params = template_parameters(symbol);
        for (size_t i = 0; i < params.size() && i < arg_count; i++) {
            c.env = bind(params[i].name, args[i], c.env);
        }
        if (given && f.known && params.size() > arg_count) {
            uint32_t p = f.open + 1;
            for (size_t i = 0; p < f.close && i < given->size(); i++) {
                uint32_t next;
                Type declared = parse_type(v, p, f.close, c, next);
                unify(declared, (*given)[i], &c.env);
                p = next_argument(v, p, f.close);
            }
        }
        for (const Parameter &p : params) { // defaults
            bool known = false;
            for (const Env *e = c.env; e && !known; e = e->next) {
                known = e->name == p.name;
            }
            if (!known && p.value && p.is_type) {
                uint32_t next;
                c.env = bind(p.name, parse_type(v, p.value, p.end, c, next), c.env);
            }
        }
    }
    uint32_t first = s.name_token, next;
    while (first >= s.decl_token + 2 && v.t[first - 1] == TK_SCOPE) {
        first -= 2;
        if (v.t[first] == '>') { // TArray<T>::Add
            uint32_t level = 0;
            for (; first > s.decl_token; first--) {
                level += v.t[first] == '>';
                level -= v.t[first] == '<';
                if (!level) {
                    break;
                }
            }
            first--;
        }
    }
    if (v.at(s.name_token) == K_OPERATOR && f.known && v.at(s.name_token + 1) != '(' &&
        (v.at(s.name_token + 1) >= CBM_FIRST_NAME ||
         (v.at(s.name_token + 1) >= K_VOID && v.at(s.name_token + 1) <= K_CONST))) {
        t = parse_type(v, s.name_token + 1, f.open, c, next); // operator bool
    } else {
        t = parse_type(v, s.decl_token, first, c, next);
    }
    if (t.kind == T_AUTO && f.known) {
        for (uint32_t i = f.close + 1; i < s.end_token && v.t[i] != '{' && v.t[i] != ';'; i++) {
            if (v.t[i] == TK_ARROW) {
                t = parse_type(v, i + 1, s.end_token, c, next);
                break;
            }
        }
        if (t.kind == T_AUTO && s.body_token != NONE && !too_deep(MOST_DEPTH)) {
            for (uint32_t i = s.body_token; i < s.end_token; i++) {
                if (v.t[i] == K_RETURN) {
                    t = expression(v, i + 1, s.end_token, c, next); // locals are unknown here
                    break;
                }
            }
        }
        if (t.kind == T_AUTO) {
            t = Type();
            t.why = WHY_NO_RESULT;
        }
    }
    depth--;
    if (plain && end_fact()) {
        return *shared.value_types.store(symbol, lasting(t));
    }
    return t;
}

// ---- bases ----

std::vector<Type> Resolver::read_bases_in(uint32_t cls, const Context &c) {
    std::vector<Type> out;
    const ni_decl_t &s = ix.decls[cls];
    View v = file_view(s.file);
    if ((s.flags & CBM_SYMF_VIA_MACRO) && (s.body_token == NONE || s.kind == CBM_SYM_TEST)) {
        out = made_bases(cls, c);
        if (!out.empty() || s.kind != CBM_SYM_DELEGATE) {
            return out;
        }
    }
    if (s.kind == CBM_SYM_DELEGATE) {
        std::string_view macro = ix.name(s.decl_token ? v.name(s.decl_token - 1) : NONE);
        auto has_one_of = [&](const char *words) {
            bool found = false;
            each_word(words, [&](std::string_view word) { found |= macro.find(word) != macro.npos; });
            return found;
        };
        for (uint32_t base : shared.delegates[has_one_of(cbm_refs_dynamic_words)][has_one_of(cbm_refs_several_words)]) {
            Type t;
            t.kind = T_CLASS;
            t.symbol = base;
            out.push_back(t);
        }
        return out;
    }
    if (s.body_token == NONE || !is_class_kind(s.kind)) {
        return out;
    }
    uint32_t i = s.name_token + 1;
    while (i < s.body_token && v.t[i] != ':') {
        i++;
    }
    for (i++; i < s.body_token;) {
        while (v.at(i) == K_PUBLIC || v.at(i) == K_PRIVATE || v.at(i) == K_PROTECTED || v.at(i) == K_VIRTUAL) {
            i++;
        }
        uint32_t next;
        Type t = parse_type(v, i, s.body_token, c, next);
        out.push_back(t);
        for (i = std::max(next, i + 1); i < s.body_token && v.t[i] != ','; i++) {}
        i++;
    }
    auto more = shared.more_bases.find(cls);
    if (more != shared.more_bases.end()) {
        for (uint32_t base : more->second) {
            Type t;
            t.kind = T_CLASS;
            t.symbol = base;
            if (base != cls) {
                out.push_back(t);
            }
        }
    }
    return out;
}

// Valid until the next call: what cannot be stored lives in `unsure_bases`.
const std::vector<Type> &Resolver::bases(uint32_t cls) {
    if (const std::vector<Type> *known = shared.class_bases.find(cls)) {
        return *known;
    }
    static const std::vector<Type> none;
    if (!begin_fact(FACT_BASES, cls)) {
        return none;
    }
    const ni_decl_t &s = ix.decls[cls];
    Context c;
    c.file = s.file;
    c.scope = s.scope;
    c.declaration = cls;
    std::vector<Type> found = read_bases_in(cls, c);
    if (end_fact()) {
        return *shared.class_bases.store(cls, lasting(std::move(found)));
    }
    unsure_bases.push_back(std::make_unique<std::vector<Type>>(std::move(found)));
    return *unsure_bases.back();
}

// ---- operators of classes ----

Type Resolver::call_operator(const Type &t, uint32_t name) {
    enum { MOST = 64 };
    if (!body || t.kind != T_CLASS || !t.arg_count || limited) {
        return call_operator_uncached(t, name);
    }
    auto is_same = [&](const Body::Result &r) { // the arguments of a local variable are always the same ones
        return r.name == name && r.object.symbol == t.symbol && r.object.args == t.args && r.object.outer == t.outer &&
               r.object.pointers == t.pointers && r.object.constant == t.constant && r.object.likely == t.likely;
    };
    auto it = std::find_if(body->results.begin(), body->results.end(), is_same);
    if (it != body->results.end()) {
        return it->type;
    }
    Type type = call_operator_uncached(t, name);
    if (!limited && lowest == NONE && depth < DEEPEST_KEPT) {
        if (body->results.size() == MOST) {
            body->results.clear();
        }
        body->results.push_back({t, type, name});
        learnt++;
    }
    return type;
}

Type Resolver::call_operator_uncached(const Type &t, uint32_t name) {
    Type none;
    none.why = WHY_NO_RESULT;
    if (t.kind != T_CLASS) {
        none.why = t.why ? t.why : WHY_EXPRESSION;
        none.kind = t.kind == T_PARAM ? T_PARAM : T_UNKNOWN;
        return none;
    }
    Found f;
    Type cls = t;
    cls.pointers = 0;
    if (!find_member(cls, name, WANT_FUNCTION, NONE, f)) {
        return none;
    }
    for (uint32_t s : f.group) {
        if (is_function_kind(ix.decls[s].kind) && !(ix.decls[s].marks & CBM_PLACE_QUALIFIED)) {
            Type r = result_type(s, &f.owner);
            if (r.kind != T_UNKNOWN && r.kind != T_NAMED) {
                r.likely |= t.likely;
                return r;
            }
        }
    }
    return none;
}

static bool usable(const Type &t) {
    return t.kind != T_UNKNOWN && t.kind != T_NAMED && t.kind != T_PARAM;
}

Type Resolver::pointee(const Type &t) {
    Type r = t;
    for (int i = 0; i < 6; i++) {
        if (r.pointers) {
            r.pointers = r.dimensions = 0;
            r.ref = LVALUE_REF;
            return r;
        }
        if (r.kind != T_CLASS) {
            return r;
        }
        uint32_t name = ix.decls[r.symbol].name;
        if (r.arg_count && shared.pointer_classes.count(name)) {
            bool likely = r.likely;
            r = r.args[0];
            r.likely |= likely;
            r.pointers = 0;
            r.ref = LVALUE_REF;
            return r;
        }
        Type inner = call_operator(r, n_arrow);
        if (!usable(inner) && inner.kind != T_PARAM) {
            return inner;
        }
        r = inner;
    }
    return r;
}

Type Resolver::dereferenced(const Type &t) {
    Type r = t;
    r.ref = LVALUE_REF;
    if (r.pointers) {
        r.pointers--;
        r.dimensions -= r.dimensions != 0;
        return r;
    }
    if (r.kind == T_CLASS && r.arg_count && shared.pointer_classes.count(ix.decls[r.symbol].name)) {
        r = r.args[0];
        r.ref = LVALUE_REF;
        return r;
    }
    return call_operator(t, n_star);
}

// Of a container: something with a place, and as constant as the container.
Type Resolver::element_of(const Type &container, uint32_t arg) {
    Type r = container.args[arg];
    r.ref = LVALUE_REF;
    r.constant |= container.constant && !r.pointers;
    return r;
}

Type Resolver::element(const Type &t) {
    Type r = t;
    r.ref = LVALUE_REF;
    if (r.pointers) {
        r.pointers--;
        r.dimensions -= r.dimensions != 0;
        return r;
    }
    if (Holds held = held_by(r); held == HOLDS_ELEMENTS || held == HOLDS_PAIRS) {
        return element_of(t, held == HOLDS_PAIRS);
    }
    return call_operator(t, n_square);
}

Type Resolver::range_element(const Type &t) {
    if (Holds held = held_by(t); held == HOLDS_ELEMENTS) {
        return element_of(t, 0);
    } else if (held == HOLDS_PAIRS && shared.pair_class != NONE) {
        Type r;
        r.kind = T_CLASS;
        r.symbol = shared.pair_class;
        r.args = t.args;
        r.arg_count = 2;
        r.likely = t.likely;
        return r;
    }
    if (t.pointers == 1 && t.kind != T_CLASS) {
        Type r = t; // an array
        r.pointers = r.dimensions = 0;
        return r;
    }
    if (t.pointers) {
        Type r = t;
        r.pointers--;
        r.dimensions -= r.dimensions != 0;
        r.ref = LVALUE_REF;
        return r;
    }
    Type it = call_operator(t, n_begin);
    return usable(it) ? dereferenced(it) : it;
}

std::string Resolver::text(const Type &t) const {
    std::string s;
    switch (t.kind) {
    case T_CLASS:
        s = ix.full_name(t.symbol);
        break;
    case T_NAMESPACE:
        s = "namespace " + ix.scope_text(t.symbol);
        break;
    case T_PARAM:
        s = "<parameter " + std::string(ix.name(t.name)) + ">";
        break;
    case T_NAMED:
        s = "<unknown type " + std::string(ix.name(t.name)) + ">";
        break;
    case T_BUILTIN:
        s = "builtin";
        break;
    case T_FUNCTION:
        s = "function";
        break;
    case T_LAMBDA:
        s = "lambda";
        break;
    case T_NUMBER:
        s = "number";
        break;
    case T_AUTO:
        s = "auto";
        break;
    default:
        s = std::string("? (") + reason_names[t.why] + ")";
    }
    if (t.arg_count) {
        s += "<";
        for (int i = 0; i < t.arg_count; i++) {
            s += (i ? ", " : "") + text(t.args[i]);
        }
        s += ">";
    }
    return s + std::string(t.pointers, '*');
}

} // namespace refs

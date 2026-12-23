// Which symbols the name of a question stands for.
#include "refs/refs_data.h"
#include "refs/refs_engine.h"

#include <algorithm>

namespace refs {

// The name of the function for that of its body: "Foo" for "Foo_Implementation", "" for others.
std::string_view without_tail(std::string_view name) {
    std::string_view out;
    each_word(cbm_refs_body_tails, [&](std::string_view tail) {
        if (name.size() > tail.size() && name.ends_with(tail)) {
            out = name.substr(0, name.size() - tail.size());
        }
    });
    return out;
}

// "::A<int>::f()" as "A::f"
static std::string clean_name(std::string_view text) {
    std::string out;
    int angles = 0;
    for (char c : text) {
        if (c == '<' || c == '>') {
            angles += c == '<' ? 1 : -1;
        } else if (!angles && c == '(') {
            break;
        } else if (!angles && !isspace(static_cast<unsigned char>(c))) {
            out += c;
        }
    }
    out.erase(0, out.find_first_not_of(':'));
    return out;
}

// Behind the name of an operator: "(FArchive &, const FName &)" as {FArchive, FName}. Cuts them off.
static std::vector<std::string> split_parameters(std::string &name) {
    std::vector<std::string> out;
    size_t call = name.find("()"), open = name.find('(', call == name.npos ? 0 : call + 2);
    if (open == name.npos) {
        return out;
    }
    std::string word;
    for (char c : name.substr(open) + " ") {
        if (isalnum(static_cast<unsigned char>(c)) || c == '_') {
            word += c;
        } else if (!word.empty()) {
            if (word != "const") {
                out.push_back(word);
            }
            word.clear();
        }
    }
    name.resize(open);
    return out;
}

// The name of a question in its parts: "A::B", "f".
struct AskedName {
    std::string scope, last;
    std::vector<std::string> parameters; // only of operators: "operator<<(FName)" is one of thousands
    explicit AskedName(std::string_view text) {
        enum { WORD = 8 }; // length of "operator"
        size_t at = text.find("operator");
        bool is_operator = at != text.npos && (!at || text[at - 1] == ':') && at + WORD < text.size() &&
                           !isalnum(static_cast<unsigned char>(text[at + WORD])) && text[at + WORD] != '_';
        std::string full = clean_name(is_operator ? text.substr(0, at) : text);
        size_t cut = full.rfind("::");
        scope = cut == full.npos ? "" : full.substr(0, cut);
        last = cut == full.npos ? full : full.substr(cut + 2);
        if (is_operator) {
            last = text.substr(at);
            parameters = split_parameters(last);
            last.erase(last.find_last_not_of(" \t") + 1);
            size_t sign = last.find_first_not_of(" \t", WORD);
            if (sign != last.npos && !isalpha(static_cast<unsigned char>(last[sign]))) { // "operator =="
                last.erase(WORD, sign - WORD);
            }
        }
    }
};

void Engine::finish(Target &t) {
    Resolver &r = resolver();
    std::string_view name = ix.name(t.name);
    if (t.generated) {
        return;
    }
    for (uint32_t s : t.symbols) {
        if (ix.decls[s].flags & CBM_SYMF_VIA_MACRO || ix.decls[s].kind == CBM_SYM_FIELD) {
            std::vector<uint32_t> more = r.made_names(s);
            t.made_names.insert(t.made_names.end(), more.begin(), more.end());
        }
    }
    for (uint32_t s : t.symbols) {
        if (!is_function_kind(ix.decls[s].kind)) {
            continue;
        }
        Function f = r.function(s);
        int least = f.known ? f.min_args : 0, most = f.known ? f.max_args : 0xFFFF;
        t.min_args = t.is_function ? std::min(t.min_args, least) : least;
        t.max_args = t.is_function ? std::max(t.max_args, most) : most;
        t.is_function = true;
    }
    if (!t.is_function) {
        return;
    }
    t.is_destructor = Resolver::is_destructor(name);
    t.is_operator = facts->sign_token(t.name) != 0;
    if (std::string_view written = without_tail(name); !written.empty()) {
        t.generated_caller = reflected(t.scope, written);
    }
    uint32_t cls = r.class_of_scope(t.scope, NONE);
    if (cls == NONE) {
        return;
    }
    t.is_constructor = ix.decls[cls].name == t.name;
    if (reflected(t.scope, name) != NONE) {
        t.wrapper = ix.find_name(cbm_refs_names.generated_start + std::string(name));
    }
    Resolver::Overridden above;
    for (uint32_t s : t.symbols) {
        const ni_decl_t &d = ix.decls[s];
        if (!is_function_kind(d.kind) || (d.flags & CBM_SYMF_STATIC) || r.is_repeated(s)) {
            continue;
        }
        t.is_virtual |= (d.flags & CBM_SYMF_VIRTUAL) != 0;
        t.sure &= r.try_hard([&] {
            above.clear();
            r.overridden(s, cls, above);
        });
        t.is_virtual |= !above.empty();
        for (auto &a : above) {
            t.above.insert(ix.decls[a.first].inner);
        }
    }
}

// The function `name` of a class, if the header tool writes its body: it is marked, and no source has the body.
uint32_t Engine::reflected(uint32_t scope, std::string_view name) const {
    uint32_t found = NONE, number = ix.find_name(name);
    if (number == NONE) {
        return NONE;
    }
    for (uint32_t s : ix.symbols_in(scope, number)) {
        const ni_decl_t &d = ix.decls[s];
        if (!is_function_kind(d.kind) || (d.flags & CBM_SYMF_MIRROR)) {
            continue;
        }
        if (d.body_token != NONE) {
            return NONE;
        }
        found = d.flags & CBM_SYMF_REFLECTED ? s : found;
    }
    return found;
}

// Classes with this name, and those that an alias of this name stands for.
std::vector<uint32_t> Engine::classes_named(const std::string &scope) {
    std::vector<uint32_t> out;
    size_t cut = scope.rfind("::");
    std::string around = cut == scope.npos ? "" : scope.substr(0, cut);
    uint32_t name = ix.find_name(cut == scope.npos ? scope : scope.substr(cut + 2));
    if (name == NONE) {
        return out;
    }
    Resolver &r = resolver();
    for (uint32_t s : ix.symbols_named(name)) {
        const ni_decl_t &d = ix.decls[s];
        if ((d.flags & (CBM_SYMF_FORWARD | CBM_SYMF_MIRROR)) || !(ix.file_marks[d.file] & FILE_CPP)) {
            continue;
        }
        std::string there = around.empty() ? "" : ix.scope_text(d.scope);
        if (there != around && !there.ends_with("::" + around)) {
            continue;
        }
        uint32_t cls = is_class_kind(d.kind) ? s : uint32_t(NONE);
        if (d.kind == CBM_SYM_ALIAS || d.kind == CBM_SYM_DELEGATE) {
            r.try_hard([&] { cls = r.class_behind(s); });
        }
        if (cls != NONE && std::find(out.begin(), out.end(), cls) == out.end()) {
            out.push_back(cls);
        }
    }
    return out;
}

// Symbols of this name in the scope that is written, or in any if none is.
std::vector<Target> Engine::find_here(const std::string &scope, uint32_t name, const Filter &filter) {
    std::vector<Target> out;
    std::unordered_map<uint32_t, size_t> known; // by same_symbol()
    std::vector<uint32_t> found;
    for (uint32_t s : ix.symbols_named(name)) {
        const ni_decl_t &d = ix.decls[s];
        bool macro = d.kind == CBM_SYM_MACRO;
        if ((d.flags & CBM_SYMF_MIRROR) || !filter.takes(d) || !(ix.file_marks[d.file] & FILE_CPP)) {
            continue;
        }
        if (!scope.empty()) {
            std::string there = macro ? "" : ix.scope_text(d.scope);
            if (there != scope && !there.ends_with("::" + scope)) {
                continue;
            }
        }
        auto it = known.emplace(same_symbol(s), out.size());
        if (it.second) {
            out.emplace_back();
            out.back().name = name;
            out.back().scope = d.scope;
            out.back().is_macro = macro;
            out.back().sort = sort_of(d.kind);
        }
        found.push_back(s);
    }
    // Whoever names one file or kind means the whole symbol: its definition may be elsewhere.
    for (uint32_t s : ix.symbols_named(name)) {
        const ni_decl_t &d = ix.decls[s];
        if (!(d.flags & CBM_SYMF_MIRROR) && (ix.file_marks[d.file] & FILE_CPP) && !known.empty()) {
            auto it = known.find(same_symbol(s));
            if (it != known.end()) {
                out[it->second].symbols.push_back(s);
            }
        }
    }
    return out;
}

// "ACharacter::GetWorld", "FMath::Min", "FVector::Size", "FString::Len": the class has the name from a base class, or
// is only another name itself.
// Returns the classes that have no such member.
std::vector<uint32_t> Engine::find_inherited(const std::string &scope, uint32_t name, const Filter &filter,
                                             std::vector<Target> &out) {
    Resolver &r = resolver();
    std::vector<uint32_t> without;
    size_t cut = scope.rfind("::");
    bool constructor = name == ix.find_name(cut == scope.npos ? scope : scope.substr(cut + 2)); // "FVector::FVector"
    auto class_name = [&](const Target &t) { return t.as_class == NONE ? uint32_t(NONE) : ix.decls[t.as_class].name; };
    for (uint32_t cls : classes_named(scope)) {
        uint32_t real = r.real_class(cls), member = name;
        if (name != NONE && Resolver::is_destructor(ix.name(name))) {
            member = ix.find_name("~" + std::string(ix.name(ix.decls[real].name)));
        } else if (constructor) {
            member = ix.decls[real].name;
        }
        const ni_decl_t &there = ix.decls[cls];
        auto belongs = [&](uint32_t s) { // another program can have an FMath of its own
            const ni_decl_t &d = ix.decls[s];
            return d.parent == cls || d.file == there.file ||
                   ((d.marks & CBM_PLACE_QUALIFIED) && r.sees(d.file, there.file));
        };
        bool has_own = cls == real && std::any_of(out.begin(), out.end(), [&](const Target &t) {
                           return !t.is_macro && t.scope == there.inner &&
                                  std::any_of(t.symbols.begin(), t.symbols.end(), belongs);
                       });
        if (member == NONE || has_own) {
            continue;
        }
        uint32_t owner = NONE, found = NONE;
        r.try_hard([&] { found = r.member_of(cls, member, &owner); });
        if (found == NONE) {
            without.push_back(cls);
        }
        if (found == NONE || owner == NONE || !filter.takes(ix.decls[found])) {
            continue;
        }
        Target t = target_of(found);
        t.as_class = r.real_class(owner) != owner ? owner : uint32_t(NONE);
        if (std::none_of(out.begin(), out.end(), [&](const Target &o) {
                return o.scope == t.scope && o.name == t.name && class_name(o) == class_name(t) && !o.is_macro &&
                       same_symbol(o.symbols[0]) == same_symbol(t.symbols[0]);
            })) {
            out.push_back(std::move(t));
        }
    }
    return without;
}

// "FGuid::operator==" is mostly a friend: a free function next to the class that takes an FGuid.
void Engine::find_friends(std::vector<uint32_t> &classes, uint32_t name, const Filter &filter,
                          std::vector<Target> &out) {
    Resolver &r = resolver();
    std::unordered_set<uint32_t> found;
    for (Target &t : find_here("", name, filter)) {
        std::erase_if(t.symbols, [&](uint32_t s) {
            return ix.decls[s].kind != CBM_SYM_FUNCTION ||
                   std::none_of(classes.begin(), classes.end(), [&](uint32_t cls) {
                       uint32_t real = r.real_class(cls);
                       bool fits = ix.decls[s].file == ix.decls[real].file &&
                                   (r.has_parameters(s, {std::string(ix.name(ix.decls[cls].name))}) ||
                                    r.has_parameters(s, {std::string(ix.name(ix.decls[real].name))}));
                       if (fits) {
                           found.insert(cls);
                       }
                       return fits;
                   });
        });
        if (!t.symbols.empty()) {
            finish(t);
            t.only_these = true;
            out.push_back(std::move(t));
        }
    }
    std::erase_if(classes, [&](uint32_t cls) { return found.count(cls) != 0; });
}

// "OnClicked_Lambda" is made of the member OnClicked, whose name is a part of it. `whole_words`: only parts between
// "_", and only of members that a macro declares.
void Engine::find_made(const std::string &scope, uint32_t name, const Filter &filter, bool whole_words,
                       std::vector<Target> &out) {
    enum : size_t { SHORTEST = 2, LONGEST = 100, STEP = 8 };
    std::string_view text = ix.name(name);
    std::vector<uint32_t> members;
    for (size_t from = 0; from < text.size() && text.size() <= LONGEST; from++) {
        for (size_t len = SHORTEST; from + len <= text.size(); len++) {
            bool word = (!from || text[from - 1] == '_') && (from + len == text.size() || text[from + len] == '_');
            bool counts = len < text.size() && (word || !whole_words);
            uint32_t part = counts ? ix.find_name(text.substr(from, len)) : uint32_t(NONE);
            if (!(ix.kinds_of(part) & (1u << CBM_SYM_FIELD | 1u << CBM_SYM_METHOD))) {
                continue;
            }
            for (uint32_t s : ix.symbols_named(part)) {
                const ni_decl_t &d = ix.decls[s];
                bool there =
                    scope.empty() || ix.scope_text(d.scope) == scope || ix.scope_text(d.scope).ends_with("::" + scope);
                if (d.parent != NONE && ((d.flags & CBM_SYMF_VIA_MACRO) || (d.kind == CBM_SYM_FIELD && !whole_words)) &&
                    is_class_kind(ix.decls[d.parent].kind) && filter.takes(d) && there &&
                    (ix.file_marks[d.file] & FILE_CPP)) {
                    members.push_back(s);
                }
            }
        }
    }
    std::vector<char> fits(members.size());
    parallel(members.size(), STEP, [&](size_t from, size_t to, int thread) {
        for (size_t i = from; i < to; i++) {
            std::vector<uint32_t> made = resolver(thread).made_names(members[i]);
            fits[i] = std::find(made.begin(), made.end(), name) != made.end();
        }
    });
    std::unordered_set<uint32_t> known;
    for (size_t i = 0; i < members.size(); i++) {
        if (fits[i] && known.insert(same_symbol(members[i])).second) {
            out.push_back(target_of(members[i]));
        }
    }
}

// What only the header tool declares: AActor::StaticClass, IFoo::Execute_Bar, AFoo::ServerFoo_Implementation.
void Engine::find_generated(const std::string &scope, std::string_view name, std::vector<Target> &out) {
    bool of_class = name == cbm_refs_names.static_class || name == cbm_refs_names.static_struct;
    std::string_view written = name, start = cbm_refs_names.generated_start;
    if (written.starts_with(start)) {
        written.remove_prefix(start.size());
    } else if (std::string_view body = without_tail(name); !body.empty()) {
        written = body;
    }
    if (!of_class && written == name) {
        return;
    }
    for (uint32_t cls : classes_named(scope)) {
        const ni_decl_t &d = ix.decls[cls];
        if (!of_class) {
            if (uint32_t s = reflected(d.inner, written); s != NONE) {
                out.push_back(target_of(s));
            }
        } else if (d.flags & CBM_SYMF_REFLECTED) {
            Target t;
            t.name = ix.find_name(name);
            t.scope = d.inner;
            t.symbols = {cls};
            t.generated = true;
            if (t.name != NONE) {
                out.push_back(std::move(t));
            }
        }
    }
}

std::vector<Target> Engine::find(const char *text, const Filter &filter) {
    const AskedName asked(text);
    uint32_t name = ix.find_name(asked.last);
    std::vector<Target> out;
    classes_without = false;
    if (name != NONE) {
        out = find_here(asked.scope, name, filter);
        for (Target &t : out) {
            finish(t);
        }
    }
    if (asked.scope.empty() && name != NONE && !filter.line) { // another thing may have the name, too
        find_made(asked.scope, name, filter, !out.empty(), out);
    }
    if (!asked.scope.empty()) {
        std::vector<uint32_t> without = find_inherited(asked.scope, name, filter, out);
        bool is_sign = name != NONE && facts->sign_token(name);
        if (!without.empty() && is_sign && asked.parameters.empty()) {
            find_friends(without, name, filter, out);
        }
        classes_without = is_sign && std::any_of(without.begin(), without.end(), [&](uint32_t cls) {
                              const ni_decl_t &d = ix.decls[cls];
                              return d.body_token != NONE && !(ix.files[d.file].flags & CBM_FILEF_THIRD_PARTY);
                          });
        if (out.empty()) {
            find_generated(asked.scope, asked.last, out);
        }
        if (out.empty() && name != NONE) {
            find_made(asked.scope, name, filter, false, out);
        }
        // A class of the same name in a tool or in foreign code comes last.
        std::stable_partition(out.begin(), out.end(), [&](const Target &t) {
            uint32_t file = ix.decls[t.symbols[0]].file;
            return !(ix.file_marks[file] & (FILE_ASIDE | FILE_OTHER_PLATFORM | FILE_DIALECT)) &&
                   !(ix.files[file].flags & CBM_FILEF_THIRD_PARTY);
        });
    }
    if (!asked.parameters.empty()) {
        for (Target &t : out) {
            std::erase_if(t.symbols, [&](uint32_t s) { return !resolver().has_parameters(s, asked.parameters); });
            t.only_these = true;
        }
        std::erase_if(out, [](const Target &t) { return t.symbols.empty(); });
    }
    return out;
}

Target Engine::target_of(uint32_t symbol) {
    Target t;
    const ni_decl_t &own = ix.decls[symbol];
    t.name = own.name;
    t.scope = own.scope;
    t.is_macro = own.kind == CBM_SYM_MACRO;
    t.sort = sort_of(own.kind);
    for (uint32_t s : ix.symbols_in(own.scope, own.name)) {
        if (sort_of(ix.decls[s].kind) == t.sort && !(ix.decls[s].flags & CBM_SYMF_MIRROR) &&
            same_symbol(s) == same_symbol(symbol)) {
            t.symbols.push_back(s);
        }
    }
    if (t.symbols.empty()) {
        t.symbols.push_back(symbol);
    }
    finish(t);
    return t;
}

Target Engine::near_target(uint32_t symbol, uint32_t from) {
    Target t = target_of(symbol);
    Resolver &r = resolver();
    uint32_t own = ix.decls[symbol].file;
    std::erase_if(t.symbols, [&](uint32_t s) {
        uint32_t file = ix.decls[s].file;
        bool known = file == own || r.sees(file, own) || r.sees(own, file);
        bool hidden = from != NONE && file != own && (ix.file_marks[file] & FILE_HEADER) && !r.sees(from, file);
        return !known || hidden;
    });
    t.only_near = true;
    return t;
}

// The other names of a class: those of its aliases. Of third-party code only those outside of classes that mention
// the class or another alias of it: much of that code computes types with templates, and to work it all out takes
// seconds.
const std::vector<uint32_t> &Engine::aliases_of(uint32_t cls, bool foreign, uint64_t &unknown) {
    enum { STEP = 256 };
    auto key = [&](uint32_t s) { return uint64_t(ix.decls[s].scope) << 32 | ix.decls[s].name; };
    auto is_foreign = [&](uint32_t s) { return (ix.files[ix.decls[s].file].flags & CBM_FILEF_THIRD_PARTY) != 0; };
    if (!aliases_known) {
        std::vector<uint32_t> own;
        for (uint32_t s = 0; s < ix.head->symbols; s++) {
            const ni_decl_t &d = ix.decls[s];
            if (d.kind == CBM_SYM_ALIAS && !(d.flags & CBM_SYMF_MIRROR) && (ix.file_marks[d.file] & FILE_CPP)) {
                bool member = d.parent != NONE && is_class_kind(ix.decls[d.parent].kind);
                if (!is_foreign(s)) {
                    own.push_back(s);
                } else if (!member) {
                    foreign_aliases.push_back(s);
                }
            }
        }
        std::vector<uint32_t> classes(own.size(), NONE);
        std::vector<char> given_up(own.size());
        parallel(own.size(), STEP, [&](size_t from, size_t to, int thread) {
            Resolver &r = resolver(thread);
            for (size_t i = from; i < to; i++) {
                bool sure = r.try_hard([&] { classes[i] = r.class_behind(own[i]); });
                given_up[i] = !sure && !has_token(ix.decls[own[i]], K_TYPENAME);
            }
        });
        for (size_t i = 0; i < own.size(); i++) {
            if (classes[i] != NONE && ix.decls[classes[i]].name != ix.decls[own[i]].name) {
                aliases[key(classes[i])].push_back(ix.decls[own[i]].name);
            }
            if (given_up[i]) {
                unknown_aliases.push_back(own[i]);
            }
        }
        aliases_known = true;
    }
    std::vector<uint32_t> &names = aliases[key(cls)];
    if (is_foreign(cls) && foreign && !foreign_done.count(key(cls))) {
        std::vector<uint32_t> known = names;
        known.push_back(ix.decls[cls].name);
        for (size_t i = names.size(); i < known.size(); i++) {
            for (uint32_t s : foreign_aliases) {
                const ni_decl_t &d = ix.decls[s];
                if (std::find(known.begin(), known.end(), d.name) != known.end() || !has_name(d, known[i])) {
                    continue;
                }
                uint32_t behind = NONE;
                if (!resolver().try_hard([&] { behind = resolver().class_behind(s); }) && !has_token(d, K_TYPENAME)) {
                    unknown_aliases.push_back(s);
                }
                if (behind != NONE && key(behind) == key(cls)) {
                    known.push_back(d.name);
                    names.push_back(d.name);
                }
            }
        }
        foreign_done.insert(key(cls));
    }
    uint64_t possible = 0;
    for (uint32_t s : unknown_aliases) { // elsewhere it cannot be this class
        possible += resolver().sees(ix.decls[s].file, ix.decls[cls].file);
    }
    unknown = std::max(unknown, possible);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

// Does this token stand in the declaration?
bool Engine::has_token(const ni_decl_t &d, uint16_t token) const {
    const ni_file_t &f = ix.files[d.file];
    const uint16_t *tokens = ix.tokens + f.tokens;
    for (uint32_t i = d.decl_token; i < f.token_count && tokens[i] != ';' && tokens[i] != TK_LINE_END; i++) {
        if (tokens[i] == token) {
            return true;
        }
    }
    return false;
}

bool Engine::has_name(const ni_decl_t &d, uint32_t name) const {
    const ni_file_t &f = ix.files[d.file];
    const uint32_t *names = ix.local_names + f.names, *found = std::find(names, names + f.name_count, name);
    return found != names + f.name_count && has_token(d, uint16_t(CBM_FIRST_NAME + (found - names)));
}

} // namespace refs

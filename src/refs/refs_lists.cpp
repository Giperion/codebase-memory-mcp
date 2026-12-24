// Who writes a field without naming it: the braced lists of all files that know its class are looked at.
#include "refs/refs_asked.h"

#include <algorithm>

namespace refs {

namespace {
// The token in front of token i, which becomes its number; 0 if there is none. Lines of the preprocessor do not count:
// "#endif" can stand in front of a row of a table.
uint16_t step_back(const uint16_t *t, uint32_t &i) {
    auto starts_line = [](uint16_t c) {
        return c >= TK_DEFINE && c <= TK_ELIF && c != TK_MACRO_PARAMETERS && c != TK_PASTE;
    };
    while (i) {
        uint16_t before = t[--i];
        if (before == TK_LINE_END) {
            while (i && !starts_line(t[i])) {
                i--;
            }
        } else if (before != TK_ELSE_IF && before != TK_ENDIF) {
            return before;
        }
    }
    return 0;
}

// Can a list of values follow behind token i - 1? Bodies of functions and classes do not.
bool begins_values(const uint16_t *t, uint32_t i, uint32_t last_open) {
    uint16_t before = step_back(t, i);
    if (before >= CBM_FIRST_NAME) {
        uint16_t second = step_back(t, i);
        step_back(t, i);
        uint16_t fourth = step_back(t, i);
        bool type = (second >= K_CLASS && second <= K_ENUM) || second == K_NAMESPACE ||
                    (second == ':' && fourth >= K_CLASS && fourth <= K_ENUM); // enum class A : uint8 {
        return !type;
    }
    if (before == ')') { // (FType){1, 2}
        uint16_t outside = last_open ? t[last_open - 1] : uint16_t(0);
        return outside == '=' || outside == '(' || outside == ',' || outside == '{' || outside == '&' ||
               outside == K_RETURN;
    }
    if (before == ']') { // FType Name[2] {1, 2}, but no lambda
        uint16_t outside = last_open ? t[last_open - 1] : uint16_t(0);
        return outside >= CBM_FIRST_NAME || outside == ']';
    }
    return before == '(' || before == ',' || before == '{' || before == '[' || before == '=' || before == '>' ||
           before == '?' || before == ':' || before == K_RETURN || before == K_CO_RETURN || before == K_CO_YIELD;
}

} // namespace

void find_lists(const uint16_t *t, uint32_t count, uint32_t least, const std::vector<bool> &names,
                std::vector<uint32_t> &out) {
    struct Bracket {
        uint32_t open, commas;
        bool list;
    };
    std::vector<Bracket> stack;
    uint32_t last_open = 0; // of the pair that was closed last
    size_t outside = 0;     // of a macro's text: its brackets need not fit
    auto is_class = [&](uint16_t token) { return token >= CBM_FIRST_NAME && names[token - CBM_FIRST_NAME]; };
    for (uint32_t i = 0; i < count; i++) {
        uint16_t c = t[i];
        if (c >= CBM_FIRST_NAME) {
            continue;
        }
        if (c == '{') {
            stack.push_back({i, 0, begins_values(t, i, last_open)});
        } else if (c == '(' || c == '[') {
            bool list = c == '(' && i && !names.empty() &&
                        (is_class(t[i - 1]) || t[i - 1] == '>' || (i > 1 && is_class(t[i - 2])));
            stack.push_back({i, 0, list});
        } else if (c == ',') {
            if (!stack.empty()) {
                stack.back().commas++;
            }
        } else if (c == ';' || (c >= K_RETURN && c <= K_CATCH)) {
            if (!stack.empty()) {
                stack.back().list = false;
            }
        } else if (c == ')' || c == ']' || c == '}') {
            uint16_t open = c == ')' ? '(' : c == ']' ? '[' : '{';
            size_t n = stack.size();
            while (n > outside && t[stack[n - 1].open] != open) {
                n--;
            }
            if (n <= outside) {
                continue;
            }
            const Bracket b = stack[n - 1];
            stack.resize(n - 1);
            last_open = b.open;
            uint16_t first = t[b.open + 1];
            uint32_t values = b.open + 1 == i ? 0 : b.commas + (t[i - 1] != ',');
            if (b.list && values >= least && values && first != '.' && t[i + 1] != TK_ARROW) {
                out.push_back(b.open);
            }
        } else if (c >= TK_INCLUDE && c <= TK_ELIF && c != TK_MACRO_PARAMETERS && c != TK_PASTE) {
            while (i + 1 < count && t[i] != TK_LINE_END) {
                i++;
            }
        } else if (c == TK_DEFINE) {
            outside = stack.size();
        } else if (c == TK_LINE_END && stack.size() >= outside) {
            if (outside) {
                stack.resize(outside);
            }
            outside = 0;
        }
    }
}

// The fewest values that a list needs to reach the field.
static uint32_t values_before(const Layout &all, uint32_t field, bool &found) {
    uint32_t count = 0;
    for (const Part &p : all.parts) {
        count++;
        if (p.field == field) {
            found = true;
            return count;
        }
        if (!p.parts.empty()) {
            Layout inner;
            inner.parts = p.parts;
            inner.one_of = p.one_of;
            values_before(inner, field, found);
            if (found) {
                return count; // it can be in braces of its own
            }
        }
        if (all.one_of) {
            break;
        }
    }
    return 0;
}

static bool stands_in(const std::vector<Part> &parts, uint32_t field) {
    return std::any_of(parts.begin(), parts.end(),
                       [&](const Part &p) { return p.field == field || stands_in(p.parts, field); });
}

bool Engine::fills_by_position(const Target &t, uint32_t &values, bool *unknown) {
    Resolver &r = resolver();
    values = 0;
    for (uint32_t s : t.is_macro || t.generated ? std::vector<uint32_t>() : t.symbols) {
        const ni_decl_t &d = ix.decls[s];
        if (d.kind != CBM_SYM_FIELD || d.parent == NONE || (d.flags & CBM_SYMF_STATIC)) {
            continue;
        }
        bool plain = false, known = r.try_hard([&] {
            bool found = false;
            const Layout &all = r.layout(d.parent);
            uint32_t least = values_before(all, s, found);
            values = found ? least : values;
            plain = all.unread || (all.plain && !stands_in(all.parts, s)); // in a branch that is switched off
        });
        if (unknown) {
            *unknown |= plain || !known;
        }
    }
    return values != 0;
}

void Engine::look_at_lists(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts) {
    enum { FILES = 4 };
    std::vector<uint32_t> classes, names;
    std::vector<uint32_t> fields; // all of them, sorted
    uint32_t least = NONE;
    for (const Target &t : asked.targets) {
        uint32_t values;
        if (!fills_by_position(t, values)) {
            continue;
        }
        least = std::min(least, values);
        for (uint32_t s : t.symbols) {
            uint32_t cls = ix.decls[s].parent;
            uint64_t ignored = 0;
            const std::vector<uint32_t> &more = aliases_of(cls, false, ignored);
            classes.push_back(cls);
            fields.push_back(s);
            names.push_back(ix.decls[cls].name);
            names.insert(names.end(), more.begin(), more.end());
        }
    }
    if (classes.empty()) {
        return;
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    uint32_t end = std::min(limits.end_file, ix.head->files);
    parallel(end - std::min(end, limits.first_file), FILES, [&](size_t from, size_t to, int thread) {
        Resolver &r = resolver(thread);
        Worker &w = workers[size_t(thread)];
        r.any_overload = any_overload;
        for (size_t i = from; i < to; i++) {
            uint32_t file = limits.first_file + uint32_t(i);
            if ((ix.file_marks[file] & FILE_CPP) && !is_over(limits, w, parts[size_t(thread)])) {
                look_at_lists_of(file, classes, names, least, asked, limits, w, parts[size_t(thread)]);
            }
        }
    });
}

// Does the file know a class with the name of one of these? Then it means that.
bool Engine::knows_another(uint32_t file, const std::vector<uint32_t> &classes, Resolver &r) const {
    return std::any_of(classes.begin(), classes.end(), [&](uint32_t cls) {
        Range all = ix.symbols_named(ix.decls[cls].name);
        return std::any_of(all.begin(), all.end(), [&](uint32_t s) {
            const ni_decl_t &d = ix.decls[s];
            return is_type_kind(d.kind) && !(d.flags & CBM_SYMF_FORWARD) && r.knows(file, d.file);
        });
    });
}

void Engine::look_at_lists_of(uint32_t file, const std::vector<uint32_t> &classes, const std::vector<uint32_t> &names,
                              uint32_t least, const Asked &asked, const Limits &limits, Worker &w, Answer &out) {
    Resolver &r = *w.resolver;
    const ni_file_t &f = ix.files[file];
    const uint32_t *own = ix.local_names + f.names;
    // "Foo.inl" and the parts of a unity file see the class only where somebody includes them: likely at best.
    bool sees_class =
        std::any_of(classes.begin(), classes.end(), [&](uint32_t cls) { return r.may_know(file, ix.decls[cls].file); });
    std::vector<bool> known; // by the number of the name in the file; empty: it names none of them
    for (uint32_t name : names) {
        Range with = ix.files_with(name);
        if (std::binary_search(with.first, with.last, file)) {
            known.resize(f.name_count + 1);
            known[size_t(std::find(own, own + f.name_count, name) - own)] = true;
        }
    }
    if (!sees_class && (known.empty() || knows_another(file, classes, r))) {
        return;
    }
    w.tokens.clear();
    find_lists(ix.tokens + f.tokens, f.token_count, least, known, w.tokens);
    std::vector<Filled> filled;
    for (uint32_t token : w.tokens) {
        if (is_over(limits, w, out)) {
            return;
        }
        uint32_t around = r.enclosing(file, token);
        r.load(file, token, around, w.body);
        Use list = r.filled_fields(w.body, token, filled);
        if (list.kind == USE_UNKNOWN) { // a type with another name, which the index does not have, is not this one
            out.unknown_lists += !known.empty() || list.made == NONE;
            continue;
        }
        for (const Filled &one : filled) {
            Use use;
            use.kind = USE_VALUE;
            use.decided = use.by_position = true;
            use.likely = one.likely || !sees_class;
            use.symbol = one.field;
            use.owner = one.owner;
            int target = asked.with_symbol(use, r);
            if (target >= 0) {
                out.places.push_back({file, one.token, around, target, CBM_REF_EXACT, use});
                out.count(out.places.back());
            }
        }
    }
}

} // namespace refs

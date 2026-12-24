// Macros: which preprocessor branches count in an editor build for Windows, and what a call expands to.
#include "refs/refs_shared.h"

#include "refs/refs_data.h"

#include <algorithm>
#include <climits>

namespace refs {

// ---- conditions ----

enum { NO = 0, YES = 1, MAYBE = -1 };

// "#ifndef NAME", "#define NAME ...": only if nobody else has a definition.
bool Resolver::is_default(uint32_t macro) const {
    const ni_decl_t &s = ix.decls[macro];
    View v = file_view(s.file);
    uint32_t i = s.name_token;
    return i >= 4 && v.t[i - 1] == TK_DEFINE && v.t[i - 2] == TK_LINE_END && v.t[i - 3] == v.t[i] &&
           v.t[i - 4] == TK_IFNDEF;
}

// 0, 1 or MAYBE: of "#define NAME 1", if all definitions agree. The rough answer takes all definitions, the other one
// only those in branches that count by the rough answers: so nothing can ask for itself.
int Resolver::macro_value(uint32_t name, int level, bool rough) {
    enum { DEEPEST = 4 };
    auto it = shared.values.find(name);
    if (it != shared.values.end()) {
        return it->second;
    }
    if (name == NONE || level > DEEPEST || !shared.is_macro(name)) {
        return MAYBE;
    }
    bool stored = !level && !rough;
    if (const int8_t *known = stored ? shared.macro_values.find(name) : nullptr) {
        return *known;
    }
    std::vector<uint32_t> all;
    bool defaults = true;
    for (uint32_t s : group(0, name)) {
        const ni_decl_t &sym = ix.decls[s];
        uint8_t marks = ix.file_marks[sym.file];
        if (sym.kind == CBM_SYM_MACRO && !(marks & FILE_OTHER_PLATFORM) &&
            (rough || (!(marks & (FILE_DIALECT | FILE_ASIDE)) && !is_inactive(sym.file, sym.name_token, true)))) {
            all.push_back(s);
            defaults &= is_default(s);
        }
    }
    int value = MAYBE;
    bool first = true;
    for (uint32_t s : all) {
        if (!rough && !defaults && is_default(s)) {
            continue;
        }
        const ni_decl_t &sym = ix.decls[s];
        View v = file_view(sym.file);
        uint32_t i = sym.name_token + 1;
        int own = v.at(i + 1) == TK_LINE_END || (v.at(i) == '(' && v.at(i + 2) == ')') ? MAYBE : 2;
        i += v.at(i) == '(';
        if (own == MAYBE) {
            own = v.at(i) == TK_ZERO                  ? NO
                  : v.at(i) == TK_ONE                 ? YES
                  : v.is_name(i) && v.name(i) != name ? macro_value(v.name(i), level + 1, rough)
                                                      : MAYBE;
        }
        own = own == 2 ? int(MAYBE) : own;
        value = first || own == value ? own : int(MAYBE);
        first = false;
        if (value == MAYBE) {
            break;
        }
    }
    if (stored) {
        shared.macro_values.store(name, int8_t(value));
    }
    return value;
}

namespace {
struct Condition {
    const View &v;
    uint32_t i;
    template <class F> int primary(F &value) {
        uint16_t t = v.at(i);
        if (t == '!') {
            i++;
            int x = primary(value);
            return x == MAYBE ? int(MAYBE) : !x;
        }
        if (t == '(') {
            i++;
            int x = any(value);
            i += v.at(i) == ')';
            return x;
        }
        i += t != TK_LINE_END && t != TK_END;
        if (t == TK_ZERO || t == K_FALSE) {
            return NO;
        }
        if (t == TK_ONE || t == K_TRUE) {
            return YES;
        }
        if (t < CBM_FIRST_NAME) {
            return MAYBE;
        }
        uint32_t name = v.name(i - 1);
        bool parens = v.at(i) == '(';
        int x = value(name, parens || v.is_name(i) ? v.name(i + parens) : uint32_t(NONE));
        if (parens || v.is_name(i)) {
            for (uint32_t depth = 0; v.at(i) != TK_LINE_END && v.at(i) != TK_END;) {
                depth += v.at(i) == '(';
                depth -= v.at(i) == ')';
                i++;
                if (!depth) {
                    break;
                }
            }
        }
        return x;
    }
    template <class F> int all(F &value) {
        int x = compare(value);
        while (v.at(i) == TK_AND) {
            i++;
            int y = compare(value);
            x = x == NO || y == NO ? NO : x == YES && y == YES ? YES : MAYBE;
        }
        return x;
    }
    template <class F> int compare(F &value) {
        int x = primary(value);
        while (v.at(i) != TK_AND && v.at(i) != TK_OR && v.at(i) != ')' && v.at(i) != TK_LINE_END && v.at(i) != TK_END) {
            i++; // "== 2", "> 3"
            primary(value);
            x = MAYBE;
        }
        return x;
    }
    template <class F> int any(F &value) {
        int x = all(value);
        while (v.at(i) == TK_OR) {
            i++;
            int y = all(value);
            x = x == YES || y == YES ? YES : x == NO && y == NO ? NO : MAYBE;
        }
        return x;
    }
};
} // namespace

const std::vector<std::pair<uint32_t, uint32_t>> &Resolver::inactive_ranges(uint32_t file, bool rough) {
    if (const auto *known = shared.inactive[rough].find(file)) {
        return *known;
    }
    std::vector<std::pair<uint32_t, uint32_t>> out, unclear;
    View v = file_view(file);
    struct Frame {
        int taken; // has an earlier branch been taken
        uint32_t start;
        bool off, unclear;
    };
    std::vector<Frame> frames;
    auto value = [&](uint32_t name, uint32_t argument) {
        if (name == shared.n_defined) {
            auto it = shared.values.find(argument);
            if (it != shared.values.end()) {
                return it->second;
            }
            return argument != NONE && !shared.is_macro(argument) && ix.symbols_named(argument).empty() ? int(NO)
                                                                                                        : int(MAYBE);
        }
        return argument == NONE ? macro_value(name, 0, rough) : int(MAYBE);
    };
    std::vector<uint32_t> lines;
    find_tokens(v.t, v.count, TK_IF, TK_ENDIF, lines);
    for (uint32_t i : lines) {
        uint16_t t = v.t[i];
        if (t == TK_IF || t == TK_IFDEF || t == TK_IFNDEF) {
            int x = MAYBE;
            bool guard = false;
            if (t == TK_IF) {
                Condition c = {v, i + 1};
                x = c.any(value);
            } else {
                auto it = shared.values.find(v.name(i + 1));
                x = it != shared.values.end() ? it->second : MAYBE;
                x = x != MAYBE && t == TK_IFNDEF ? !x : x;
                if (v.at(i + 3) == TK_DEFINE) {
                    x = MAYBE; // an include guard or a default
                    guard = true;
                }
            }
            frames.push_back({x, i, x == NO, x == MAYBE && !guard});
            continue;
        }
        if (frames.empty()) {
            continue;
        }
        Frame &f = frames.back();
        if (f.off) {
            out.push_back({f.start, i});
        } else if (f.unclear) {
            unclear.push_back({f.start, i});
        }
        if (t == TK_ENDIF) {
            frames.pop_back();
            continue;
        }
        int x = YES;
        if (t == TK_ELIF) {
            Condition c = {v, i + 1};
            x = c.any(value);
        }
        f.off = f.taken == YES || x == NO;
        f.unclear = f.taken == MAYBE || x == MAYBE;
        f.taken = f.taken == YES || x == YES ? int(YES) : f.taken == MAYBE || x == MAYBE ? int(MAYBE) : int(NO);
        f.start = i;
    }
    if (!rough) {
        shared.unclear.store(file, std::move(unclear));
    }
    return *shared.inactive[rough].store(file, std::move(out));
}

static bool is_in_branch(const std::vector<std::pair<uint32_t, uint32_t>> &all, uint32_t token, uint32_t within) {
    return std::any_of(all.begin(), all.end(), [&](const auto &r) {
        return r.first <= token && token < r.second && !(r.first <= within && within < r.second);
    });
}

bool Resolver::is_inactive(uint32_t file, uint32_t token, bool rough, uint32_t within) {
    return is_in_branch(inactive_ranges(file, rough), token, within);
}

bool Resolver::is_unclear(uint32_t file, uint32_t token, uint32_t within) {
    inactive_ranges(file);
    const auto *all = shared.unclear.find(file);
    return all && is_in_branch(*all, token, within);
}

// "FORCEINLINE" and others like it are one token, as if they were keywords.
Use Resolver::resolve_keyword(uint32_t file, uint32_t token, uint32_t wanted) {
    Use use;
    if (!source.load(ix, file)) {
        use.kind = USE_UNKNOWN;
        use.why = WHY_SOURCE;
        return use;
    }
    const char *at = source.at(token), *end = at;
    while (isalnum(static_cast<unsigned char>(*end)) || *end == '_') {
        end++;
    }
    uint32_t name = ix.find_name({at, size_t(end - at)});
    uint32_t around = enclosing(file, token);
    bool declared = around != NONE && ix.decls[around].name_token == token; // "#define FORCEINLINE"
    if (!shared.is_macro(name) || (wanted != NONE && name != wanted) || declared) {
        return use;
    }
    uint32_t macro = macro_definition(name, file);
    if (macro != NONE) {
        use.kind = USE_MACRO;
        use.symbol = macro;
        use.decided = true;
        use.called = file_view(file).at(token + 1) == '(' && takes_arguments(macro);
        use.likely = !knows_macro(macro, file);
    }
    return use;
}

// ---- expansion ----

// The one that counts at a place in the file: from an included header, or from the core, which every file gets. One
// that a condition switches off, or that "#undef" ends, is still better than one that the file does not know. NONE: it
// knows none.
uint32_t Resolver::macro_definition(uint32_t name, uint32_t file, bool *ambiguous) {
    Range all = group(0, name);
    CachedChoice &c = choice(all, file, WANT_MACRO);
    if (c.first == all.first && c.file == file && c.want == WANT_MACRO) {
        if (ambiguous) {
            *ambiguous = c.ambiguous;
        }
        return c.symbol;
    }
    uint32_t best = NONE;
    bool tie = false;
    int best_score = INT_MIN;
    uint8_t own = ix.file_marks[file];
    bool any_known = false;
    for (uint32_t s : all) {
        any_known |= ix.decls[s].kind == CBM_SYM_MACRO && knows(file, ix.decls[s].file);
    }
    if (!any_known && (shared.values.count(name) || shared.predefined.count(name))) {
        all.last = all.first; // the compiler or the build defines it
    }
    for (uint32_t s : all) {
        const ni_decl_t &sym = ix.decls[s];
        uint8_t marks = ix.file_marks[sym.file];
        if (sym.kind != CBM_SYM_MACRO || (sym.file != file && !(marks & FILE_HEADER)) ||
            ((marks & FILE_DIALECT) && !(own & FILE_DIALECT))) {
            continue;
        }
        bool general = is_default(s); // the special ones come first: "Clang/...", "Windows/..."
        if (any_known ? !knows(file, sym.file) : !is_around(file, sym.file)) {
            continue;
        }
        int score = common_folders(ix.path(sym.file), ix.path(file)) * 4 - (general ? 300 : 0) -
                    (marks & FILE_ASIDE && !(own & FILE_ASIDE) ? 500 : 0) -
                    (is_inactive(sym.file, sym.name_token) ? 8000 : 0);
        if (sym.file == file) {
            score += 4000;
        } else {
            score += (sees(file, sym.file) ? !general : 0) - (marks & FILE_OTHER_PLATFORM ? 6000 : 0);
        }
        tie = score == best_score ? tie || ix.decls[best].file != sym.file : tie && score < best_score;
        if (score > best_score) {
            best_score = score;
            best = s;
        }
    }
    c = {all.first, file, WANT_MACRO, best, tie};
    if (ambiguous) {
        *ambiguous = tie;
    }
    return best;
}

bool Resolver::takes_arguments(uint32_t macro) const {
    return file_view(ix.decls[macro].file).at(ix.decls[macro].name_token + 1) == TK_MACRO_PARAMETERS;
}

template <class F> uint32_t Resolver::judge_parameters(uint32_t macro, bool all, F fits) {
    enum { MOST = 32 };
    const ni_decl_t &def = ix.decls[macro];
    View v = file_view(def.file);
    uint32_t i = def.name_token + 1, good = 0, bad = 0;
    if (!takes_arguments(macro)) {
        return 0;
    }
    if (std::find(macros.begin(), macros.end(), macro) != macros.end()) { // of two files, each names the other one
        macro_circle = true;
        return 0;
    }
    macros.push_back(macro);
    std::vector<uint32_t> parameters;
    for (i += 2; i < v.count && v.t[i] != ')' && v.t[i] != TK_LINE_END; i++) {
        if (v.is_name(i) || (v.t[i] == TK_ELLIPSIS && !v.is_name(i - 1))) {
            parameters.push_back(v.is_name(i) ? v.name(i) : shared.n_va_args);
        }
    }
    struct Call { // of another macro
        uint32_t argument, macro;
    };
    std::vector<Call> calls;
    for (i++; i < v.count && v.t[i] != TK_LINE_END; i++) {
        uint16_t t = v.t[i], before = v.t[i - 1];
        if (t == '(' || t == '[') {
            bool other = t == '(' && v.name(i - 1) != def.name && shared.is_macro(v.name(i - 1));
            calls.push_back({0, other ? macro_definition(v.name(i - 1), def.file) : uint32_t(NONE)});
        } else if ((t == ')' || t == ']') && !calls.empty()) {
            calls.pop_back();
        } else if (t == ',' && !calls.empty()) {
            calls.back().argument++;
        }
        size_t k = size_t(std::find(parameters.begin(), parameters.end(), v.name(i)) - parameters.begin());
        if (!v.is_name(i) || k >= std::min<size_t>(parameters.size(), MOST)) {
            continue;
        }
        before = all ? before : v.t[path_start(v, i) - 1]; // OTHER(this->param)
        bool passed = (before == '(' || before == ',') && !calls.empty() && calls.back().argument < MOST;
        bool alone = v.t[i + 1] == ',' || v.t[i + 1] == ')';
        bool fit = fits(v, i, passed && (alone || !all) ? calls.back().macro : uint32_t(NONE),
                        passed ? calls.back().argument : 0);
        (fit ? good : bad) |= 1u << k;
    }
    macros.pop_back();
    return all ? good & ~bad : good;
}

uint32_t Resolver::member_parameters(uint32_t macro) {
    if (const uint32_t *known = shared.member_parameters.find(macro)) {
        return *known;
    }
    uint32_t found = judge_parameters(macro, false, [&](const View &v, uint32_t i, uint32_t called, uint32_t argument) {
        uint16_t before = v.t[i - 1];
        return before == '.' || before == TK_ARROW || before == TK_SCOPE ||
               (called != NONE && (member_parameters(called) >> argument & 1));
    });
    bool sound = !macro_circle;
    macro_circle &= !macros.empty();
    return sound ? *shared.member_parameters.store(macro, found) : found;
}

uint32_t Resolver::text_parameters(uint32_t macro) {
    if (const uint32_t *known = shared.text_parameters.find(macro)) {
        return *known;
    }
    uint32_t found = judge_parameters(macro, true, [&](const View &v, uint32_t i, uint32_t called, uint32_t argument) {
        return v.t[i - 1] == '#' || (called != NONE && (text_parameters(called) >> argument & 1));
    });
    bool sound = !macro_circle;
    macro_circle &= !macros.empty();
    return sound ? *shared.text_parameters.store(macro, found) : found;
}

// The parameters of a macro that its text assigns to.
uint32_t Resolver::written_parameters(uint32_t macro) {
    if (const uint32_t *known = shared.written_parameters.find(macro)) {
        return *known;
    }
    View text = file_view(ix.decls[macro].file);
    uint32_t begin = takes_arguments(macro) ? skip_group(text, ix.decls[macro].name_token + 2) + 1 : 0;
    uint32_t found = judge_parameters(macro, false, [&](const View &v, uint32_t i, uint32_t called, uint32_t argument) {
        uint16_t before = v.t[path_start(v, i) - 1], next = v.at(i + 1);
        if (called != NONE && (next == ',' || next == ')')) {
            return (written_parameters(called) >> argument & 1) != 0;
        }
        bool declares = before >= CBM_FIRST_NAME || before == '>' || before == '*' || before == '&' || before == '[' ||
                        before == TK_PASTE || (before >= K_VOID && before <= K_VOLATILE); // "int Name = 0"
        return !declares && is_assigned(v, i, begin);
    });
    bool sound = !macro_circle;
    macro_circle &= !macros.empty();
    return sound ? *shared.written_parameters.store(macro, found) : found;
}

uint32_t Resolver::macro_around(Body &b, uint32_t i, uint32_t &argument, uint32_t &open) {
    const View &v = b.view;
    open = bracket_around(v, i, argument);
    if (open == NONE || v.t[open] != '(') {
        open = 0;
        return NONE;
    }
    bool here = open && v.is_name(open - 1) && macro_here(v.name(open - 1), b.file);
    return here ? macro_definition(v.name(open - 1), b.file) : uint32_t(NONE);
}

// Is the name at i the start of an argument that ends up behind "." or "->"?
bool Resolver::is_member_argument(Body &b, uint32_t i) {
    enum { MOST = 32 };
    uint32_t argument, open, macro = macro_around(b, i, argument, open);
    return macro != NONE && argument < MOST && (member_parameters(macro) >> argument & 1);
}

bool Resolver::is_text_argument(Body &b, uint32_t i) {
    enum { MOST = 32, LEVELS = 6 };
    for (uint32_t level = 0, argument, open = i; level < LEVELS && open; level++) {
        uint32_t macro = macro_around(b, open, argument, open);
        if (macro != NONE && argument < MOST && (text_parameters(macro) >> argument & 1)) {
            return true;
        }
    }
    return false;
}

bool Resolver::reaches_macro(uint32_t macro, uint32_t file) {
    uint32_t there = ix.decls[macro].file;
    return !is_inactive(there, ix.decls[macro].name_token) && knows_macro(macro, file);
}

bool Resolver::is_core(std::string_view path) {
    return path.starts_with(cbm_refs_core_folder);
}

bool Resolver::macro_here(uint32_t name, uint32_t file, bool sure) {
    if (!shared.is_macro(name)) {
        return false;
    }
    uint32_t s = macro_definition(name, file);
    return s != NONE && (reaches_macro(s, file) ||
                         (!sure && is_caps(ix.name(name)) && !is_inactive(ix.decls[s].file, ix.decls[s].name_token)));
}

// Appends what the macro at token i of `in` becomes. Returns the index behind the call, or i if nothing was done.
// `from`: the file of the macro that `in` comes from; it may know more macros than the file with the call.
size_t Resolver::expand(const std::vector<Token> &in, size_t i, uint32_t file, uint32_t from, std::vector<Token> &out,
                        int level) {
    enum { DEEPEST = 8, LONGEST = 20000 };
    uint32_t name = in[i].name;
    if (level > DEEPEST || out.size() > LONGEST || !shared.is_macro(name)) {
        if (out.size() > LONGEST) {
            hit_limit();
        }
        return i;
    }
    auto meant = meant_macros.find(name);
    uint32_t s = meant != meant_macros.end() ? meant->second : macro_definition(name, file);
    s = s == NONE && in[i].origin == NONE && from != file ? macro_definition(name, from) : s;
    if (s == NONE) {
        return i;
    }
    const ni_decl_t &def = ix.decls[s];
    View v = file_view(def.file);
    uint32_t p = def.name_token + 1;
    std::vector<uint32_t> parameters;
    bool endless = false, call = v.at(p) == TK_MACRO_PARAMETERS;
    if (call) {
        if (i + 1 >= in.size() || in[i + 1].token != '(') {
            return i;
        }
        for (p += 2; p < v.count && v.t[p] != ')' && v.t[p] != TK_LINE_END; p++) {
            if (v.is_name(p)) {
                parameters.push_back(v.name(p));
            } else if (v.t[p] == TK_ELLIPSIS) {
                endless = true;
                if (v.t[p - 1] == ',' || v.t[p - 1] == '(') {
                    parameters.push_back(shared.n_va_args);
                }
            }
        }
        p++;
    }
    std::vector<std::vector<Token>> args(1);
    size_t behind = i + 1;
    if (call) {
        int depth = 0;
        for (size_t k = i + 1; k < in.size(); k++) {
            uint16_t t = in[k].token;
            depth += t == '(' || t == '{' || t == '[';
            depth -= t == ')' || t == '}' || t == ']';
            if (!depth) {
                behind = k + 1;
                break;
            }
            if (t == ',' && depth == 1 && !(endless && args.size() == parameters.size())) {
                args.emplace_back();
            } else if (k > i + 1) {
                args.back().push_back(in[k]);
            }
        }
        if (behind == i + 1) {
            return i;
        }
    }
    std::vector<Token> body;
    bool has_rest = endless && args.size() == parameters.size() && !args.back().empty();
    uint32_t optional = 0; // tokens up to here belong to __VA_OPT__( ... )
    for (; p < v.count && v.t[p] != TK_LINE_END; p++) {
        uint16_t t = v.t[p];
        if (t == '#') {
            body.push_back({TK_STRING, NONE});
            p++;
            continue;
        }
        if (t == TK_PASTE) {
            if (body.empty() || p + 1 >= v.count) {
                continue;
            }
            std::string text(ix.name(body.back().name));
            size_t k = parameters.size();
            for (; v.at(p) == TK_PASTE && p + 1 < v.count; p += 2) { // F##TYPE##CC##f: no part of it has to be a name
                uint32_t next = v.name(p + 1);
                k = size_t(std::find(parameters.begin(), parameters.end(), next) - parameters.begin());
                bool given = k < args.size() && !args[k].empty();
                text += ix.name(k == parameters.size() ? next : given ? args[k][0].name : uint32_t(NONE));
            }
            p--;
            if (body.back().token == ',' && k < parameters.size()) { // , ##__VA_ARGS__
                body.insert(body.end(), k < args.size() ? args[k].begin() : args[0].end(),
                            k < args.size() ? args[k].end() : args[0].end());
                continue;
            }
            body.back() = {CBM_FIRST_NAME, ix.find_name(text)};
            continue;
        }
        uint32_t n = v.name(p);
        if (n != NONE && n == shared.n_va_opt && v.at(p + 1) == '(') {
            if (!has_rest) {
                p = skip_group(v, p + 1);
            } else {
                optional = skip_group(v, p + 1);
                p++;
            }
            continue;
        }
        if (optional && p == optional) {
            optional = 0;
            continue;
        }
        size_t k = n == NONE ? parameters.size()
                             : size_t(std::find(parameters.begin(), parameters.end(), n) - parameters.begin());
        if (k < parameters.size()) {
            if (k < args.size()) {
                if (args[k].empty() && v.at(p + 1) == TK_PASTE) {
                    body.push_back({CBM_FIRST_NAME, NONE});
                }
                body.insert(body.end(), args[k].begin(), args[k].end());
            }
            continue;
        }
        body.push_back({t, n});
    }
    size_t again = 0; // "#define X X" must not go on forever
    for (size_t k = 0; k < body.size() && out.size() < LONGEST;) {
        if (body[k].name != NONE && body[k].name != name) {
            size_t size = out.size(), next = expand(body, k, file, def.file, out, level + 1);
            if (next != k) {
                // "SELECT(a, b)(a, b)": what came out is a macro, too, and finds its arguments behind the first ones.
                bool more = out.size() > size && next < body.size() && body[next].token == '(';
                uint32_t last =
                    more && shared.is_macro(out.back().name) ? macro_definition(out.back().name, file) : NONE;
                if (last != NONE && takes_arguments(last) && again++ < body.size()) {
                    body[--next] = out.back();
                    out.pop_back();
                }
                k = next;
                continue;
            }
        }
        out.push_back(body[k++]);
    }
    return behind;
}

// What the macro call at token i of `v` becomes, ready to be parsed. NULL if it cannot be found out.
std::unique_ptr<Expansion> Resolver::expansion(const View &v, uint32_t i, uint32_t file, uint32_t *behind) {
    uint32_t last = i + 1;
    if (v.at(last) == '(') {
        last = skip_group(v, last) + 1;
    }
    std::vector<Token> in, out;
    for (uint32_t k = i; k < last && k < v.count; k++) {
        in.push_back({v.t[k] >= CBM_FIRST_NAME ? uint16_t(CBM_FIRST_NAME) : v.t[k], v.name(k), k});
    }
    size_t used = expand(in, 0, file, file, out, 0);
    if (!used) {
        return nullptr;
    }
    if (behind) {
        *behind = i + uint32_t(used);
    }
    auto e = std::make_unique<Expansion>();
    for (const Token &t : out) {
        e->origin.push_back(t.origin);
        if (t.token < CBM_FIRST_NAME) {
            e->tokens.push_back(t.token);
            continue;
        }
        size_t k = size_t(std::find(e->names.begin(), e->names.end(), t.name) - e->names.begin());
        if (k == e->names.size()) {
            e->names.push_back(t.name);
        }
        e->tokens.push_back(uint16_t(CBM_FIRST_NAME + k));
    }
    e->tokens.push_back(TK_END);
    e->match = match_brackets(e->tokens);
    bool in_body = body && (v.t == body->view.t || v.place != NONE);
    e->view = {e->tokens.data(), uint32_t(e->tokens.size() - 1), e->names.data(), e->match.data(),
               !in_body          ? uint32_t(NONE)
               : v.place != NONE ? v.place
                                 : i};
    return e;
}

// The macro call whose '(' is token `open` of the file.
std::unique_ptr<Expansion> Resolver::made_by(uint32_t file, uint32_t open) {
    View v = file_view(file);
    if (!open || v.at(open) != '(' || !v.is_name(open - 1)) {
        return nullptr;
    }
    return expansion(v, open - 1, file, nullptr);
}

// The start of the declaration that names `name`, as function or not; NONE if there is none.
static uint32_t find_declaration(const View &v, uint32_t name, bool function, uint32_t *at) {
    uint32_t start = 0;
    for (uint32_t i = 0; i < v.count; i++) {
        uint16_t t = v.t[i];
        if (t == ';' || t == '{' || t == '}' || t == ':' || t == K_PUBLIC) {
            start = i + 1;
        }
        if (v.name(i) == name && name != NONE && i > start && (v.at(i + 1) == '(') == function &&
            v.t[i - 1] != TK_ARROW && v.t[i - 1] != '.' && v.t[i - 1] != TK_SCOPE && v.t[i - 1] != '(' &&
            v.t[i - 1] != ',') {
            *at = i;
            return start;
        }
    }
    return NONE;
}

// Of a name that the macro call declares; `cls`: the class the call stands in.
Type Resolver::made_type(uint32_t file, uint32_t open, uint32_t name, bool function, const Context &c) {
    Type t;
    t.why = WHY_NO_RESULT;
    std::unique_ptr<Expansion> e = !too_deep(MOST_DEPTH) ? made_by(file, open) : nullptr;
    if (!e) {
        return t;
    }
    uint32_t at, next;
    uint32_t start = find_declaration(e->view, name, function, &at);
    if (start == NONE) {
        return t;
    }
    start += e->view.at(start) == K_TEMPLATE;
    depth++;
    t = parse_type(e->view, start, at, c, next);
    depth--;
    return t;
}

Type Resolver::made_member_type(const Type &owner, const Made &made, uint32_t name) {
    uint32_t cls = real_class(owner.symbol);
    Context c = context_of(cls, &owner);
    c.scope = ix.decls[cls].inner;
    return made_type(ix.decls[cls].file, made.open, name, made.function, c);
}

// "typedef TDelegate<void()> FName;", "class FName : public TBase<...> {"
std::vector<Type> Resolver::made_bases(uint32_t symbol, const Context &c) {
    std::vector<Type> out;
    const ni_decl_t &s = ix.decls[symbol];
    std::unique_ptr<Expansion> e = made_by(s.file, s.decl_token);
    if (!e) {
        return out;
    }
    const View &v = e->view;
    uint32_t next;
    for (uint32_t i = 0; i < v.count; i++) {
        if (v.t[i] == K_TYPEDEF) {
            Type t = parse_type(v, i + 1, v.count, c, next);
            if (v.name(next) == s.name) {
                out.push_back(t);
                return out;
            }
        } else if (v.t[i] == K_USING && v.name(i + 1) == s.name && v.at(i + 2) == '=') {
            out.push_back(parse_type(v, i + 3, v.count, c, next));
            return out;
        } else if (v.t[i] == K_CLASS || v.t[i] == K_STRUCT) {
            uint32_t k = i + 1;
            while (v.is_name(k) && v.name(k) != s.name) {
                k++;
            }
            if (v.name(k) != s.name || v.at(k + 1) != ':') {
                continue;
            }
            for (k += 2; k < v.count && v.t[k] != '{';) {
                while (v.at(k) == K_PUBLIC || v.at(k) == K_PRIVATE || v.at(k) == K_PROTECTED || v.at(k) == K_VIRTUAL) {
                    k++;
                }
                out.push_back(parse_type(v, k, v.count, c, next));
                for (k = std::max(next, k + 1); k < v.count && v.t[k] != '{' && v.t[k] != ','; k++) {}
                k += v.at(k) == ',';
            }
            return out;
        }
    }
    return out;
}

// The other names that the macro which declares a member makes of it: "_Text", "Text_Lambda".
std::vector<uint32_t> Resolver::made_names(uint32_t member) {
    std::vector<uint32_t> out;
    const ni_decl_t &d = ix.decls[member];
    if (d.parent == NONE || !is_class_kind(ix.decls[d.parent].kind)) {
        return out;
    }
    try_hard([&] { made_member(d.parent, d.name); });
    if (const auto *all = shared.made_members.find(d.parent)) {
        for (auto &[name, made] : *all) {
            if (made.symbol == member && name != d.name) {
                out.push_back(name);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// "enum class EName { #include "Names.inl" };": each line of that file calls a macro, which the file of the class
// defines just before, often several times with other texts. `token`: the #include.
void Resolver::read_included_members(uint32_t cls, uint32_t token, std::unordered_map<uint32_t, Made> &found) {
    const ni_decl_t &c = ix.decls[cls];
    uint32_t written = file_view(c.file).name(token + 1), from = NONE;
    for (const ni_link_t &l : ix.links_of(c.file)) {
        from = l.name == written ? l.file : from;
    }
    if (from == NONE || from == c.file) {
        return;
    }
    View v = file_view(from);
    for (uint32_t i = 0; i + 1 < v.count; i++) {
        uint32_t name = v.name(i);
        if (name == NONE || v.t[i + 1] != '(' || !shared.is_macro(name)) {
            i = v.t[i] == TK_DEFINE ? uint32_t(std::find(v.t + i, v.t + v.count, uint16_t(TK_LINE_END)) - v.t) : i;
            continue;
        }
        if (!meant_macros.count(name)) {
            uint32_t last = NONE;
            for (uint32_t s : ix.symbols_named(name)) {
                const ni_decl_t &d = ix.decls[s];
                bool fits = d.kind == CBM_SYM_MACRO && d.file == c.file && d.name_token < token;
                last = fits && (last == NONE || d.name_token > ix.decls[last].name_token) ? s : last;
            }
            if (last == NONE) { // UE_PUSH_MACRO("TRUE"): not made for this place
                i = skip_group(v, i + 1);
                continue;
            }
            meant_macros[name] = last;
        }
        std::unique_ptr<Expansion> e = expansion(v, i, c.file, nullptr);
        for (uint32_t k = 0; e && k < e->view.count; k++) {
            const View &w = e->view;
            uint16_t before = k ? w.t[k - 1] : uint16_t(','), after = w.at(k + 1);
            bool declared = c.kind == CBM_SYM_ENUM
                                ? before == ',' && (after == '=' || after == ',' || after == TK_END)
                                : (before >= CBM_FIRST_NAME || (before >= K_VOID && before <= K_CONST)) &&
                                      (after == ';' || after == '=' || after == ':');
            if (w.is_name(k) && declared) {
                found.emplace(w.name(k), Made{NONE, 0, false});
            } else if (w.t[k] == '(' || w.t[k] == '{') {
                k = skip_group(w, k);
            }
        }
        i = skip_group(v, i + 1);
    }
    meant_macros.clear();
}

// What the macro calls in a class declare beyond what the scanner knows: Text_Lambda of SLATE_ATTRIBUTE.
const Made *Resolver::made_member(uint32_t cls, uint32_t name) {
    const auto *known = shared.made_members.find(cls);
    std::unordered_map<uint32_t, Made> found;
    if (!known) {
        if (!begin_fact(FACT_MADE, cls)) {
            return nullptr;
        }
        const ni_decl_t &c = ix.decls[cls];
        const ni_file_t &f = ix.files[c.file];
        View file = file_view(c.file);
        std::vector<Made> calls;
        std::vector<std::pair<uint32_t, uint32_t>> inner; // classes in this one
        for (uint32_t s = cls + 1; s < f.first + f.count && ix.decls[s].decl_token < c.end_token; s++) {
            const ni_decl_t &sym = ix.decls[s];
            if (sym.parent == cls && (sym.flags & CBM_SYMF_VIA_MACRO) && file.at(sym.decl_token) == '(' &&
                (calls.empty() || calls.back().open != sym.decl_token)) {
                calls.push_back({s, sym.decl_token, false});
            }
            if (sym.parent == cls && is_class_kind(sym.kind) && sym.end_token > sym.decl_token) {
                inner.push_back({sym.decl_token, sym.end_token}); // SLATE_BEGIN_ARGS() opens one without a brace
            }
        }
        size_t next_inner = 0;
        for (uint32_t i = c.body_token == NONE ? c.end_token : c.body_token + 1;
             i + 1 < c.end_token && i + 1 < file.count; i++) {
            while (next_inner < inner.size() && inner[next_inner].second <= i) {
                next_inner++;
            }
            if (next_inner < inner.size() && inner[next_inner].first <= i) {
                i = inner[next_inner].second - 1;
                continue;
            }
            uint16_t t = file.t[i];
            if (t == TK_INCLUDE) {
                read_included_members(cls, i++, found);
                continue;
            }
            if (t == '{' || t == '(' || t == TK_DEFINE) {
                i = t == TK_DEFINE ? i : skip_group(file, i);
                while (t == TK_DEFINE && i < c.end_token && file.t[i] != TK_LINE_END) {
                    i++;
                }
                continue;
            }
            uint16_t before = file.t[i - 1];
            if (t >= CBM_FIRST_NAME && file.t[i + 1] == '(' && is_annotation(file.name(i)) && before < CBM_FIRST_NAME &&
                before != '*' && before != '&' && before != '=') {
                calls.push_back({NONE, i + 1, false});
            }
        }
        for (Made call : calls) {
            std::unique_ptr<Expansion> e = made_by(c.file, call.open);
            std::vector<uint32_t>
                members; // "ATTRIBUTE_ACCESSORS(UMySet, Health)": what is made of a field belongs to it
            for (uint32_t i = call.open, end = skip_group(file, i); call.symbol == NONE && i < end; i++) {
                for (uint32_t s : file.is_name(i) ? group(c.inner, file.name(i)) : Range()) {
                    if (ix.decls[s].parent == cls && ix.decls[s].kind == CBM_SYM_FIELD) {
                        members.push_back(s);
                    }
                }
            }
            for (uint32_t i = 1; e && i < e->view.count; i++) {
                const View &v = e->view;
                uint16_t before = v.t[i - 1], after = v.at(i + 1);
                bool typed = before == '&' || before == '*' || before >= CBM_FIRST_NAME || before == '>' ||
                             (before >= K_VOID && before <= K_CONST);
                if (v.is_name(i) && v.name(i) != NONE && typed &&
                    (after == '(' || after == ';' || after == '=' || after == TK_END)) {
                    Made made = call;
                    made.function = after == '(';
                    for (uint32_t s : members) {
                        bool part = ix.name(v.name(i)).find(ix.name(ix.decls[s].name)) != std::string_view::npos;
                        made.symbol = part ? s : made.symbol;
                    }
                    found.emplace(v.name(i), made);
                } else if (v.t[i] == '{') {
                    i = skip_group(v, i);
                }
            }
        }
        if (!end_fact()) {
            auto it = found.find(name);
            return it == found.end() ? nullptr : new (allocate(sizeof(Made))) Made(it->second);
        }
        known = shared.made_members.store(cls, std::move(found));
    }
    auto it = known->find(name);
    return it == known->end() ? nullptr : &it->second;
}

} // namespace refs

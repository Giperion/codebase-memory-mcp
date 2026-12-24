// The function around a place: its tokens without preprocessor lines, and the local names.
#include "refs/refs_shared.h"

#include "refs/refs_data.h"

#include <algorithm>

namespace refs {

Resolver::Resolver(const RefIndex &ix, Shared &shared)
    : ix(ix), shared(shared), cache(1u << 16), lookups(1u << 14), choices(1u << 16) {
    auto name = [&](const char *text) { return ix.find_name(text); };
    n_super = name(cbm_refs_names.super);
    n_this_class = name(cbm_refs_names.this_class);
    n_static_class = name(cbm_refs_names.static_class);
    n_static_struct = name(cbm_refs_names.static_struct);
    n_arrow = name("operator->");
    n_star = name("operator*");
    n_square = name("operator[]");
    n_call = name("operator()");
    n_begin = name("begin");
    n_assign = name("operator=");
    n_equal = name("operator==");
    n_initializer_list = name("initializer_list");
    n_offsetof = name("offsetof");
    n_builtin_offsetof = name("__builtin_offsetof");
}
Resolver::~Resolver() = default;

void Resolver::read_regions(uint32_t file) const {
    if (regions_file == file) {
        return;
    }
    regions_file = file;
    regions.clear();
    const ni_file_t &f = ix.files[file];
    for (uint32_t s = f.first; s < f.first + f.count; s++) {
        regions.push_back({ix.decls[s].decl_token, s, NONE});
    }
    if (!std::is_sorted(regions.begin(), regions.end())) {
        std::sort(regions.begin(), regions.end());
    }
    uint32_t around = NONE;
    for (uint32_t i = 0; i < regions.size(); i++) {
        while (around != NONE && ix.decls[regions[around].symbol].end_token <= regions[i].start) {
            around = regions[around].around;
        }
        regions[i].around = around;
        around = i;
    }
}

uint32_t Resolver::enclosing(uint32_t file, uint32_t token) const {
    read_regions(file);
    auto it = std::upper_bound(regions.begin(), regions.end(), Region{token, NONE, NONE});
    uint32_t i = it == regions.begin() ? uint32_t(NONE) : uint32_t(it - regions.begin() - 1);
    while (i != NONE && token >= ix.decls[regions[i].symbol].end_token) {
        i = regions[i].around;
    }
    return i == NONE ? NONE : regions[i].symbol;
}

uint32_t Resolver::local_class(const Local &l) const {
    uint32_t token = l.kind == LOCAL_CLASS && l.at < body->origin.size() ? body->origin[l.at] : uint32_t(NONE);
    uint32_t s = token == NONE ? NONE : enclosing(body->file, token);
    return s != NONE && ix.decls[s].name_token == token && is_class_kind(ix.decls[s].kind) ? s : uint32_t(NONE);
}

uint32_t Resolver::enclosing_scope(uint32_t file, uint32_t token) const {
    uint32_t s = enclosing(file, token);
    return s == NONE ? 0 : ix.decls[s].inner;
}

uint32_t Body::index_of(uint32_t token) const {
    auto it = std::lower_bound(origin.begin(), origin.end(), token);
    return it != origin.end() && *it == token ? uint32_t(it - origin.begin()) : NONE;
}

// Of a conditional all branches are taken if each has balanced brackets, else only the first.
void Resolver::copy_tokens(const View &v, uint32_t first, uint32_t last, Body &b) {
    struct Frame {
        size_t out;
        int braces, parens;
        bool only_first;
    };
    std::vector<Frame> frames;
    int braces = 0, parens = 0;
    b.tokens.clear();
    b.origin.clear();
    auto skip_line = [&](uint32_t i) {
        while (i < last && v.t[i] != TK_LINE_END) {
            i++;
        }
        return i;
    };
    for (uint32_t i = first; i < last; i++) {
        uint16_t t = v.t[i];
        if (t >= TK_DEFINE && t <= TK_LINE_END) {
            bool opens = t == TK_IF || t == TK_IFDEF || t == TK_IFNDEF;
            if (opens) {
                frames.push_back({b.tokens.size(), braces, parens, false});
            } else if (t == TK_ENDIF || t == TK_ELSE_IF || t == TK_ELIF) {
                if (frames.empty()) {
                    i = t == TK_ELIF ? skip_line(i) : i;
                    continue;
                }
                Frame &f = frames.back();
                bool changed = braces != f.braces || parens != f.parens;
                if (f.only_first) { // the end of a later branch
                    if (changed) {
                        b.tokens.resize(f.out);
                        b.origin.resize(f.out);
                        braces = f.braces;
                        parens = f.parens;
                    }
                } else if (changed && t != TK_ENDIF) {
                    int depth = 0; // drop the rest
                    for (i++; i < last; i++) {
                        depth += v.t[i] == TK_IF || v.t[i] == TK_IFDEF || v.t[i] == TK_IFNDEF;
                        if (v.t[i] == TK_ENDIF && depth-- == 0) {
                            break;
                        }
                    }
                    frames.pop_back();
                    continue;
                }
                if (t == TK_ENDIF) {
                    frames.pop_back();
                } else {
                    f = {b.tokens.size(), braces, parens, true};
                }
            }
            if (opens || t == TK_ELIF || t == TK_DEFINE || t == TK_INCLUDE || t == TK_INCLUDE_BY) {
                i = skip_line(i);
            }
            continue;
        }
        braces += (t == '{') - (t == '}');
        parens += (t == '(') - (t == ')');
        b.tokens.push_back(t);
        b.origin.push_back(i);
    }
    b.tokens.push_back(TK_END);
    b.view = {b.tokens.data(), uint32_t(b.tokens.size() - 1), v.names, nullptr};
}

std::vector<uint32_t> Resolver::match_brackets(const std::vector<uint16_t> &tokens) {
    std::vector<uint32_t> stack, match(tokens.size(), NONE);
    for (uint32_t i = 0; i < tokens.size(); i++) {
        uint16_t t = tokens[i];
        if (t == '(' || t == '[' || t == '{') {
            stack.push_back(i);
        } else if (t == ')' || t == ']' || t == '}') {
            uint16_t open = t == ')' ? '(' : t == ']' ? '[' : '{';
            size_t n = stack.size();
            while (n > 0 && tokens[stack[n - 1]] != open) {
                n--;
            }
            if (n) {
                match[i] = stack[n - 1];
                match[stack[n - 1]] = i;
                stack.resize(n - 1);
            }
        }
    }
    return match;
}

// Behind the statement that starts at i.
uint32_t Resolver::statement_end(const View &v, uint32_t i) const {
    for (; i < v.count; i++) {
        uint16_t t = v.t[i];
        if (t == '{') {
            uint32_t close = skip_group(v, i);
            return v.at(close + 1) == K_ELSE ? statement_end(v, close + 2) : close;
        }
        if (t == '(' || t == '[') {
            i = skip_group(v, i);
        } else if (t == ';') {
            return v.at(i + 1) == K_ELSE ? statement_end(v, i + 2) : i;
        } else if (t == '}') {
            return i;
        }
    }
    return v.count;
}

// "A && f(x)", "A * f(x)": is A a value here, so that this declares no f? `i`: the start of the path, which ends at
// `next`.
bool Resolver::is_operand(Body &b, uint32_t i, const Path &p) {
    const View &v = b.view;
    uint32_t name = v.name(p.parts[p.count - 1].at);
    bool both = v.at(p.next) == TK_AND, is_type = false; // "A &&x(1)" is rare for a declaration
    if (p.count > 1 || p.global || p.parts[0].args) {
        return false;
    }
    for (size_t k = b.locals.size(); k-- > 0;) {
        const Local &l = b.locals[k];
        if (l.name == name && l.at <= i && i < l.end && i >= l.hidden) {
            return l.kind != LOCAL_ALIAS && l.kind != LOCAL_CLASS;
        }
    }
    if (is_template_parameter(name, b.context, &is_type)) {
        return !is_type;
    }
    Found f;
    for (uint32_t before = 0, tries = 0; tries < MOST_TRIES && (!tries || learnt != before); tries++) {
        before = learnt;
        start_place();
        f = lookup(name, WANT_ANY, b.context);
        if (!limited) {
            break;
        }
        unblock();
    }
    start_place();
    if (f && any_wanted(f.group, WANT_TYPE, b.file)) {
        return false;
    }
    return both || (f && !f.made && any_wanted(f.group, WANT_VALUE, b.file));
}

// The ')' behind "for (auto &X : X)", 0 if there is none. `i`: behind the ':'.
uint32_t Resolver::header_end(const View &v, uint32_t i) const {
    for (; i < v.count && v.t[i] != ';' && v.t[i] != '}'; i++) {
        if (v.t[i] == ')') {
            return i;
        }
        i = v.t[i] == '(' || v.t[i] == '[' || v.t[i] == '{' ? skip_group(v, i) : i;
    }
    return 0;
}

// The dimensions behind a name: "[3][4]".
uint8_t Resolver::dimensions(const View &v, uint32_t i) const {
    uint8_t count = 0;
    while (v.at(i) == '[' && count < 8) {
        i = skip_group(v, i) + 1;
        count++;
    }
    return count;
}

// The name of the class behind "struct", at token i: "struct MY_API alignas(8) FName {". 0 if there is none.
uint32_t Resolver::class_name(const View &v, uint32_t i) const {
    for (;;) {
        uint32_t behind = i + 1;
        if (v.at(i) == '[' && v.at(i + 1) == '[') {
            behind = skip_group(v, i) + 1;
        } else if (v.at(i) == K_ALIGNAS && v.at(i + 1) == '(') {
            behind = skip_group(v, i + 1) + 1;
        } else if (!v.is_name(i)) {
            return 0;
        } else if (!is_annotation(v.name(i))) {
            return i;
        } else if (v.at(i + 1) == '(') {
            behind = skip_group(v, i + 1) + 1;
        }
        if (!v.is_name(behind) && v.at(behind) != '[' && v.at(behind) != K_ALIGNAS) {
            return v.is_name(i) ? i : 0;
        }
        i = behind;
    }
}

// If a declaration starts at i, notes the names it declares. Mostly the syntax is enough: "A * B;" declares B.
void Resolver::read_declaration(Body &b, uint32_t i, uint32_t scope_end, DeclarationIn in) {
    const View &v = b.view;
    bool parameter = in == IN_PARAMETERS;
    uint32_t type = i, j = i;
    if (v.at(j) == K_USING && v.is_name(j + 1) && v.at(j + 2) == '=') {
        b.locals.push_back({v.name(j + 1), j + 1, scope_end, j + 3, NONE, 0, 0, LOCAL_ALIAS, 0, {}});
        return;
    }
    while ((v.at(j) >= K_CONST && v.at(j) <= K_REGISTER) || (v.at(j) >= K_TYPENAME && v.at(j) <= K_ENUM) ||
           v.at(j) == K_TYPEDEF || (v.at(j) == '[' && v.at(j + 1) == '[')) {
        j = v.at(j) == '[' ? skip_group(v, j) + 1 : j + 1;
    }
    bool is_typedef = v.at(i) == K_TYPEDEF;
    bool is_auto = false;
    if (v.at(j) >= K_VOID && v.at(j) <= K_AUTO) {
        while (v.at(j) >= K_VOID && v.at(j) <= K_CONST) {
            is_auto |= v.at(j) == K_AUTO;
            j++;
        }
    } else if (v.at(j) == K_DECLTYPE && v.at(j + 1) == '(') {
        j = skip_group(v, j + 1) + 1;
    } else {
        Path p;
        if (j > i && v.t[j - 1] >= K_CLASS && v.t[j - 1] <= K_UNION) { // struct MY_API FName {: no variable
            uint32_t name = class_name(v, j);
            uint16_t after = name ? v.at(name + 1) : uint16_t(0);
            if (name > j && (after == '{' || after == ':' || after == K_FINAL)) {
                return;
            }
            j = std::max(j, name);
        }
        if (!parse_path(v, j, false, p)) {
            return;
        }
        j = p.next;
        if (parameter && (v.at(j) == '=' || v.at(j) == ',')) {
            return; // without a name
        }
        if (in != IN_PARAMETERS && j == i + 1 && (v.at(j) == '*' || v.at(j) == '&' || v.at(j) == TK_AND)) {
            uint32_t name = j + 1;
            while (v.at(name) == '*' || v.at(name) == '&') {
                name++;
            }
            bool call = v.is_name(name) && (v.at(name + 1) == '(' || v.at(name + 1) == '{' || v.at(name + 1) == '[');
            if (call && is_operand(b, i, p)) {
                return;
            }
        }
    }
    for (bool first = true;; first = false) {
        uint8_t stars = 0;
        for (; j < v.count; j++) {
            uint16_t t = v.t[j];
            if (t >= CBM_FIRST_NAME && v.at(j + 1) >= CBM_FIRST_NAME && is_annotation(v.name(j))) {
                continue; // Type* RESTRICT Name
            }
            stars += t == '*';
            if (t != '*' && t != '&' && t != TK_AND && t != K_CONST && t != K_VOLATILE && t != TK_ELLIPSIS) {
                break;
            }
        }
        if (first && is_auto && v.at(j) == '[') {
            uint32_t close = skip_group(v, j), index = 0;
            uint16_t next = v.at(close + 1);
            uint32_t hidden = next == ':' ? header_end(v, close + 2) : 0;
            if (next == '=' || next == ':' || next == '{' || next == '(') {
                for (uint32_t k = j + 1; k < close; k++) {
                    if (v.is_name(k)) {
                        b.locals.push_back({v.name(k),
                                            k,
                                            scope_end,
                                            type,
                                            close + 2,
                                            uint8_t(next == ':'),
                                            uint8_t(index++),
                                            LOCAL_BINDING,
                                            0,
                                            {},
                                            false,
                                            hidden});
                    }
                }
            }
            return;
        }
        if (v.at(j) == '(' && v.at(j + 1) == '*' && v.is_name(j + 2) && v.at(j + 3) == ')' && v.at(j + 4) == '(') {
            Local l = {v.name(j + 2), j + 2, scope_end, type, NONE, 0, 0, LOCAL_PLAIN, 2, {}};
            l.result.kind = T_FUNCTION;
            Type unknown;
            unknown.why = WHY_NO_RESULT;
            l.result.args = keep(unknown);
            b.locals.push_back(l);
            return;
        }
        bool plain_type = j && v.t[j - 1] >= K_VOID && v.t[j - 1] <= K_CONST;
        if (v.at(j) == '(' && (v.at(j + 1) == '&' || v.at(j + 1) == '*' || v.at(j + 1) == TK_AND) && v.is_name(j + 2) &&
            v.at(j + 3) == ')' && v.at(j + 4) == '[' && (parameter || plain_type)) { // const double (&Name)[3][3]
            uint8_t depth = uint8_t(stars + dimensions(v, j + 4) + (v.at(j + 1) == '*'));
            b.locals.push_back({v.name(j + 2), j + 2, scope_end, type, NONE, depth, 0, LOCAL_PLAIN, 0, {}, parameter});
            return;
        }
        if (!v.is_name(j)) {
            return;
        }
        uint16_t next = v.at(j + 1);
        bool fits;
        switch (in) {
        case IN_PARAMETERS:
            fits = next == ',' || next == ')' || next == '=' || next == '[' || next == TK_END || next >= CBM_FIRST_NAME;
            break;
        case IN_CONDITION: // "if (A && B(1))" and "if (A * B)" declare nothing
            fits = next == '=' || next == '{';
            break;
        case IN_CATCH:
            fits = next == ')';
            break;
        case IN_MACRO:
            fits = next == '=' || next == '{' ||
                   ((next == '(' || next == ')') && !stars && v.t[j - 1] != '&' && v.t[j - 1] != TK_AND);
            break;
        default:
            fits =
                next == '=' || next == ';' || next == '{' || next == '(' || next == '[' || next == ',' || next == ':';
        }
        if (!fits) {
            return;
        }
        Local l = {v.name(j), j, scope_end, type, NONE, stars, 0, LOCAL_PLAIN, 0, {}};
        l.kind = is_typedef ? LOCAL_ALIAS : next == ':' ? LOCAL_RANGE : LOCAL_PLAIN;
        if (next == '=' || next == ':' || next == '{' || next == '(') {
            l.init = j + 2;
        }
        l.pointers = uint8_t(l.pointers + dimensions(v, j + 1));
        l.parameter = parameter;
        l.hidden = next == ':' ? header_end(v, j + 2) : 0;
        b.locals.push_back(l);
        if (in != IN_STATEMENT || next == ':') {
            return;
        }
        for (j++; j < v.count && v.t[j] != ',' && v.t[j] != ';' && v.t[j] != ')' && v.t[j] != '}'; j++) {
            if (v.t[j] == '(' || v.t[j] == '[' || v.t[j] == '{') {
                j = skip_group(v, j);
            } else if (v.t[j] == '<') {
                uint32_t behind = skip_angles(v, j);
                j = behind && v.at(behind) == '(' ? behind - 1 : j;
            }
        }
        if (v.at(j) != ',') {
            return;
        }
        j++;
    }
}

void Resolver::read_parameters(Body &b, uint32_t open, uint32_t scope_end) {
    const View &v = b.view;
    uint32_t close = skip_group(v, open);
    for (uint32_t i = open + 1; i < close;) {
        while (v.is_name(i) && v.at(i + 1) == '(' && shared.is_macro(v.name(i))) { // UPARAM(ref)
            i = skip_group(v, i + 1) + 1;
        }
        read_declaration(b, i, scope_end, IN_PARAMETERS);
        for (; i < close && v.t[i] != ','; i++) {
            if (v.t[i] == '(' || v.t[i] == '[' || v.t[i] == '{') {
                i = skip_group(v, i);
            } else if (v.t[i] == '<') {
                uint32_t behind = skip_angles(v, i);
                i = behind ? behind - 1 : i;
            }
        }
        i++;
    }
}

// DEFINE_FUNCTION(UActor::execFoo) { ... Stack ... }
void Resolver::read_made_parameters(Body &b) {
    const ni_decl_t &s = ix.decls[b.symbol];
    body = nullptr;
    std::unique_ptr<Expansion> e = made_by(s.file, s.decl_token);
    for (uint32_t i = 0; e && i + 1 < e->view.count; i++) {
        const View &v = e->view;
        if (v.name(i) != s.name || v.t[i + 1] != '(') {
            continue;
        }
        uint32_t close = skip_group(v, i + 1), next;
        for (uint32_t k = i + 2; k < close; k = next_argument(v, k, close)) {
            Type t = parse_type(v, k, close, b.context, next);
            if (v.is_name(next)) {
                Local l = {v.name(next), 0, b.view.count, NONE, NONE, 0, 0, LOCAL_PLAIN, 2, t};
                b.locals.push_back(l);
            }
        }
        break;
    }
}

// "enum class ELocal : uint8 { A, B = 2 };" at token i. The index has only those outside of functions.
void Resolver::read_local_enum(Body &b, uint32_t i, uint32_t scope_end) {
    const View &v = b.view;
    uint32_t k = i + 1, name = 0;
    bool scoped = v.at(k) == K_CLASS || v.at(k) == K_STRUCT;
    k += scoped;
    if (v.is_name(k)) {
        name = k++;
    }
    if (v.at(k) == ':') {
        while (k < v.count && v.t[k] != '{' && v.t[k] != ';') {
            k++;
        }
    }
    if (v.at(k) != '{' || b.match[k] == NONE) {
        return;
    }
    uint32_t end = b.match[k];
    Type number;
    number.kind = T_BUILTIN;
    number.symbol = K_INT;
    if (name) {
        b.locals.push_back({v.name(name), name, scope_end, i, k, 0, 0, LOCAL_CLASS, 2, {}});
    }
    for (uint32_t e = k + 1; e < end; e++) {
        if (v.is_name(e) && (v.t[e - 1] == '{' || v.t[e - 1] == ',')) {
            b.locals.push_back({v.name(e), e, scoped ? end : scope_end, NONE, NONE, 0, 0, LOCAL_PLAIN, 2, number});
        } else if (v.t[e] == '(' || v.t[e] == '{') {
            e = skip_group(v, e);
        }
    }
}

// Of the declaration that the body holds: `name_at` and `body_at` are its tokens there, NONE if it has none.
void Resolver::find_locals(Body &b, uint8_t kind, uint32_t name_at, uint32_t body_at) {
    const View &v = b.view;
    uint32_t start = 0;
    if (kind != CBM_SYM_MACRO) {
        uint32_t i = name_at;
        i = i == NONE ? 0 : i;
        if (v.at(i) == K_OPERATOR && v.at(i + 1) == '(') {
            i += 3;
        }
        while (i < v.count && v.t[i] != '(' && v.t[i] != '{') {
            i++;
        }
        if (v.at(i) == '(' && is_function_kind(kind)) {
            read_parameters(b, i, v.count);
        }
        start = body_at == NONE ? i : body_at;
    }
    struct Brace {
        uint32_t end;
        bool block; // statements stand in it; else values: "{A * B, 1}"
    };
    std::vector<Brace> braces = {{v.count, true}};
    std::vector<uint32_t> blocks; // '{' of lambdas and classes
    uint32_t header_end = 0;      // of "for (...; ...; ...)": no statement begins behind its ';'
    size_t header_level = 0;
    bool begins = false, label = false;
    uint32_t begins_at = NONE, statement = NONE; // `statement`: where the last one began
    // "TCHAR Text[8];": a type, though some header has a macro of this name, too.
    auto declares = [&](uint32_t i) {
        enum { TYPES = 1u << CBM_SYM_CLASS | 1u << CBM_SYM_STRUCT | 1u << CBM_SYM_ENUM | 1u << CBM_SYM_ALIAS };
        uint16_t next = v.at(i + 2);
        return (next == '[' || next == ';' || next == '=' || next == ',') && (ix.kinds_of(v.name(i)) & TYPES);
    };
    for (uint32_t i = start; i < v.count; i++) {
        uint16_t t = v.t[i];
        begins |= i == begins_at;
        uint32_t name = (t == K_STRUCT || t == K_CLASS || t == K_UNION) && i > start ? class_name(v, i + 1) : i;
        bool names_type =
            v.at(name + 1) == '>' || v.at(name + 1) == ')' || v.at(name + 1) == ','; // for (TPtr<class A> P : All) {
        if (name > i && !names_type) {
            uint32_t k = name;
            while (k < v.count && v.t[k] != '{' && v.t[k] != ';' && v.t[k] != '(' && v.t[k] != '=' && v.t[k] != '*' &&
                   v.t[k] != '&') {
                k++;
            }
            if (v.at(k) == '{') {
                b.locals.push_back({v.name(name), name, braces.back().end, i, k, 0, 0, LOCAL_CLASS, 2, {}});
                blocks.push_back(k);
            }
        }
        if (t == K_ENUM && i > start) {
            read_local_enum(b, i, braces.back().end);
        }
        if (t == '{' && i > start) { // a member function of a local class
            uint32_t k = i - 1;
            while (k > start &&
                   (v.t[k] == K_CONST || v.t[k] == K_OVERRIDE || v.t[k] == K_NOEXCEPT || v.t[k] == K_FINAL)) {
                k--;
            }
            uint32_t open = v.t[k] == ')' ? b.match[k] : uint32_t(NONE);
            if (open != NONE && open > start + 1 && b.match[i] != NONE &&
                (v.is_name(open - 1) || v.t[open - 1] == ')') &&
                (v.t[open - 2] >= CBM_FIRST_NAME || v.t[open - 2] == '*' || v.t[open - 2] == '&' ||
                 v.t[open - 2] == '>' || v.t[open - 2] == '(' ||
                 (v.t[open - 2] >= K_VOID && v.t[open - 2] <= K_AUTO))) {
                read_parameters(b, open, b.match[i]);
            }
        }
        if (t == '{') {
            uint16_t before = i ? v.t[i - 1] : uint16_t(0);
            bool block = begins || before == ';' || before == '}' || before == '{' || before == K_ELSE ||
                         before == K_DO || before == K_TRY || before == K_CONSTEVAL ||
                         (before == ':' && i >= header_end) || (before >= K_PUBLIC && before <= K_FINAL) ||
                         before == K_CONST || before == K_NOEXCEPT || before == K_STRUCT || before == K_CLASS ||
                         before == K_UNION || statement + 1 == i; // ON_SCOPE_EXIT { ... };
            block = (block && braces.back().block) || i == start || before == ')' ||
                    std::find(blocks.begin(), blocks.end(), i) != blocks.end();
            braces.push_back({b.match[i] == NONE ? v.count : b.match[i], block});
            begins = block;
        } else if (t == '}') {
            if (braces.size() > 1) {
                braces.pop_back();
            }
            begins = braces.back().block;
        } else if (t == ';' && i < header_end && braces.size() == header_level) {
            begins = false;
        } else if (t == ';' || t == K_ELSE || t == K_DO || t == K_TRY) {
            begins = true;
        } else if (t == ':' && label) {
            begins = true;
            label = false;
        } else if (t == K_CASE || t == K_DEFAULT) {
            label = true;
            begins = false;
        } else if (t == K_IF || t == K_FOR || t == K_WHILE || t == K_SWITCH || t == K_CATCH) {
            uint32_t open = i + 1 + (v.at(i + 1) == K_CONSTEXPR);
            if (v.at(open) == '(' && b.match[open] != NONE) {
                begins_at = b.match[open] + 1;
                uint32_t scope_end = statement_end(v, begins_at), second = open + 1;
                while (second < begins_at - 1 && v.t[second] != ';') { // "if (FType A(1); A.IsValid())"
                    second = v.t[second] == '(' || v.t[second] == '[' || v.t[second] == '{' ? skip_group(v, second) + 1
                                                                                            : second + 1;
                }
                bool two = second < begins_at - 1;
                read_declaration(b, open + 1, scope_end,
                                 t == K_CATCH        ? IN_CATCH
                                 : two || t == K_FOR ? IN_STATEMENT
                                                     : IN_CONDITION);
                if (two) {
                    read_declaration(b, second + 1, scope_end, IN_CONDITION);
                }
                header_end = begins_at - 1;
                header_level = braces.size();
                i = open;
            }
            begins = false;
        } else if (t == '[') {
            uint16_t before = i ? v.t[i - 1] : uint16_t(0);
            uint32_t close = b.match[i];
            begins = false;
            if (close == NONE || before >= CBM_FIRST_NAME || before == ')' || before == ']' || before == K_THIS ||
                before == '[' || v.at(i + 1) == '[' || before == K_AUTO || before == '&' || before == TK_AND ||
                before == '>' || before == TK_STRING) {
                continue;
            }
            uint32_t j = close + 1;
            uint32_t open = NONE;
            if (v.at(j) == '<') {
                uint32_t behind = skip_angles(v, j, true);
                j = behind ? behind : j;
            }
            if (v.at(j) == '(') {
                open = j;
                j = skip_group(v, j) + 1;
            }
            for (uint32_t limit = j + 40; j < v.count && j < limit && v.t[j] != '{' && v.t[j] != ';' && v.t[j] != ')';
                 j++) {}
            if (v.at(j) != '{' || b.match[j] == NONE) {
                continue;
            }
            blocks.push_back(j);
            for (uint32_t k = i + 1; k + 1 < close; k++) { // [Name = expression, Other(expression)]
                uint16_t left = v.t[k - 1], right = v.t[k + 1];
                bool starts = left == '[' || left == ',' || left == '&' || left == TK_ELLIPSIS;
                if (v.is_name(k) && (right == '=' || (starts && (right == '(' || right == '{')))) {
                    b.locals.push_back({v.name(k), k, b.match[j], NONE, k + 2, 0, 0, LOCAL_PLAIN, 0, {}, false, close});
                } else if (v.t[k] == '(' || v.t[k] == '{') {
                    k = skip_group(v, k);
                }
            }
            if (open != NONE) {
                read_parameters(b, open, b.match[j]);
            }
        } else if (begins && t >= CBM_FIRST_NAME &&
                   ((v.is_name(i + 1) && is_annotation(v.name(i)) && !declares(i)) ||
                    (v.at(i + 1) == '(' && shared.is_macro(v.name(i)) && b.match[i + 1] != NONE &&
                     v.at(b.match[i + 1] + 1) != ';' && v.at(b.match[i + 1] + 1) != '.' &&
                     v.at(b.match[i + 1] + 1) != '{'))) {
            // SCOPED_WARNING() <line end> FType Name; the macro does not end with a ';'
            begins = v.at(i + 1) != '(';
            begins_at = begins ? begins_at : b.match[i + 1] + 1;
        } else if (begins && t >= CBM_FIRST_NAME && v.at(i + 1) == ':') { // a target of "goto"
            begins = false;
            begins_at = i + 2;
        } else if (begins) {
            if (t >= CBM_FIRST_NAME && v.at(i + 1) == '(' && is_annotation(v.name(i))) {
                read_declaration(b, i + 2, braces.back().end, IN_MACRO); // COOK_STAT(auto Timer = ...);
            }
            begins = false;
            statement = i;
            read_declaration(b, i, braces.back().end, IN_STATEMENT);
        }
    }
}

uint32_t Resolver::class_of_method(uint32_t function) {
    const ni_decl_t &s = ix.decls[function];
    std::string_view name = ix.name(s.name), tail = cbm_refs_method.tail;
    if (s.kind != CBM_SYM_FUNCTION || s.decl_token != s.name_token || !name.ends_with(tail)) {
        return NONE;
    }
    uint32_t cls = ix.find_name(name.substr(0, name.size() - tail.size()));
    Context c;
    c.file = s.file;
    c.scope = s.scope;
    Found f = cls == NONE ? Found() : lookup(cls, WANT_TYPE, c);
    uint32_t found = f ? choose(f.group, WANT_TYPE, s.file) : uint32_t(NONE);
    return found != NONE && is_class_kind(ix.decls[found].kind) ? found : uint32_t(NONE);
}

Type Resolver::method_parameter(uint32_t cls) {
    enum { REACH = 400 };
    std::string wanted = cbm_refs_method.type;
    uint32_t word = ix.find_name(cbm_refs_method.word);
    std::vector<Type> above(1);
    above[0].kind = T_CLASS;
    above[0].symbol = cls;
    bool found = false;
    for (size_t i = 0; i < above.size() && !found; i++) {
        const ni_decl_t &d = ix.decls[above[i].symbol];
        View v = file_view(d.file);
        uint32_t stop = d.decl_token > REACH ? d.decl_token - REACH : 0;
        for (uint32_t k = d.decl_token; k-- > stop && v.t[k] != ';' && v.t[k] != '}' && !found;) {
            if (v.name(k) == word && word != NONE && v.at(k + 1) == '=' && v.at(k + 2) == TK_STRING &&
                source.load(ix, d.file)) {
                const char *from = source.at(k + 2) + 1, *to = from;
                while (isalnum(static_cast<unsigned char>(*to)) || *to == '_') {
                    to++;
                }
                wanted.assign(from, to);
                found = true;
            }
        }
        add_bases(above, i, ix.decls[cls].file);
    }
    Context c;
    c.file = ix.decls[cls].file;
    uint32_t name = ix.find_name(wanted);
    Type t = name == NONE ? Type() : type_from(lookup(name, WANT_TYPE, c), name, nullptr, 0, c);
    t.ref = LVALUE_REF;
    return t;
}

// "using namespace A; void B::f()": the scope of B is A::B.
uint32_t Resolver::find_scope(uint32_t scope, uint32_t file) {
    if (!scope || class_of_scope(scope, file) != NONE) {
        return scope;
    }
    const ni_scope_t &s = ix.scopes[scope];
    for (uint32_t k : group(s.parent, s.name)) {
        if (ix.decls[k].kind == CBM_SYM_NAMESPACE) {
            return scope;
        }
    }
    uint32_t parent = find_scope(s.parent, file);
    Context c;
    c.file = file;
    c.scope = parent;
    Found f = lookup(s.name, WANT_TYPE | WANT_NAMESPACE, c);
    if (!f) {
        f = lookup_anywhere(s.name, WANT_TYPE, c, -1);
    }
    uint32_t cls = f ? choose(f.group, WANT_TYPE | WANT_NAMESPACE, file) : uint32_t(NONE);
    return cls == NONE ? scope : ix.decls[cls].inner;
}

// Where the text begins that says what the braces at token i initialize: in front of all lists around them.
uint32_t Resolver::list_start(const View &v, uint32_t i) const {
    enum { REACH = 3000 };
    uint32_t start = i, closed = 0;
    for (uint32_t stop = i > REACH ? i - REACH : 0; i > stop; i--) {
        uint16_t t = v.t[i - 1], before = i > 1 ? v.t[i - 2] : uint16_t(0);
        if (t == '}') {
            closed++;
        } else if (t == '{') {
            bool opens_scope = !before || before == TK_STRING || before == ')' || before == ';' || before == '}' ||
                               before == K_NAMESPACE || (i > 2 && v.t[i - 3] == K_NAMESPACE);
            if (!closed && opens_scope) {
                break;
            }
            closed -= closed != 0;
        } else if (!closed && (t == ';' || t == TK_LINE_END)) {
            break;
        }
        start = closed ? start : i - 1;
    }
    return start;
}

void Resolver::load(uint32_t file, uint32_t token, uint32_t symbol, Body &b) {
    last_bracket = {};
    if (b.file == file && b.symbol == symbol && token >= b.first && token < b.last && b.round == scratch_round) {
        uint32_t i = b.whole ? uint32_t(NONE) : b.index_of(token);
        if (i == NONE || b.tokens[i] != '{' || b.match[i] != NONE) { // else only the start of a list was loaded
            return;
        }
    }
    begin();
    b.round = scratch_round;
    b.file = file;
    b.symbol = symbol;
    b.locals.clear();
    b.known.clear();
    b.lists.clear();
    b.operands.clear();
    b.results.clear();
    b.formulas.clear();
    b.context = Context();
    b.context.file = file;
    b.off = is_inactive(file, symbol == NONE ? token : ix.decls[symbol].decl_token);
    const ni_decl_t *s = symbol == NONE ? nullptr : &ix.decls[symbol];
    bool whole = s && !(ix.is_class(*s) || s->kind == CBM_SYM_ENUM || s->kind == CBM_SYM_NAMESPACE);
    b.whole = whole;
    if (whole) {
        const uint16_t *t = ix.tokens + ix.files[file].tokens;
        b.first = s->decl_token;
        b.first -= (s->flags & CBM_SYMF_VIA_MACRO) && b.first && t[b.first] == '('; // with the name of the macro
        b.last = s->end_token;
        b.context.scope = s->kind == CBM_SYM_MACRO ? 0 : s->scope;
        b.context.declaration = symbol;
        if (s->marks & CBM_PLACE_QUALIFIED) {
            b.context.scope = find_scope(s->scope, file);
        }
        if (s->parent != NONE && s->kind != CBM_SYM_MACRO && !(s->marks & CBM_PLACE_QUALIFIED) &&
            ix.is_class(ix.decls[s->parent])) {
            b.context.self.kind = T_CLASS;
            b.context.self.symbol = s->parent;
        }
        if (is_function_kind(s->kind)) {
            Function f = function(symbol);
            b.context.constant = f.known && file_view(file).at(f.close + 1) == K_CONST;
            b.last += b.last < ix.files[file].token_count; // the closing brace may be left out by the scanner
            if (uint32_t cls = class_of_method(symbol); cls != NONE) {
                b.context.scope = ix.decls[cls].inner;
                b.context.self.kind = T_CLASS;
                b.context.self.symbol = cls;
            }
        }
    } else { // the declaration around the place
        enum { REACH = 400 };
        View v = file_view(file);
        auto ends = [&](uint16_t t) { return t == ';' || t == '{' || t == '}' || t == TK_LINE_END; };
        b.first = b.last = token;
        while (b.first > 0 && token - b.first < REACH && !ends(v.t[b.first - 1])) {
            b.first--;
        }
        while (b.last < v.count && b.last - token < REACH && !ends(v.t[b.last])) {
            b.last++;
        }
        b.last = std::max(b.last, token + 1);
        if (v.at(token) == '{') { // a list in a macro call at file level: "TEST_VALUES(FItem{1, {2, 3}})"
            b.first = std::min(b.first, list_start(v, token));
            b.last = std::max(b.last, std::min(skip_group(v, token) + 1, v.count));
        }
        b.context.scope = s ? s->inner : 0;
        b.context.declaration = symbol;
    }
    copy_tokens(file_view(file), b.first, b.last, b);
    b.match = match_brackets(b.tokens);
    b.view.match = b.match.data();
    if (whole) {
        if ((s->flags & CBM_SYMF_VIA_MACRO) && is_function_kind(s->kind)) {
            read_made_parameters(b);
        }
        find_locals(b, s->kind, b.index_of(s->name_token), s->body_token == NONE ? NONE : b.index_of(s->body_token));
    }
    if (uint32_t cls = whole ? class_of_method(symbol) : uint32_t(NONE); cls != NONE) {
        uint32_t name = ix.find_name(cbm_refs_method.parameter);
        b.locals.insert(b.locals.begin(),
                        Local{name, 0, b.view.count, NONE, NONE, 0, 0, LOCAL_PLAIN, 2, method_parameter(cls), true});
    }
}

void Resolver::load(uint32_t file, const Written &w, Body &b, std::vector<uint32_t> &at) {
    uint32_t count = ix.files[file].token_count;
    load(file, w.old == NONE ? 0 : ix.decls[w.old].decl_token, w.old, b); // for the context
    if (w.old == NONE) {
        b.context.scope = find_scope(w.scope, file);
        if (w.self != NONE) {
            b.context.self.kind = T_CLASS;
            b.context.self.symbol = w.self;
        }
    }
    last_bracket = {};
    b.locals.clear();
    b.known.clear();
    b.lists.clear();
    b.operands.clear();
    b.results.clear();
    b.formulas.clear();
    b.whole = w.whole;
    copy_tokens(w.text, w.first, w.last, b);
    b.match = match_brackets(b.tokens);
    b.view.match = b.match.data();
    if (w.whole) {
        find_locals(b, w.kind, w.name == NONE ? NONE : b.index_of(w.name), w.body == NONE ? NONE : b.index_of(w.body));
    }
    // Some rules look at the tokens around a place in the file: what is the same at the start and
    // the end gets its place there, the rest that of the first difference.
    at = b.origin;
    uint32_t from = w.old == NONE || !w.whole ? 0 : ix.decls[w.old].decl_token, same = 0, tail = 0;
    uint32_t to = w.old == NONE || !w.whole ? 0 : std::min(ix.decls[w.old].end_token, count);
    View old = file_view(file);
    auto equal = [&](uint32_t a, uint32_t b) {
        return old.is_name(a) ? w.text.is_name(b) && old.name(a) == w.text.name(b) : old.t[a] == w.text.t[b];
    };
    while (from + same < to && w.first + same < w.last && equal(from + same, w.first + same)) {
        same++;
    }
    while (from + same + tail < to && w.first + same + tail < w.last && equal(to - 1 - tail, w.last - 1 - tail)) {
        tail++;
    }
    for (uint32_t &origin : b.origin) {
        origin = origin < w.first + same   ? origin - w.first + from
                 : origin >= w.last - tail ? to - (w.last - origin)
                                           : std::min(from + same, count ? count - 1 : 0);
    }
}

Use Resolver::resolve_at(Body &b, uint32_t i) {
    return resolve_with(b, [&] { return resolve_once(b, i); });
}

Use Resolver::resolve_macro(uint32_t file, uint32_t name) {
    Use use;
    use.symbol = name != NONE && shared.is_macro(name) ? macro_definition(name, file) : uint32_t(NONE);
    use.decided = use.symbol != NONE;
    use.kind = use.decided ? USE_MACRO : USE_UNKNOWN;
    use.why = use.decided ? WHY_NONE : WHY_BRANCH;
    use.likely = use.decided && !knows_macro(use.symbol, file);
    return use;
}

std::vector<uint32_t> Resolver::local_places(Body &b, uint32_t i) {
    std::vector<uint32_t> out;
    body = &b;
    uint32_t name = b.view.name(i);
    const Local *local = find_local(name, i);
    for (uint32_t k = 0; local && k < b.view.count; k++) {
        uint16_t before = k ? b.view.t[k - 1] : uint16_t(0);
        if (b.view.name(k) != name || find_local(name, k) != local ||
            (k != local->at && (before == '.' || before == TK_ARROW || before == TK_SCOPE)) ||
            initializes(b.file, b.origin[k], b.symbol)) {
            continue;
        }
        k == local->at ? void(out.insert(out.begin(), k)) : out.push_back(k);
    }
    body = nullptr;
    return out;
}

bool Resolver::is_local_changed(Body &b, uint32_t i) {
    body = &b;
    start_place();
    bool changed = is_assigned(b.view, i) || is_written_argument(b, i);
    body = nullptr;
    return changed;
}

Type Resolver::local_value(Body &b, uint32_t i) {
    Type t;
    resolve_with(b, [&] {
        Local *local = find_local(b.view.name(i), i);
        t = local ? local_type(*local) : Type();
        return Use();
    });
    return t;
}

Type Resolver::symbol_value(uint32_t symbol) {
    Type t;
    bool function = is_function_kind(ix.decls[symbol].kind);
    try_hard([&] { t = function ? result_type(symbol, nullptr) : value_type(symbol, nullptr); });
    return t;
}

} // namespace refs

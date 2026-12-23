// Operators written with a sign: which function "a == b", "Ar << x" or "p->x" calls, and what comes out.
#include "refs/refs_shared.h"

#include <algorithm>
#include <climits>

namespace refs {

// ---- syntax ----

bool Resolver::is_sign(uint16_t t) {
    static const std::vector<bool> known = [] {
        std::vector<bool> out(CBM_FIRST_NAME);
        for (uint16_t token : {'*', '&', '-', '+', '/', '%', '^', '|', '<', '>', '=', '[', '(', '!', '~'}) {
            out[token] = true;
        }
        for (int token : {TK_ARROW, TK_AND, TK_OR, TK_COMPARE, TK_ASSIGN_OP, TK_INCDEC, TK_SHIFT_LEFT}) {
            out[size_t(token)] = true;
        }
        return out;
    }();
    return t < CBM_FIRST_NAME && known[t];
}

int Resolver::operator_level(const View &v, uint32_t i, uint32_t &length) {
    length = 1;
    switch (v.at(i)) {
    case '=':
    case TK_ASSIGN_OP:
        return LEVEL_ASSIGN;
    case TK_OR:
        return 3;
    case TK_AND:
        return 4;
    case '|':
        return 5;
    case '^':
        return 6;
    case '&':
        return 7;
    case TK_COMPARE:
        return 8;
    case '>':
        if (v.at(i + 1) == '>') {
            length = 2;
            return 10;
        }
        return 9;
    case '<':
        return 9;
    case TK_SHIFT_LEFT:
        return 10;
    case '+':
    case '-':
        return 11;
    case '*':
    case '/':
    case '%':
        return 12;
    default:
        return 0;
    }
}

static bool is_control(uint16_t t) {
    return t == K_IF || t == K_WHILE || t == K_FOR || t == K_SWITCH || t == K_CATCH;
}

Resolver::NameIs Resolver::name_is(const View &v, uint32_t i) {
    if (uint32_t place = place_in_body(v, i); place != NONE && (!i || v.t[i - 1] != TK_SCOPE)) {
        if (Local *local = find_local(v.name(i), place)) {
            return local->kind == LOCAL_ALIAS || local->kind == LOCAL_CLASS ? IS_TYPE : IS_VALUE;
        }
    }
    bool is_type = false;
    if ((!i || v.t[i - 1] != TK_SCOPE) && is_template_parameter(v.name(i), body->context, &is_type)) {
        return is_type ? IS_TYPE : IS_VALUE;
    }
    Use use = resolve_in(*body, v, i);
    switch (use.kind) {
    case USE_TYPE:
    case USE_CONSTRUCT:
    case USE_NAMESPACE:
        return IS_TYPE;
    case USE_CALL:
    case USE_FUNCTION:
        return IS_TEMPLATE;
    case USE_VALUE: // "template <class T> constexpr bool TIsPod_V"
        return use.symbol != NONE && ix.decls[use.symbol].flags & CBM_SYMF_TEMPLATE ? IS_TEMPLATE : IS_VALUE;
    case USE_MACRO:
        return use.symbol != NONE && takes_arguments(use.symbol) ? IS_TEMPLATE : IS_UNKNOWN;
    default:
        return IS_UNKNOWN;
    }
}

bool Resolver::is_bracket(const View &v, uint32_t i) {
    if (v.t[0] == '<' && (!i || skip_angles(v, 0, true) == i + 1)) {
        return true; // "template <...>": a function begins behind the word
    }
    if (v.t[i] == '>') {
        i = angles_start(v, i);
    } else if (!skip_angles(v, i)) {
        return false;
    }
    if (!i) {
        return false;
    }
    uint16_t before = v.t[i - 1];
    return (before >= K_DYNAMIC_CAST && before <= K_CONST_CAST) || before == K_TEMPLATE || before == ']' ||
           (before >= CBM_FIRST_NAME && name_is(v, i - 1) != IS_VALUE);
}

bool Resolver::ends_type(const View &v, uint32_t i) {
    while (i && (v.t[i] == '*' || v.t[i] == '&' || v.t[i] == TK_AND)) {
        i--;
    }
    uint16_t t = v.t[i];
    if ((t >= K_VOID && t <= K_VOLATILE && t != K_DECLTYPE) || t == K_TYPENAME) {
        return true;
    }
    if (t == '>') {
        uint32_t open = angles_start(v, i);
        return open && v.t[open - 1] >= CBM_FIRST_NAME && name_is(v, open - 1) == IS_TYPE;
    }
    return t >= CBM_FIRST_NAME && name_is(v, i) == IS_TYPE;
}

bool Resolver::ends_operand(const View &v, uint32_t i) {
    uint16_t t = v.t[i];
    if (t == TK_INCDEC) {
        return i && ends_operand(v, i - 1);
    }
    if (t == ')') {
        uint32_t open = v.match[i];
        if (open == NONE || !open) {
            return true;
        }
        uint16_t before = v.t[open - 1];
        if (is_control(before) || (before == K_CONSTEXPR && open > 1 && v.t[open - 2] == K_IF)) {
            return false;
        }
        bool call = before >= CBM_FIRST_NAME || before == ')' || before == ']' || before == '>' || before == '}';
        return call || i == open + 1 || !ends_type(v, i - 1); // "(FType)x"
    }
    if (t == '}') {
        uint32_t open = v.match[i];
        return open != NONE && open && ends_type(v, open - 1); // FType{}
    }
    return t >= CBM_FIRST_NAME || t == ']' || (t >= TK_NUMBER && t <= TK_ONE) || (t >= K_THIS && t <= K_FALSE) ||
           (t == '>' && angles_start(v, i));
}

uint32_t Resolver::operand_start(const View &v, uint32_t i, int level) {
    enum { LONGEST = 200 };
    for (int count = 0; count < LONGEST && i; count++) {
        uint32_t start = expression_start(v, i - 1);
        if (start == NONE) {
            return NONE;
        }
        while (start) { // what belongs to this operand only: "-x", "(FType)x"
            uint16_t t = v.t[start - 1];
            bool prefix = t == '!' || t == '~' || t == '-' || t == '+' || t == '*' || t == '&' || t == TK_INCDEC;
            if (prefix && (start < 2 || !ends_operand(v, start - 2))) {
                start--;
            } else if (t == ')' && v.match[start - 1] != NONE && !ends_operand(v, start - 1) &&
                       !(v.match[start - 1] && is_control(v.t[v.match[start - 1] - 1]))) {
                start = v.match[start - 1];
            } else {
                break;
            }
        }
        if (!start) {
            return start;
        }
        uint32_t length, before = start - 1;
        before -= before && v.t[before] == '>' && v.t[before - 1] == '>'; // ">>"
        int other = operator_level(v, before, length);
        if (!other || other < level || !before || is_bracket_at(v, before)) {
            return start;
        }
        i = before;
    }
    hit_limit();
    return NONE;
}

uint32_t Resolver::formula_start(const View &v, uint32_t i) {
    while (i-- > 0) {
        uint16_t t = v.t[i];
        if (t == ')' || t == ']' || t == '}') {
            uint32_t open = v.match[i];
            uint16_t before = open == NONE || !open ? uint16_t(0) : v.t[open - 1];
            if (!before || (t == ')' && (is_control(before) || before == K_CONSTEXPR)) ||
                (t == '}' && before < CBM_FIRST_NAME && before != '>')) {
                return i + 1; // "if (a) b * c", "{ ... } a * b"
            }
            i = open;
        } else if (t == '(' || t == '[' || t == '{' || t == ';' || t == ',' || t == '?' || t == ':' || t == '=' ||
                   t == TK_ASSIGN_OP || (t >= K_DELETE && t <= K_THROW)) {
            return i + 1;
        }
    }
    return 0;
}

// Works out the whole formula at once: one operator after the other would read a long one again and again. NULL if that
// does not lead to the operator at i.
const Body::Operands *Resolver::find_operands(Body &b, uint32_t i) {
    auto it = b.operands.find(i);
    uint32_t start = it == b.operands.end() ? formula_start(b.view, i) : uint32_t(NONE), next = 0;
    if (it == b.operands.end() && b.formulas.insert(start).second) {
        uint32_t own_work = work, own_total = total;
        bool before = limited;
        limited = false;
        work = total = 0;
        if (start < i) {
            expression(b.view, start, b.view.count, b.context, next);
        }
        work = own_work;
        total = own_total;
        limited = before;
        it = b.operands.find(i);
    }
    return it == b.operands.end() ? nullptr : &it->second;
}

// A '<' or '>' that is no operator.
bool Resolver::is_bracket_at(const View &v, uint32_t i) {
    return (v.t[i] == '<' || v.t[i] == '>') && is_bracket(v, i);
}

bool Resolver::initializes(const View &v, uint32_t i) const {
    uint32_t name = i ? i - 1 : 0;
    while (name && v.t[name] == ']' && v.match[name] != NONE && v.match[name]) { // Name[2] = {...}
        name = v.match[name] - 1;
    }
    uint16_t before = name ? v.t[name - 1] : uint16_t(0);
    if (v.t[name] == K_AUTO || v.t[name] == '&' || v.t[name] == TK_AND || v.t[name] == '[') {
        return true; // auto [A, B] = ..., [=]
    }
    if (before == '.' && name > 1 && (v.t[name - 2] == '{' || v.t[name - 2] == ',')) {
        return true; // {.Name = 1}
    }
    uint32_t place = place_in_body(v, name);
    return place != NONE && std::any_of(body->locals.begin(), body->locals.end(),
                                        [&](const Local &l) { return l.at == place && l.name == v.name(name); });
}

// The name at i, which '(' follows, is known, but never as a value: a function, a macro or a type. Nearly all calls are
// like that, so it is worth a look before the types are worked out.
bool Resolver::calls_function(const View &v, uint32_t i) {
    if (v.t[i] == '>') { // "f<int>(", "static_cast<int>("
        uint32_t open = angles_start(v, i);
        if (open && v.t[open - 1] >= K_DYNAMIC_CAST && v.t[open - 1] <= K_CONST_CAST) {
            return true;
        }
        i = open ? open - 1 : i;
    } else if (v.t[i] == ']') { // "[this]("
        uint32_t open = v.match ? v.match[i] : uint32_t(NONE);
        return open != NONE && (!open || !ends_operand(v, open - 1));
    }
    enum : uint32_t { VALUES = 1u << CBM_SYM_FIELD | 1u << CBM_SYM_PROPERTY | 1u << CBM_SYM_VARIABLE };
    uint32_t kinds = v.is_name(i) ? ix.kinds_of(v.name(i)) : 0, place = place_in_body(v, i);
    bool member = i && (v.t[i - 1] == '.' || v.t[i - 1] == TK_ARROW || v.t[i - 1] == TK_SCOPE);
    if (!kinds || (!member && place != NONE && find_local(v.name(i), place))) {
        return false;
    }
    if (kinds & VALUES) { // in one class it is a function, in another one a field
        NameIs is = name_is(v, i);
        return is == IS_TEMPLATE || is == IS_TYPE;
    }
    return true;
}

// Of "Name" in "a.Name(1)": postfix() would give what the call gives.
Type Resolver::called_member(const View &v, uint32_t i, const Context &c) {
    Type t = type_before(v, i - 1, c, nullptr);
    t = v.t[i - 1] == TK_ARROW ? pointee(t) : t;
    t.pointers = 0;
    if (t.kind != T_CLASS) {
        return t;
    }
    Found f;
    Type r;
    if (!find_member(t, v.name(i), WANT_ANY, c.file, f)) {
        r.why = f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why;
        return r;
    }
    if (f.made) {
        return made_member_type(f.owner, *f.made, v.name(i));
    }
    r.kind = T_FUNCTION;
    for (uint32_t s : f.group) {
        if (is_value_kind(ix.decls[s].kind)) {
            r = value_type(s, &f.owner);
            r.constant |= t.constant && !r.pointers && !r.ref && !is_mutable(s);
            r.likely |= t.likely || f.likely;
            break;
        }
    }
    return r;
}

// "FType() = default;", "= delete;", "virtual void f() = 0;"
bool Resolver::ends_declaration(const Body &b, uint32_t i) const {
    uint16_t next = b.view.at(i + 1);
    return next == K_DEFAULT || next == K_DELETE ||
           (next >= TK_NUMBER && next <= TK_ONE && b.view.at(i + 2) == ';' && ix.decls[b.symbol].body_token == NONE);
}

// Numbers, pointers and enumerations are compared by the language itself: that is preferred to a template that would
// take them only because it takes everything.
bool Resolver::takes_everything(uint32_t function, const std::vector<Type> &types) {
    std::vector<Type> own;
    const std::vector<Type> &wanted = parameters(function, Type(), own);
    for (size_t i = 0; i < types.size(); i++) {
        const Type &t = types[i];
        bool plain = t.pointers || t.kind == T_BUILTIN || is_enum(t);
        if (!plain || i >= wanted.size() || wanted[i].kind != T_PARAM || wanted[i].pointers) {
            return false;
        }
    }
    return true;
}

const std::vector<uint32_t> &Resolver::needs_of(uint32_t function) {
    if (const std::vector<uint32_t> *known = shared.needs.find(function)) {
        return *known;
    }
    std::vector<uint32_t> out, names;
    const ni_decl_t &d = ix.decls[function];
    View v = file_view(d.file);
    Function f = this->function(function);
    for (uint32_t i = f.open + 1; f.known && i < f.close; i++) {
        if (v.is_name(i) && (v.at(i + 1) == ',' || i + 1 == f.close)) {
            names.push_back(v.name(i));
        }
    }
    for (uint32_t i = d.body_token; d.body_token != NONE && i + 3 < d.end_token; i++) {
        if (v.is_name(i) && v.t[i + 1] == '.' && v.is_name(i + 2) && v.t[i + 3] == '(' && v.t[i - 1] != '.' &&
            std::find(names.begin(), names.end(), v.name(i)) != names.end()) {
            out.push_back(v.name(i + 2));
        }
    }
    return *shared.needs.store(function, std::move(out));
}

bool Resolver::is_meant(uint32_t function, const std::vector<Type> &types, const Context &c) {
    std::vector<Type> own;
    const std::vector<Type> &all = parameters(function, Type(), own);
    if (all.empty() ||
        !std::all_of(all.begin(), all.end(), [](const Type &t) { return t.kind == T_PARAM && !t.pointers; })) {
        return true;
    }
    uint32_t scope = ix.decls[function].scope;
    bool seen = is_within(c.scope, scope), has_class = false, fits = needs_of(function).empty();
    for (const Type &t : types) {
        fits |= t.kind != T_CLASS && t.kind != T_BUILTIN && !t.pointers; // unknown: it may have them
        if (!is_object(t) || is_enum(t)) {
            continue;
        }
        has_class = true;
        seen |= is_within(ix.decls[t.symbol].scope, scope);
        for (uint32_t name : needs_of(function)) {
            Found f;
            fits |= find_member(t, name, WANT_FUNCTION, c.file, f);
        }
    }
    read_usings(c.file);
    for (const Using &u : usings) {
        seen |= u.name == NONE && u.scope == scope && is_within(c.scope, u.within);
    }
    return has_class && seen && fits;
}

// ---- which function ----

uint32_t Resolver::operator_key(uint32_t symbol, size_t parameter) {
    std::vector<Type> types;
    try_hard([&] {
        std::vector<Type> own;
        types = function(symbol).known ? parameters(symbol, Type(), own) : own;
    });
    if (parameter >= types.size()) {
        return Shared::KEY_NOTHING;
    }
    const Type &t = types[parameter];
    return t.pointers || t.kind == T_FUNCTION ? Shared::KEY_POINTER
           : t.kind == T_BUILTIN              ? Shared::KEY_BUILTIN
           : t.kind == T_CLASS                ? ix.decls[real_class(t.symbol)].name
           : t.kind == T_NAMED                ? t.name
                                              : Shared::KEY_ANY;
}

// The names under which a type is found in the table: of its class and the bases.
void Resolver::keys_of(const Type &t, uint32_t file, std::vector<uint32_t> &keys) {
    enum { MOST = 60 };
    keys.push_back(Shared::KEY_ANY);
    if (t.pointers || t.kind == T_FUNCTION || t.kind == T_LAMBDA) {
        keys.push_back(Shared::KEY_POINTER);
    } else if (t.kind == T_BUILTIN) {
        keys.push_back(Shared::KEY_BUILTIN);
    } else if (t.kind == T_NAMED) {
        keys.push_back(t.name);
    } else if (t.kind == T_CLASS) {
        std::vector<Type> above = {t};
        for (size_t i = 0; i < above.size() && i < MOST; i++) {
            uint32_t name = ix.decls[real_class(above[i].symbol)].name;
            if (std::find(keys.begin(), keys.end(), name) == keys.end()) {
                keys.push_back(name);
            }
            add_bases(above, i, file);
        }
    }
}

// `types`: of all operands. Symbol NONE: there is none that fits.
Resolver::Candidate Resolver::find_operator(uint32_t name, const std::vector<Type> &types, const Context &c) {
    enum { OBJECT = 6 * FIT, FEW = 400 };
    Candidate best = {NONE, Type(), false, INT_MIN};
    if (name == NONE || types.empty()) {
        return best;
    }
    auto consider = [&](uint32_t s, const Type &owner, int score, size_t first) {
        Function f = function(s);
        size_t given = types.size() - first;
        if (f.known && (given < f.min_args || given > f.max_args)) {
            return;
        }
        if (f.known) {
            std::vector<Type> own;
            const std::vector<Type> &wanted = parameters(s, owner, own);
            for (size_t i = 0; i < given && i < wanted.size(); i++) {
                if (is_enum(wanted[i]) && is_enum(types[first + i]) &&
                    !same_class(wanted[i].symbol, types[first + i].symbol)) {
                    return; // no enumeration is converted to another one: many are called "Type"
                }
            }
            if (owner.kind != T_CLASS && !is_meant(s, types, c)) {
                return;
            }
            int fit = judge_arguments(s, wanted, types.data() + first, given);
            if (fit <= HOPELESS) {
                return;
            }
            score += fit;
        }
        if (score > best.score) {
            best = {s, owner, true, score};
        }
    };
    if (is_object(types[0])) {
        Found f;
        bool delegate = ix.decls[types[0].symbol].kind == CBM_SYM_DELEGATE; // another name for a template
        if (name == n_assign && !delegate) { // the one of a base class is hidden by the one that the compiler makes
            uint32_t cls = real_class(types[0].symbol);
            f.group = group(ix.decls[cls].inner, name);
            f.owner = types[0];
            f.owner.pointers = 0;
        } else {
            find_member(types[0], name, WANT_FUNCTION, c.file, f);
        }
        for (uint32_t s : f.group) {
            if (is_function_kind(ix.decls[s].kind) && !is_repeated(s)) {
                function(s);
                if (int object = judge_object(s, f.owner); object > MISFIT) {
                    consider(s, f.owner, OBJECT + object, 1);
                }
            }
        }
        if (name == n_assign && !delegate && best.symbol != NONE && types.size() == 2 && is_object(types[1]) &&
            same_class(types[0].symbol, types[1].symbol)) { // a = b of one type: only if somebody wrote that one
            std::vector<Type> own;
            const std::vector<Type> &wanted = parameters(best.symbol, best.owner, own);
            if (!wanted.empty() && !(is_object(wanted[0]) && same_class(wanted[0].symbol, types[1].symbol))) {
                best.symbol = NONE;
            }
        }
    }
    auto table = shared.operators.find(name);
    if (table == shared.operators.end()) {
        return best;
    }
    std::vector<uint32_t> first, second;
    keys_of(types[0], c.file, first);
    if (types.size() > 1) {
        keys_of(types[1], c.file, second);
    } else {
        second.push_back(Shared::KEY_NOTHING);
    }
    auto consider_all = [&](const std::vector<uint32_t> &symbols, bool vague) {
        for (uint32_t s : symbols) {
            uint32_t there = ix.decls[s].file;
            bool known = knows(c.file, there); // else no template that takes everything
            if (wanted(s, WANT_FUNCTION, c.file) && (known || (!vague && is_around(c.file, there)))) {
                consider(s, Type(), sees(c.file, there) ? 0 : known ? -FIT : -3 * FIT, 0);
            }
        }
    };
    for (uint32_t a : first) {
        for (uint32_t b : second) {
            auto it = table->second.by_types.find(uint64_t(a) << 32 | b);
            if (it != table->second.by_types.end()) {
                consider_all(it->second, a == Shared::KEY_ANY || b == Shared::KEY_ANY);
            }
        }
    }
    if (best.symbol == NONE && is_object(types[0])) { // the other operand is converted
        auto it = table->second.by_first.find(ix.decls[real_class(types[0].symbol)].name);
        if (it != table->second.by_first.end() && it->second.size() <= FEW) {
            consider_all(it->second, false);
        }
    }
    return best;
}

static Type builtin(uint32_t keyword) {
    Type t;
    t.kind = T_BUILTIN;
    t.symbol = keyword;
    t.name = 0;
    return t;
}

static int rank_of(const Type &t) { // of arithmetic conversions
    return t.symbol == K_DOUBLE ? 5 : t.symbol == K_FLOAT ? 4 : t.name & 4 ? 3 : t.symbol == K_LONG ? 2 : 1;
}

// What "left sign right" gives; with one operand `right` is unknown.
Type Resolver::operated(const View &v, uint32_t sign, const Type &left, const Type &right, const Context &c) {
    uint16_t t = v.at(sign);
    if (t == TK_COMPARE || t == TK_AND || t == TK_OR || t == '<' || (t == '>' && v.at(sign + 1) != '>')) {
        return builtin(K_BOOL);
    }
    bool one = right.kind == T_UNKNOWN && right.why == WHY_NONE;
    if (!is_object(left) && !is_object(right)) {
        if (left.pointers && right.pointers) {
            Type distance = builtin(K_LONG);
            distance.name = 4;
            return distance;
        }
        bool numbers = left.kind == T_BUILTIN && right.kind == T_BUILTIN;
        bool shift = t == '>' || t == TK_SHIFT_LEFT;
        Type result =
            !left.pointers && !one && !shift && (right.pointers || (numbers && rank_of(right) > rank_of(left))) ? right
                                                                                                                : left;
        result.ref = NO_REF;
        result.constant &= result.pointers != 0;
        return result;
    }
    std::vector<Type> types = {left};
    if (!one) {
        types.push_back(right);
    }
    uint32_t name = shared.signs[t].empty() ? uint32_t(NONE) : shared.signs[t][0].name; // of ">>" and ">" the first
    if (t < CBM_FIRST_NAME && !too_deep(MOST_DEPTH)) {
        depth++;
        Candidate chosen = find_operator(name, types, c);
        Type result;
        if (chosen.symbol != NONE) {
            bool member = chosen.owner.kind == T_CLASS;
            types.erase(types.begin(), types.begin() + member);
            result = result_type(chosen.symbol, member ? &chosen.owner : nullptr, nullptr, 0, &types);
        }
        depth--;
        if (result.kind != T_UNKNOWN && result.kind != T_NAMED && result.kind != T_PARAM) {
            return result;
        }
    }
    return is_object(left) ? left : right; // 2.f * Vector
}

// ---- a place ----

// The operator whose sign starts at token i of the body.
Sign Resolver::written_sign(Body &b, uint32_t i, Reason &why) {
    const Sign none = {"", NONE};
    const std::vector<Sign> &all = shared.signs[b.view.t[i]];
    if (all.size() == 1) {
        return all[0];
    }
    if (b.view.t[i] == '>') {
        return all[b.view.at(i + 1) == '>' ? 0 : 1];
    }
    if (!source.load(ix, b.file)) {
        why = WHY_SOURCE;
        return none;
    }
    std::string_view text(source.at(b.origin[i]), size_t(source.end() - source.at(b.origin[i])));
    for (const Sign &s : all) {
        if (text.starts_with(s.text)) {
            return s;
        }
    }
    return none;
}

Use Resolver::resolve_sign_once(Body &b, uint32_t i, uint32_t wanted) {
    const View &v = b.view;
    const Context &c = b.context;
    uint16_t t = v.t[i], before = i ? v.t[i - 1] : uint16_t(0);
    Use use;
    auto undecided = [&](Reason why) {
        use.kind = USE_UNKNOWN;
        use.why = why ? why : WHY_EXPRESSION;
        return use;
    };
    auto why_unknown = [](const Type &type) {
        return type.kind == T_PARAM || type.kind == T_AUTO ? WHY_DEPENDENT : type.why ? type.why : WHY_TYPE_UNKNOWN;
    };
    if (!i || before == K_OPERATOR || (i > 1 && v.t[i - 2] == K_OPERATOR && (before == '>' || before == '(')) ||
        b.symbol == NONE || ix.decls[b.symbol].kind == CBM_SYM_MACRO || b.origin[i] == ix.decls[b.symbol].name_token) {
        return use; // "operator==" and "~FType" themselves
    }
    if (t == TK_ARROW && is_trailing(b, v, i)) {
        return use;
    }
    bool behind = ends_operand(v, i - 1);
    std::vector<Type> types;
    uint32_t next, length = 1;
    if (t == TK_ARROW || t == '[' || t == '(' || (t == TK_INCDEC && behind)) {
        if (!behind || before == TK_STRING || (t == '(' && (wanted != n_call || calls_function(v, i - 1)))) {
            return use;
        }
        if (Function own; t == '(' && is_function_kind(ix.decls[b.symbol].kind)) {
            own = function(b.symbol);
            if (own.known && own.open == b.origin[i]) {
                return use; // its parameters
            }
        }
        if (t != TK_INCDEC && before != ')' && before != ']' && (initializes(v, i) || ends_type(v, i - 1))) {
            return use; // FType Name[2]
        }
        bool member = t == '(' && i > 2 && v.is_name(i - 1) && (v.t[i - 2] == '.' || v.t[i - 2] == TK_ARROW);
        types.push_back(member ? called_member(v, i - 1, c) : type_before(v, i, c, nullptr));
        if (t == TK_INCDEC) {
            types.push_back(builtin(K_INT));
        } else if (t != TK_ARROW && is_object(types[0])) {
            for (const Type &type : argument_types(v, i, c)) {
                types.push_back(type);
            }
        }
    } else if (t == '!' || t == '~' || !behind) {
        if (t == '&' || t == TK_AND || t == '=' || t == '<' || t == '>' || t == TK_COMPARE || t == TK_ASSIGN_OP ||
            t == TK_SHIFT_LEFT || t == TK_OR || t == '/' || t == '%' || t == '^' || t == '|' ||
            (t == '~' && (before == '.' || before == TK_ARROW || before == TK_SCOPE || before == ';' || before == '{' ||
                          before == '}' || before == K_VIRTUAL))) {
            return use;
        }
        if (t == '*' && (before == '*' || before == '&' || before == K_CONST) && ends_type(v, i - 1)) {
            return use; // FType **Name
        }
        types.push_back(unary(v, i + 1, v.count, c, next));
    } else {
        int level = operator_level(v, i, length);
        if (!level || (t == '>' && before == '>' && !is_bracket(v, i - 1))) { // the second half of ">>"
            return use;
        }
        if (t == '=' && (!is_function_kind(ix.decls[b.symbol].kind) || initializes(v, i) || ends_declaration(b, i))) {
            return use;
        }
        if ((t == '<' || t == '>') && (is_bracket(v, i) || (length == 2 && is_bracket(v, i + 1)))) {
            return use;
        }
        if (t == '*' || t == '&' || t == TK_AND) { // "FType *Name", "FType &&"
            uint32_t name = i + 1;
            while (v.at(name) == '*' || v.at(name) == '&' || v.at(name) == K_CONST) {
                name++;
            }
            if ((v.is_name(name) && initializes(v, name + 1)) || ends_type(v, i - 1)) {
                return use;
            }
        }
        if (const Body::Operands *known = find_operands(b, i)) {
            types = {known->left, known->right};
        } else {
            uint32_t start = operand_start(v, i, level == LEVEL_ASSIGN ? level + 1 : level);
            if (start == NONE) {
                return undecided(WHY_EXPRESSION);
            }
            Type left = expression(v, start, i, c, next);
            if (next != i) {
                return undecided(left.why);
            }
            types.push_back(left);
            types.push_back(expression(v, i + length, v.count, c, next, level == LEVEL_ASSIGN ? level : level + 1));
        }
    }
    bool members_only = t == TK_ARROW || t == '[' || t == '(' || t == '=';
    if (std::none_of(types.begin(), types.begin() + (members_only ? 1 : ptrdiff_t(types.size())), is_object)) {
        for (const Type &type : types) {
            if (!type.pointers && type.kind != T_BUILTIN && type.kind != T_FUNCTION && type.kind != T_LAMBDA &&
                type.kind != T_LOCAL) {
                return undecided(why_unknown(type));
            }
        }
        return use;
    }
    // The source is only read if it matters.
    const std::vector<Sign> &all = shared.signs[t];
    bool several = all.size() > 1 && t != '>';
    Reason why = WHY_NONE;
    Sign written = {"", NONE};
    if (!several || wanted == NONE) {
        written = written_sign(b, i, why);
    }
    uint32_t name = several && wanted != NONE ? wanted : written.name;
    if (why) {
        return undecided(why);
    }
    if ((name == NONE && written.text != "!=") || (wanted != NONE && name != wanted)) {
        return use;
    }
    Candidate chosen = find_operator(name, types, c);
    if (chosen.symbol == NONE && written.text == "!=") { // since C++20 it is made of "a == b"
        chosen = find_operator(n_equal, types, c);
    }
    if (chosen.symbol == NONE) {
        bool plain = t == '=' || t == TK_AND || t == TK_OR || t == '!'; // made by the compiler, or after a conversion
        for (const Type &type : types) {
            plain |= is_object(type) && ix.decls[type.symbol].kind == CBM_SYM_ENUM;
        }
        return plain ? use : undecided(WHY_NO_MEMBER);
    }
    if ((t == TK_COMPARE || t == '<' || t == '>') && takes_everything(chosen.symbol, types)) {
        return use;
    }
    if (several && wanted != NONE) {
        written = written_sign(b, i, why);
        bool made = written.text == "!=" && wanted == n_equal && find_operator(written.name, types, c).symbol == NONE;
        if (why || (written.name != wanted && !made)) {
            return why ? undecided(why) : use;
        }
    }
    use.kind = USE_CALL;
    use.symbol = chosen.symbol;
    use.owner = chosen.owner.kind == T_CLASS ? chosen.owner.symbol : uint32_t(NONE);
    use.decided = use.called = true;
    use.likely = types[0].likely ||
                 (chosen.owner.kind != T_CLASS && !knows(c.file, ix.decls[chosen.symbol].file)); // of a namespace
    return use;
}

} // namespace refs

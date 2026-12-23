// Which places change a value: assignments, the members in front of a constructor's body, arguments that a macro
// assigns to. And which ones hand it to somebody who may change it.
#include "refs/refs_shared.h"

namespace refs {

// ---- members in front of a constructor's body ----

// The tokens are those of the file, with its preprocessor lines. `i`: behind the parameters. Is the name at `token` one
// of those in ": Field(1), Other{2} {"? Several branches of a condition can begin with a ':' of their own.
bool Resolver::is_in_initializers(const View &v, uint32_t i, uint32_t token) const {
    auto skip_lines = [&] {
        while (i < token && v.t[i] >= TK_DEFINE && v.t[i] <= TK_LINE_END) {
            bool whole = v.t[i] != TK_ELSE_IF && v.t[i] != TK_ENDIF;
            while (whole && i < token && v.t[i] != TK_LINE_END) {
                i++;
            }
            i++;
        }
    };
    for (; i < token && v.t[i] != ':'; i++) { // noexcept(true)
        if (v.t[i] == '{' || v.t[i] == ';') {
            return false;
        }
        i = v.t[i] == '(' ? skip_group(v, i) : i;
    }
    for (i++; i <= token;) {
        skip_lines();
        if (i < token && (v.t[i] == ':' || v.t[i] == ',')) {
            i++;
            continue;
        }
        uint32_t last = NONE;
        while (i <= token && (v.is_name(i) || v.t[i] == TK_SCOPE || v.t[i] == K_TEMPLATE || v.t[i] == K_TYPENAME)) {
            last = v.is_name(i) ? i : last;
            uint32_t behind = v.at(++i) == '<' ? skip_angles(v, i) : 0;
            i = behind ? behind : i;
        }
        if (last == NONE) {
            return false;
        }
        if (v.at(i) == '(' || v.at(i) == '{') { // else a macro stands between them
            if (last == token) {
                return true;
            }
            i = skip_group(v, i) + 1;
            i += v.at(i) == TK_ELLIPSIS;
        }
    }
    return false;
}

// "A::A(int X) : Field(X) {", also behind a macro that opens a class and its constructor. `around`: the symbol that the
// token stands in.
bool Resolver::initializes(uint32_t file, uint32_t token, uint32_t around) {
    View v = file_view(file);
    if (around == NONE || (v.at(token + 1) != '(' && v.at(token + 1) != '{')) {
        return false;
    }
    const ni_decl_t &d = ix.decls[around];
    if (is_function_kind(d.kind)) {
        if (d.body_token == NONE || token <= d.name_token || token >= d.body_token) {
            return false;
        }
        Function f = function(around);
        return f.known && token > f.close && is_in_initializers(v, f.close + 1, token);
    }
    if (!is_class_kind(d.kind) || !(d.flags & CBM_SYMF_VIA_MACRO) || v.at(d.decl_token) != '(' ||
        token <= d.decl_token) {
        return false;
    }
    uint32_t behind = skip_group(v, d.decl_token) + 1;
    return v.at(behind) == ':' && is_in_initializers(v, behind, token);
}

// The member that is initialized there: a parameter of the same name does not hide it.
bool Resolver::resolve_initialized(Body &b, uint32_t i, Use &use) {
    if (!initializes(b.file, b.origin[i], b.symbol)) {
        return false;
    }
    const Context &c = b.context;
    uint32_t name = b.view.name(i);
    Type self = own_class(c);
    Found f;
    if (self.symbol != NONE && find_member(self, name, WANT_VALUE, c.file, f)) {
        decide(use, f, b.view, i, c);
        use.kind = USE_VALUE;
        use.called = false;
        return true;
    }
    if (find_local(name, i) && (f = lookup(name, WANT_TYPE, c))) { // a base class
        decide(use, f, b.view, i, c);
        return true;
    }
    return false;
}

// ---- assignments ----

// Does the expression that ends with the name at i change? "a.x = 1", "x[0] += 1", "x >>= 1", "x++", "--a->x", "(x) =
// 1", but not "*x = 1".
bool Resolver::is_assigned(const View &v, uint32_t i, uint32_t begin) const {
    uint32_t next = i + 1, first = expression_start(v, i);
    first = first == NONE ? i : first;
    while (v.at(next) == '[') {
        next = skip_group(v, next) + 1;
    }
    while (first && v.t[first - 1] == '(' && v.at(next) == ')') {
        uint16_t t = first > begin + 1 ? v.t[first - 2] : uint16_t(0);
        bool plain = t == K_RETURN || t == K_ELSE || t == K_DO || (t < K_VOID && t != ')' && t != ']' && t != '>');
        if (!plain) {
            break; // f(x)
        }
        first--;
        next++;
    }
    uint16_t before = first ? v.t[first - 1] : uint16_t(0), after = v.at(next);
    bool designated = before == '.' && first > 1 && (v.t[first - 2] == '{' || v.t[first - 2] == ','); // {.x{1}}
    if (after == TK_INCDEC || (after == '{' && designated)) {
        return true;
    }
    bool shifted = after == '>' && v.at(next + 1) == TK_COMPARE && !angles_start(v, next); // ">>="
    if (after == '=' || after == TK_ASSIGN_OP || shifted) {
        return before != '*';
    }
    return before == TK_INCDEC && after != '.' && after != TK_ARROW && after != TK_SCOPE && after != '(';
}

bool Resolver::is_written_argument(Body &b, uint32_t i) {
    enum { MOST = 32 };
    const View &v = b.view;
    uint32_t next = i + 1, first = expression_start(v, i), argument, open;
    while (v.at(next) == '[') {
        next = skip_group(v, next) + 1;
    }
    if (first == NONE || !first || (v.t[first - 1] != '(' && v.t[first - 1] != ',') ||
        (v.at(next) != ')' && v.at(next) != ',')) {
        return false;
    }
    uint32_t macro = macro_around(b, first, argument, open);
    if (macro != NONE && argument < MOST && (written_parameters(macro) >> argument & 1)) {
        return true;
    }
    const Creator *creator = open ? shared.creator(v.name(open - 1)) : nullptr;
    return creator && creator->assigns == int(argument);
}

// Does the place change the value that is named there? See cbm_ref_hit_t.written.
bool Resolver::is_changed(Body &b, uint32_t token) {
    uint32_t i = b.index_of(token);
    if (i == NONE) {
        return false;
    }
    body = &b;
    start_place();
    bool changed = initializes(b.file, token, b.symbol) || is_assigned(b.view, i) || is_written_argument(b, i);
    body = nullptr;
    return changed;
}

// ---- what may change it out of sight ----

// "T &Name = x", "for (T &Name : x)", "[&Name = x]": a reference that can change it. `i`: where x starts.
bool Resolver::binds_reference(const Body &b, uint32_t i) const {
    const View &v = b.view;
    for (const Local &l : b.locals) {
        if (l.init != i || !l.at) {
            continue;
        }
        bool reference = false, constant = false;
        for (uint32_t k = l.type == NONE ? l.at - 1 : l.type; k < l.at; k++) {
            reference |= v.t[k] == '&' || v.t[k] == TK_AND;
            constant |= v.t[k] == K_CONST;
        }
        return reference && !constant;
    }
    return false;
}

static bool can_change(const Type &parameter) {
    return parameter.ref == LVALUE_REF ? parameter.pointers || !parameter.constant
                                       : parameter.ref == RVALUE_REF && parameter.kind == T_PARAM; // MoveTemp(x)
}

Access Resolver::access_of(Body &b, uint32_t token) {
    if (is_changed(b, token)) {
        return ACCESS_WRITE;
    }
    uint32_t i = b.index_of(token);
    Access access = ACCESS_READ;
    if (i != NONE) {
        resolve_with(b, [&] {
            access = access_once(b, i);
            return Use();
        });
    }
    return access;
}

Access Resolver::access_once(Body &b, uint32_t i) {
    const View &v = b.view;
    const Context &c = b.context;
    uint32_t next = i + 1, first = expression_start(v, i), commas;
    while (v.at(next) == '[') {
        next = skip_group(v, next) + 1;
    }
    if (first == NONE || !first) {
        return ACCESS_READ;
    }
    if (v.at(next) == '.') { // "x.y = 1", "x.f()"
        uint32_t last = next + 1;
        while (v.is_name(last) && v.at(last + 1) == '.') {
            last += 2;
        }
        if (!v.is_name(last)) {
            return ACCESS_READ;
        }
        if (call_open(v, last) == NONE) {
            return is_assigned(v, last) || is_written_argument(b, last) ? ACCESS_INSIDE : ACCESS_READ;
        }
        Use called = resolve_in(b, v, last);
        if (called.symbol == NONE || !is_function_kind(ix.decls[called.symbol].kind)) {
            return ACCESS_INSIDE;
        }
        Function f = function(called.symbol);
        bool constant = f.known && file_view(ix.decls[called.symbol].file).at(f.close + 1) == K_CONST;
        return constant ? ACCESS_READ : ACCESS_INSIDE;
    }
    uint16_t before = v.t[first - 1], after = v.at(next);
    if (after == TK_ARROW || after == '(') { // what it points to, or a call of it
        return ACCESS_READ;
    }
    if (before == '&' && (first < 2 || !ends_operand(v, first - 2))) {
        return ACCESS_HANDED;
    }
    if (before == '=' || before == ':' || before == '(' || before == '{') {
        if (binds_reference(b, first)) {
            return ACCESS_HANDED;
        }
    }
    if (before == K_RETURN) {
        bool function = b.symbol != NONE && is_function_kind(ix.decls[b.symbol].kind);
        return function && can_change(returned_type(v, first - 1, c)) ? ACCESS_HANDED : ACCESS_READ;
    }
    if (before == TK_SHIFT_LEFT || before == '&') { // Archive << x
        Use sign = resolve_sign_once(b, first - 1, NONE);
        std::vector<Type> own;
        if (sign.symbol == NONE || !function(sign.symbol).known) {
            return sign.kind == USE_UNKNOWN ? ACCESS_HANDED : ACCESS_READ;
        }
        const std::vector<Type> &all = parameters(sign.symbol, Type(), own);
        return !all.empty() && can_change(all.back()) ? ACCESS_HANDED : ACCESS_READ;
    }
    if ((before != '(' && before != ',') || (after != ')' && after != ',')) {
        return ACCESS_READ;
    }
    uint32_t open = bracket_around(v, first, commas);
    if (open == NONE || !open || v.t[open] != '(' || (!v.is_name(open - 1) && v.t[open - 1] != '>') ||
        (v.is_name(open - 1) && macro_here(v.name(open - 1), b.file))) {
        return ACCESS_READ;
    }
    Type parameter = parameter_type(v, open, commas, c);
    return parameter.kind == T_UNKNOWN || can_change(parameter) ? ACCESS_HANDED : ACCESS_READ;
}

} // namespace refs

// Types of expressions, and what a name in an expression means.
#include "refs/refs_shared.h"

#include "refs/refs_data.h"

#include <algorithm>

namespace refs {

static Type unknown(Reason why) {
    Type t;
    t.why = why;
    return t;
}
static Type builtin(uint32_t keyword, int pointers = 0) {
    Type t;
    t.kind = T_BUILTIN;
    t.symbol = keyword;
    t.name = 0;
    t.pointers = uint8_t(pointers);
    return t;
}
static Type number() { // the token does not tell float from double
    Type t = builtin(K_FLOAT);
    t.vague = true;
    return t;
}
static Type string(uint32_t keyword) {
    Type t = builtin(keyword, 1);
    t.constant = true;
    return t;
}
static bool known(const Type &t) {
    return t.kind != T_UNKNOWN && t.kind != T_NAMED;
}

static Type with_place(Type t, bool constant = false) { // the value of a variable, field ...
    t.constant |= constant && !t.pointers && t.ref == NO_REF;
    t.ref = LVALUE_REF;
    t.zero = false;
    return t;
}

// ---- locals ----

Local *Resolver::find_local(uint32_t name, uint32_t i) {
    if (!body || name == NONE) {
        return nullptr;
    }
    for (size_t k = body->locals.size(); k-- > 0;) {
        Local &l = body->locals[k];
        if (l.name == name && l.at <= i && i < l.end && (i == l.at || i >= l.hidden)) {
            return &l;
        }
    }
    return nullptr;
}

Type Resolver::local_type(Local &l) {
    if (l.state == 2) {
        return l.result;
    }
    if (l.state == 1 || depth > 30) {
        if (l.state != 1) {
            hit_limit();
        }
        return unknown(WHY_EXPRESSION);
    }
    l.state = 1;
    bool before = limited;
    limited = false;
    depth++;
    const View &v = body->view;
    uint32_t next = l.at;
    Type t;
    t.kind = T_AUTO;
    if (l.type != NONE) {
        t = parse_type(v, l.type, v.count, body->context, next, l.kind == LOCAL_ALIAS);
    }
    if (l.kind == LOCAL_BINDING) {
        t = l.init < v.count ? expression(v, l.init, v.count, body->context, next) : unknown(WHY_EXPRESSION);
        t = l.pointers ? range_element(t) : t;
        if (t.kind == T_CLASS && t.symbol == shared.pair_class && l.index < t.arg_count) {
            t = t.args[l.index];
        } else if (t.kind == T_CLASS) {
            const ni_decl_t &cls = ix.decls[t.symbol];
            uint32_t index = l.index;
            uint32_t s = t.symbol + 1, end = ix.files[cls.file].first + ix.files[cls.file].count;
            for (; s < end && ix.decls[s].decl_token < cls.end_token; s++) {
                if (ix.decls[s].parent == t.symbol && ix.decls[s].kind == CBM_SYM_FIELD && index-- == 0) {
                    break;
                }
            }
            bool found = s < end && ix.decls[s].parent == t.symbol;
            t = found ? value_type(s, &t) : unknown(WHY_NO_MEMBER);
        } else if (known(t)) {
            t = unknown(WHY_EXPRESSION);
        }
    } else if (t.kind == T_AUTO) {
        if (l.init == NONE || l.init >= v.count) {
            t = unknown(WHY_DEPENDENT); // auto parameter
        } else {
            bool constant = t.constant, reference = false;
            for (uint32_t i = next; i < l.at; i++) {
                reference |= v.t[i] == '&' || v.t[i] == TK_AND;
            }
            t = expression(v, l.init, v.count, body->context, next);
            t = l.kind == LOCAL_RANGE ? range_element(t) : t;
            t.constant = (t.constant && (reference || t.pointers)) || (constant && !t.pointers);
        }
    } else if (l.kind != LOCAL_ALIAS) {
        t.pointers = uint8_t(t.pointers + l.pointers);
        t.dimensions = l.type == NONE ? uint8_t(0) : dimensions(v, l.at + 1);
    }
    depth--;
    if (l.kind != LOCAL_ALIAS) {
        t = with_place(t);
    }
    l.state = limited ? 0 : 2; // the next try may find out more
    l.result = t;
    limited |= before;
    return t;
}

// ---- expressions ----

// Operators with a lower level than `least` end it.
Type Resolver::expression(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next, int least) {
    if (depth > 40 || too_much()) {
        hit_limit();
        next = end;
        return unknown(WHY_TOO_MUCH);
    }
    depth++;
    end = std::min(end, v.count);
    Type left = unary(v, i, end, c, next);
    uint32_t first = v.at(i + 1) == '(' ? v.name(i) : uint32_t(NONE);
    const Creator *creator = first != NONE ? shared.creator(first) : nullptr;
    if (creator && shared.shared_ref_class != NONE) {
        uint32_t ignored; // SNew(SType).Text(...): only behind the arguments comes the widget
        Type widget = parse_type(v, argument_at(v, i + 1, creator->type), end, c, ignored);
        left = Type();
        left.kind = T_CLASS;
        left.symbol = shared.shared_ref_class;
        left.args = keep(widget);
        left.arg_count = 1;
    }
    while (next < end && next > i) {
        uint32_t sign = next, after, length = 1;
        if (v.t[sign] == '?') {
            if (least > LEVEL_ASSIGN) {
                break;
            }
            Type yes = expression(v, sign + 1, end, c, after);
            left = yes;
            if (v.at(after) == ':') {
                Type no = expression(v, after + 1, end, c, next);
                left = known(yes) && !(yes.kind == T_BUILTIN && no.kind == T_CLASS) ? yes : no;
            } else {
                next = after;
            }
            break;
        }
        int level = operator_level(v, sign, length);
        if (!level || level < least) {
            break;
        }
        uint32_t operand = sign + length;
        Type right = expression(v, operand, end, c, after, level == LEVEL_ASSIGN ? level : level + 1);
        next = std::max(after, operand);
        if (is_kept(v, c)) {
            body->operands[sign] = {left, right};
        }
        if (level != LEVEL_ASSIGN) {
            left = operated(v, sign, left, right, c);
        }
        if (after <= operand) {
            break;
        }
    }
    depth--;
    return left;
}

Type Resolver::unary(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next) {
    next = i;
    if (i >= end || depth > 60) {
        if (i < end) {
            hit_limit();
        }
        return unknown(WHY_EXPRESSION);
    }
    depth++;
    Type t;
    switch (v.t[i]) {
    case '*':
        t = dereferenced(unary(v, i + 1, end, c, next));
        break;
    case '&':
        t = unary(v, i + 1, end, c, next);
        t.pointers++;
        t.dimensions = 0;
        t.ref = NO_REF;
        break;
    case '!':
        unary(v, i + 1, end, c, next);
        t = builtin(K_BOOL);
        break;
    case '-':
    case '+':
    case '~':
        t = unary(v, i + 1, end, c, next);
        t = is_object(t) ? operated(v, i, t, Type(), c) : t;
        break;
    case TK_INCDEC:
    case K_CO_AWAIT:
        t = unary(v, i + 1, end, c, next);
        break;
    case K_SIZEOF:
    case K_ALIGNOF:
        next = v.at(i + 1) == '(' ? skip_group(v, i + 1) + 1 : i + 2;
        t = builtin(K_LONG);
        break;
    case K_NEW: {
        uint32_t k = i + 1;
        if (v.at(k) == '(') {
            k = skip_group(v, k) + 1;
        }
        t = parse_type(v, k, end, c, next);
        t.pointers++;
        while (v.at(next) == '(' || v.at(next) == '[' || v.at(next) == '{') {
            next = skip_group(v, next) + 1;
        }
        break;
    }
    case '(': { // a cast?
        uint32_t close = skip_group(v, i), behind;
        uint16_t after = v.at(close + 1), first = v.at(i + 1);
        bool operand = after >= CBM_FIRST_NAME || after == '(' || after == K_THIS || after == K_NULLPTR ||
                       (after >= TK_NUMBER && after <= TK_ONE) || after == '&' || after == '*' || after == K_NEW ||
                       after == TK_SCOPE;
        bool type_like = (first >= K_VOID && first <= K_CONST) || first == TK_SCOPE || first == K_STRUCT ||
                         (v.is_name(i + 1) && !find_local(v.name(i + 1), i));
        if (operand && type_like && close > i + 1 && close < end) {
            uint16_t last = v.t[close - 1];
            Type cast = parse_type(v, i + 1, close, c, behind);
            if (behind == close && (known(cast) || last == '*') &&
                (cast.kind == T_BUILTIN || cast.pointers || after == '(' || after >= CBM_FIRST_NAME)) { // no "(A) * b"
                uint32_t ignored;
                unary(v, close + 1, end, c, ignored);
                next = ignored;
                t = cast;
                break;
            }
        }
        t = postfix(v, i, end, c, next);
        break;
    }
    default:
        t = postfix(v, i, end, c, next);
    }
    depth--;
    return t;
}

Type Resolver::primary(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next) {
    uint16_t t = v.at(i);
    next = i + 1;
    if (t >= CBM_FIRST_NAME || t == TK_SCOPE) {
        return named(v, i, end, c, next);
    }
    if (t >= K_VOID && t <= K_AUTO) {
        Type r = parse_type(v, i, end, c, next);
        if (v.at(next) == '(' || v.at(next) == '{') {
            next = skip_group(v, next) + 1;
        }
        return r;
    }
    switch (t) {
    case K_THIS: {
        Type r = c.self;
        if (r.kind != T_CLASS) {
            r = Type();
            r.symbol = class_of_scope(c.scope, c.file);
            r.kind = r.symbol == NONE ? T_UNKNOWN : T_CLASS;
            r.why = r.symbol == NONE ? WHY_NAME_UNKNOWN : WHY_NONE;
        }
        r.pointers = 1;
        r.ref = NO_REF;
        r.constant = c.constant;
        return r;
    }
    case '(': {
        uint32_t close = skip_group(v, i), inner;
        next = close + 1;
        return expression(v, i + 1, close, c, inner);
    }
    case K_DYNAMIC_CAST:
    case K_STATIC_CAST:
    case K_REINTERPRET_CAST:
    case K_CONST_CAST: {
        uint32_t behind = v.at(i + 1) == '<' ? skip_angles(v, i + 1) : 0, inner;
        if (!behind) {
            return unknown(WHY_EXPRESSION);
        }
        next = v.at(behind) == '(' ? skip_group(v, behind) + 1 : behind;
        return parse_type(v, i + 2, behind - 1, c, inner);
    }
    case '[': { // a lambda
        uint32_t close = skip_group(v, i), k = close + 1;
        if (v.at(k) == '(') {
            k = skip_group(v, k) + 1;
        }
        Type r;
        r.kind = T_LAMBDA;
        for (uint32_t limit = k + 40; k < end && k < limit && v.t[k] != '{'; k++) {
            if (v.t[k] == TK_ARROW) {
                uint32_t inner;
                r.args = keep(parse_type(v, k + 1, end, c, inner));
            }
        }
        next = v.at(k) == '{' ? skip_group(v, k) + 1 : k;
        if (v.at(k) == '{' && body && v.t == body->view.t) {
            r.symbol = k; // the result is worked out if somebody calls it
        }
        return r;
    }
    case TK_NUMBER:
    case TK_ZERO:
    case TK_ONE: {
        Type r = builtin(K_INT); // or 64u
        r.vague = t == TK_NUMBER;
        r.zero = t == TK_ZERO;
        return r;
    }
    case TK_FLOAT:
        next = i + 1;
        return number();
    case TK_CHAR:
        return builtin(K_CHAR);
    case TK_STRING:
        while (v.at(next) == TK_STRING) {
            next++;
        }
        return string(K_CHAR);
    case K_TRUE:
    case K_FALSE:
        return builtin(K_BOOL);
    case K_NULLPTR:
        return builtin(K_NULLPTR, 1);
    default:
        next = i;
        return unknown(WHY_EXPRESSION);
    }
}

Type Resolver::postfix(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next) {
    if (!body || v.t != body->view.t || &c != &body->context) {
        return postfix_uncached(v, i, end, c, next);
    }
    uint64_t key = uint64_t(i) << 32 | end;
    auto it = body->known.find(key);
    if (it != body->known.end()) {
        next = it->second.next;
        return it->second.type;
    }
    bool before = limited;
    limited = false;
    Type t = postfix_uncached(v, i, end, c, next);
    if (is_kept(v, c)) {
        body->known[key] = {t, next};
        learnt++;
    }
    limited |= before;
    return t;
}

Type Resolver::postfix_uncached(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next) {
    Type t = primary(v, i, end, c, next);
    while (next < end && next > i) {
        uint16_t op = v.t[next];
        if (is_kept(v, c)) { // who asks for "a.f()" in "a.f().g()" need not begin anew
            body->known.emplace(uint64_t(i) << 32 | next, Body::Known{t, next});
        }
        if (op == '.' || op == TK_ARROW) {
            Type object = op == TK_ARROW ? pointee(t) : t;
            object.pointers = 0;
            t = member_type(object, v, next + 1, c, next);
            if (v.t[next - 1] != ')') { // a member of a temporary is one, too
                RefKind place = op == TK_ARROW ? LVALUE_REF : object.ref;
                t.ref = place == LVALUE_REF || t.ref == LVALUE_REF ? LVALUE_REF : NO_REF;
            }
        } else if (op == '[') {
            uint32_t close = skip_group(v, next);
            t = element(t);
            next = close + 1;
        } else if (op == '(') { // the result of an object or a pointer to a function
            uint32_t close = skip_group(v, next);
            if ((t.kind == T_FUNCTION || t.kind == T_LAMBDA) && t.args) {
                t = *t.args;
            } else if (t.kind == T_LAMBDA) {
                t = lambda_result(t, c);
            } else if (t.kind == T_CLASS && !t.pointers) {
                bool wrapper = t.arg_count && t.args[0].kind == T_FUNCTION && t.args[0].args;
                t = wrapper ? *t.args[0].args : call_operator(t, n_call);
            } else {
                t = unknown(t.why ? t.why : WHY_NO_RESULT);
            }
            next = close + 1;
        } else if (op == TK_INCDEC) {
            next++;
        } else {
            break;
        }
    }
    return t;
}

// Of the first "return" in its body.
Type Resolver::lambda_result(const Type &lambda, const Context &c) {
    if (!body || lambda.symbol >= body->view.count || too_deep(MOST_DEPTH)) {
        return unknown(WHY_NO_RESULT);
    }
    const View &v = body->view;
    for (uint32_t i = lambda.symbol, end = skip_group(v, i); i < end; i++) {
        if (v.t[i] == K_RETURN && v.at(i + 1) != ';') {
            uint32_t next;
            depth++;
            Type t = expression(v, i + 1, end, c, next);
            depth--;
            t.ref = NO_REF;
            t.constant &= t.pointers != 0;
            return t;
        }
    }
    return unknown(WHY_NO_RESULT);
}

Type Resolver::call_result(const Found &f, const Type *args, uint32_t arg_count, const View &v, uint32_t open,
                           const Context &c) {
    Candidate chosen = choose_overload(f, v, open, c, nullptr);
    if (chosen.symbol == NONE) {
        return unknown(WHY_NO_RESULT);
    }
    const Type *owner = chosen.owner.kind == T_CLASS ? &chosen.owner : nullptr;
    std::vector<Type> given;
    if (ix.decls[chosen.symbol].flags & CBM_SYMF_TEMPLATE) {
        given = argument_types(v, open, c);
    }
    Type t = result_type(chosen.symbol, owner, args, arg_count, &given);
    if (!known(t) || t.kind == T_PARAM) { // another overload may say more
        for (uint32_t s : f.group) {
            const ni_decl_t &sym = ix.decls[s];
            if (s != chosen.symbol && is_function_kind(sym.kind) && !(sym.marks & CBM_PLACE_QUALIFIED)) {
                Type other = result_type(s, f.owner.kind == T_CLASS ? &f.owner : nullptr, args, arg_count, &given);
                if (known(other) && other.kind != T_PARAM) {
                    other.likely = true;
                    return other;
                }
            }
        }
    }
    t.likely |= f.likely;
    return t;
}

Type Resolver::generated_type(uint32_t name) const {
    Type t;
    t.symbol = name == n_static_class    ? shared.uclass
               : name == n_static_struct ? shared.uscriptstruct
                                         : outer_class(name);
    t.kind = t.symbol == NONE ? T_UNKNOWN : T_CLASS;
    t.pointers = t.symbol != NONE;
    t.why = t.symbol == NONE ? WHY_NO_RESULT : WHY_NONE;
    return t;
}

// The type of a member of "struct FLocal { int32 A; TArray<int32> B; };" in the function itself. T_LOCAL: symbol is its
// '{'.
bool Resolver::local_member(const Type &t, uint32_t name, Type &out) {
    if (!body || t.kind != T_LOCAL || t.symbol >= body->view.count) {
        return false;
    }
    const View &v = body->view;
    uint32_t end = skip_group(v, t.symbol), start = t.symbol + 1;
    for (uint32_t i = start; i < end; i++) {
        uint16_t k = v.t[i];
        if (k == ';' || k == '}' || (k == ':' && v.t[i - 1] >= K_PUBLIC && v.t[i - 1] <= K_PROTECTED)) {
            start = i + 1;
        } else if (k == '{') {
            i = skip_group(v, i);
            start = i + 1;
        } else if (v.name(i) == name && i > start && v.t[i - 1] != '.' && v.t[i - 1] != TK_ARROW) {
            uint32_t next;
            out = parse_type(v, start, i, body->context, next);
            return true;
        } else if (k == '(' || k == '[') {
            i = skip_group(v, i);
        }
    }
    return false;
}

// A name, maybe with its scope, and a call behind it.
Type Resolver::named(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next) {
    Path p;
    if (!parse_path(v, i, true, p)) {
        next = i;
        return unknown(WHY_EXPRESSION);
    }
    next = p.next;
    const Path::Part &last = p.parts[p.count - 1];
    uint32_t name = v.name(last.at);
    uint32_t place = place_in_body(v, i);
    if (p.count == 1 && !p.global && place != NONE) {
        if (Local *l = find_local(name, place)) {
            if (l->kind == LOCAL_ALIAS) {
                if (v.at(next) == '(' || v.at(next) == '{') {
                    next = skip_group(v, next) + 1;
                }
            }
            Type t = local_type(*l);
            if (t.kind == T_LAMBDA && v.at(next) == '(' && !t.args) {
                t = lambda_result(t, c);
                next = skip_group(v, next) + 1;
            }
            return t;
        }
    }
    if (p.count == 1 && !p.global) {
        for (const Env *e = c.env; e; e = e->next) {
            if (e->name == name && (v.at(next) == '(' || v.at(next) == '{')) {
                next = skip_group(v, next) + 1;
                return e->type;
            }
        }
    }
    uint32_t arg_count = 0;
    const Type *args = last.args ? parse_args(v, last, c, arg_count) : nullptr;
    Found f;
    if (p.count > 1 || p.global) {
        Type outer = p.count > 1 ? type_of_path(v, p, p.count - 1, c) : Type();
        if (p.count == 1 || outer.kind == T_NAMESPACE) {
            f = look_into(p.count == 1 ? 0 : outer.symbol, name, WANT_ANY, c.file);
            f.likely |= outer.likely;
        } else if (outer.kind == T_CLASS) {
            outer.pointers = 0;
            find_member(outer, name, WANT_ANY, c.file, f);
            if (!f && is_generated(name)) {
                next = v.at(next) == '(' ? skip_group(v, next) + 1 : next;
                return generated_type(name);
            }
        } else {
            next = v.at(next) == '(' ? skip_group(v, next) + 1 : next;
            return unknown(outer.kind == T_PARAM ? WHY_DEPENDENT : outer.why ? outer.why : WHY_NAME_UNKNOWN);
        }
    } else {
        f = lookup(name, WANT_ANY, c);
        std::string_view text = ix.name(name);
        bool macro = shared.is_macro(name) && (!f || is_caps(text)) && macro_here(name, c.file, bool(f));
        if (macro) {
            bool call = v.at(next) == '(';
            uint32_t open = next;
            next = call ? skip_group(v, next) + 1 : next;
            if (shared.text_macros.count(name)) {
                return v.at(open + 1) == TK_CHAR ? builtin(K_WCHAR) : string(K_WCHAR);
            }
            bool same = false; // as its argument
            each_word(cbm_refs_same_macros, [&](std::string_view word) { same |= text.starts_with(word); });
            if (call && same) {
                uint32_t inner;
                return expression(v, open + 1, next - 1, c, inner);
            }
            uint32_t behind = open;
            std::unique_ptr<Expansion> e = !too_deep(MOST_DEPTH) ? expansion(v, i, c.file, &behind) : nullptr;
            if (e && e->view.count && !(e->view.count == 1 && e->view.name(0) == name)) {
                next = behind;
                const View &w = e->view;
                uint32_t at;
                depth += 4;
                Type t = expression(w, 0, w.count, c, at);
                bool goes_on = v.at(next) == '.' || v.at(next) == TK_ARROW || v.at(next) == '[';
                while (goes_on && at < w.count) { // a member of the last operand
                    uint32_t from = at + 1;
                    t = unary(w, from, w.count, c, at);
                    at = std::max(at, from);
                }
                depth -= 4;
                return t;
            }
            if (!f) {
                return unknown(WHY_NAME_UNKNOWN);
            }
            next = open;
        }
        if (!f && is_generated(name) && v.at(next) == '(') {
            next = skip_group(v, next) + 1;
            return generated_type(name);
        }
        if (!f) {
            f = lookup_anywhere(name, WANT_ANY, c, v.at(next) == '(' ? int(count_arguments(v, next)) : -1);
        }
    }
    if (!f) {
        next = v.at(next) == '(' ? skip_group(v, next) + 1 : next;
        return unknown(f.why == WHY_NOT_FOUND || !f.why ? WHY_NAME_UNKNOWN : f.why);
    }
    bool call = v.at(next) == '(';
    uint32_t want = best_known(f, WANT_ANY, c.file);
    if (f.made) {
        next = call ? skip_group(v, next) + 1 : next;
        return made_member_type(f.owner, *f.made, name);
    }
    if (call && (want & WANT_FUNCTION) && any_wanted(f.group, WANT_FUNCTION, c.file)) {
        f.owner.constant |= p.count == 1 && c.constant;
        uint32_t open = next;
        next = skip_group(v, next) + 1;
        return call_result(f, args, arg_count, v, open, c);
    }
    uint32_t type = want & WANT_TYPE ? choose(f.group, WANT_TYPE, c.file) : uint32_t(NONE);
    if (type != NONE) {
        if (call || v.at(next) == '{') {
            next = skip_group(v, next) + 1;
        }
        return type_from(f, name, args, arg_count, c);
    }
    if (uint32_t s = want & WANT_VALUE ? choose(f.group, WANT_VALUE, c.file) : uint32_t(NONE); s != NONE) {
        Type t = value_type(s, f.owner.kind == T_CLASS ? &f.owner : nullptr);
        t.likely |= f.likely;
        bool own = p.count == 1 && f.owner.kind == T_CLASS && !(ix.decls[s].flags & CBM_SYMF_STATIC);
        return with_place(t, own && c.constant && !is_mutable(s));
    }
    Type t = unknown(WHY_NO_RESULT);
    t.kind = T_FUNCTION;
    return t;
}

// `i`: the member behind "." or "->" of an object of type `t`.
Type Resolver::member_type(const Type &t, const View &v, uint32_t i, const Context &c, uint32_t &next) {
    Path p;
    if (!parse_path(v, i, true, p)) {
        next = v.at(i) == '~' ? i + 2 : i + 1; // a destructor or an operator
        while (next < v.count && v.t[next] != '(' && v.t[next] != ';') {
            next++;
        }
        next = v.at(next) == '(' ? skip_group(v, next) + 1 : next;
        return unknown(WHY_EXPRESSION);
    }
    next = p.next;
    bool call = v.at(next) == '(';
    uint32_t open = next;
    next = call ? skip_group(v, next) + 1 : next;
    if (t.kind == T_LOCAL) {
        Type r;
        return local_member(t, v.name(p.parts[p.count - 1].at), r) ? r : unknown(WHY_NO_MEMBER);
    }
    if (t.kind != T_CLASS && t.kind != T_UNNAMED) {
        Type r = unknown(t.kind == T_PARAM ? WHY_DEPENDENT : t.why ? t.why : WHY_EXPRESSION);
        r.name = t.name;
        return r;
    }
    const Path::Part &last = p.parts[p.count - 1];
    if (t.kind == T_CLASS && t.symbol == shared.pair_class && t.arg_count == 2 && !call) {
        uint32_t field = v.name(last.at);
        if (field == shared.n_pair_first || field == shared.n_pair_second) {
            return t.args[field == shared.n_pair_second];
        }
    }
    uint32_t arg_count = 0;
    const Type *args = last.args ? parse_args(v, last, c, arg_count) : nullptr;
    Found f;
    if (t.kind == T_UNNAMED ? !unnamed_member(t, v.name(last.at), f)
                            : !find_member(t, v.name(last.at), WANT_ANY, c.file, f)) {
        return unknown(f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why);
    }
    if (f.made) {
        return made_member_type(f.owner, *f.made, v.name(last.at));
    }
    if (call && any_wanted(f.group, WANT_FUNCTION, c.file)) {
        return call_result(f, args, arg_count, v, open, c);
    }
    for (uint32_t s : f.group) {
        if (is_value_kind(ix.decls[s].kind)) {
            const ni_decl_t &sym = ix.decls[s];
            if (call && (sym.flags & CBM_SYMF_VIA_MACRO)) { // SLATE_ARGUMENT(int32, Count): also a function
                return made_type(sym.file, sym.decl_token, sym.name, true, context_of(s, &f.owner));
            }
            Type r = value_type(s, f.owner.kind == T_CLASS ? &f.owner : nullptr);
            r.constant |= t.constant && !r.pointers && !r.ref && !is_mutable(s);
            r.likely |= t.likely;
            if (call) {
                bool wrapper = r.kind == T_CLASS && r.arg_count && r.args[0].kind == T_FUNCTION && r.args[0].args;
                r = wrapper ? *r.args[0].args : r.kind == T_FUNCTION && r.args ? *r.args : call_operator(r, n_call);
            }
            return r;
        }
    }
    return unknown(WHY_NO_RESULT);
}

// First token of the postfix expression whose last token is `last`; NONE if it is none.
uint32_t Resolver::expression_start(const View &v, uint32_t last) const {
    uint32_t i = last;
    for (;;) {
        uint16_t t = v.at(i);
        if (t == ')' || t == ']' || t == '}') {
            uint32_t open = v.match ? v.match[i] : NONE;
            if (open == NONE) {
                return NONE;
            }
            if (!open) {
                return open;
            }
            uint16_t before = v.t[open - 1];
            if (before >= CBM_FIRST_NAME || before == ')' || before == ']' || (before == '>' && t != '}') ||
                (before == '}' && t == ')')) {
                i = open - 1;
                continue;
            }
            if (before >= K_VOID && before <= K_DECLTYPE) {
                return open - 1;
            }
            return t == '}' ? NONE : open;
        }
        if (t == '>') {
            uint32_t open = angles_start(v, i);
            if (!open) {
                return NONE;
            }
            i = open - 1;
            if (v.t[i] >= K_DYNAMIC_CAST && v.t[i] <= K_CONST_CAST) {
                return i;
            }
            if (v.t[i] < CBM_FIRST_NAME) {
                return NONE;
            }
            continue;
        }
        if (t == TK_INCDEC && i) {
            i--;
            continue;
        }
        if (t < CBM_FIRST_NAME && t != K_THIS && t != TK_STRING && t != TK_NUMBER) {
            return NONE;
        }
        if (!i) {
            return i;
        }
        uint16_t before = v.t[i - 1];
        if (before == K_TEMPLATE && i > 1) {
            i--;
            before = v.t[i - 1];
        }
        if (before == TK_SCOPE) {
            if (i > 1 && (v.t[i - 2] >= CBM_FIRST_NAME || v.t[i - 2] == '>')) {
                i -= 2;
                continue;
            }
            return i - 1;
        }
        if ((before == '.' || before == TK_ARROW) && i > 1) {
            i -= 2;
            continue;
        }
        return i;
    }
}

Type Resolver::type_before(Body &b, uint32_t i, uint32_t *start) {
    body = &b;
    return type_before(b.view, i, b.context, start);
}

Type Resolver::type_before(const View &v, uint32_t i, const Context &c, uint32_t *start) {
    uint32_t first = i ? expression_start(v, i - 1) : NONE;
    if (start) {
        *start = first;
    }
    if (first == NONE) {
        return unknown(WHY_EXPRESSION);
    }
    uint32_t next;
    Type t = postfix(v, first, i, c, next);
    return next == i ? t : unknown(t.why ? t.why : WHY_EXPRESSION);
}

// ---- what a name means ----

// Something of the group `f` is meant; which, is decided by what stands around token i.
static bool is_access(uint16_t t) {
    return t == '.' || t == TK_ARROW || t == TK_SCOPE || t == K_TEMPLATE;
}

uint32_t Resolver::call_open(const View &v, uint32_t i) const {
    if (v.at(i + 1) == '<') {
        Path p;
        parse_path(v, i, true, p);
        return p.count == 1 && v.at(p.next) == '(' ? p.next : uint32_t(NONE);
    }
    if (v.at(i + 1) == '(') {
        return i + 1;
    }
    uint32_t open = v.at(i + 1) == ')' && v.at(i + 2) == '(' && v.match ? v.match[i + 1] : uint32_t(NONE);
    if (open == NONE) {
        return NONE;
    }
    uint16_t before = open ? v.t[open - 1] : uint16_t(0); // (std::min)(a, b): so that it is no macro
    bool operand = !before || before == ';' || before == '{' || before == '}' || before == '(' || before == ',' ||
                   before == '=' || before == K_RETURN || before == '+' || before == '-' || before == '*' ||
                   before == '/' || before == '?' || before == ':' || before == '<' || before == '>' || before == '!' ||
                   (before >= TK_AND && before <= TK_ASSIGN_OP);
    for (uint32_t k = open + 1; k < i; k++) {
        operand &= v.is_name(k) || v.t[k] == TK_SCOPE;
    }
    return operand ? i + 2 : uint32_t(NONE);
}

// The name at i can only be a namespace or a type: "A::f", "A<int>::f", "namespace A", "using namespace A::B".
bool Resolver::is_qualifier(const View &v, uint32_t i) const {
    uint32_t behind = v.at(i + 1) == '<' ? skip_angles(v, i + 1) : i + 1, first = i;
    if (behind && v.at(behind) == TK_SCOPE) {
        return true;
    }
    while (first && v.t[first - 1] == TK_SCOPE) {
        first -= first > 1 && v.is_name(first - 2) ? 2 : 1;
    }
    return first && v.t[first - 1] == K_NAMESPACE;
}

void Resolver::decide(Use &use, Found f, const View &v, uint32_t i, const Context &c) {
    uint32_t behind = i + 1;
    uint32_t want = best_known(f, is_qualifier(v, i) ? WANT_TYPE | WANT_NAMESPACE : WANT_ANY, c.file);
    if (v.at(behind) == '<') {
        Path p;
        parse_path(v, i, true, p);
        behind = p.count == 1 ? p.next : behind;
    } else if (v.at(behind) == ')' && any_wanted(f.group, WANT_FUNCTION, c.file)) { // else "(f)(x)" is a cast
        uint32_t open = call_open(v, i);
        behind = open != NONE ? open : behind;
    }
    bool call = v.at(behind) == '(';
    auto builds = [&] { // FType(1), but not TFunction<FType()>
        uint32_t first = i;
        while (first > 1 && v.t[first - 1] == TK_SCOPE && v.is_name(first - 2)) {
            first -= 2;
        }
        return !only_names_type(v, first, behind) && !declares_constructor(v, first, behind);
    };
    use.decided = true;
    use.likely |= f.likely;
    use.owner = f.owner.kind == T_CLASS ? f.owner.symbol : uint32_t(NONE);
    if (f.made) {
        use.symbol = f.made->symbol;
        use.made = v.name(i);
        use.kind = call ? USE_CALL : f.made->function ? USE_FUNCTION : USE_VALUE;
        use.called = call;
        return;
    }
    if (f.owner.kind == T_CLASS && ix.decls[f.owner.symbol].name == v.name(i) && f.scope != NONE &&
        ix.decls[f.owner.symbol].inner == f.scope) { // inside of the class its name is found among the constructors
        use.symbol = f.owner.symbol;
        use.owner = NONE;
        use.kind = USE_TYPE;
        if (call && builds()) {
            Candidate chosen = choose_overload(f, v, behind, c, &use.overloads, any_overload);
            use.kind = USE_CONSTRUCT;
            use.called = true;
            use.owner = f.owner.symbol;
            use.symbol = chosen.symbol != NONE ? chosen.symbol : use.symbol;
        }
        return;
    }
    bool is_type =
        f.owner.kind != T_CLASS && (want & WANT_TYPE) && v.is_name(behind) && any_wanted(f.group, WANT_TYPE, c.file);
    if (!is_type && (want & WANT_FUNCTION) && any_wanted(f.group, WANT_FUNCTION, c.file)) {
        if (Type &object = f.owner; object.kind == T_CLASS && (!i || !is_access(v.t[i - 1]))) { // this->f()
            object.constant = c.constant;
        }
        Candidate chosen = choose_overload(f, v, call ? behind : uint32_t(NONE), c, &use.overloads, any_overload);
        use.symbol = chosen.symbol;
        use.owner = chosen.owner.kind == T_CLASS ? chosen.owner.symbol : uint32_t(NONE);
        use.kind = call ? USE_CALL : USE_FUNCTION;
        use.called = call;
        return;
    }
    bool several = false, guess = false;
    uint32_t type = want & WANT_TYPE ? choose(f.group, WANT_TYPE, c.file, &several, &guess) : uint32_t(NONE);
    if (type != NONE) {
        use.symbol = type;
        use.owner = NONE;
        use.kind = USE_TYPE;
        use.likely |= several || guess;
        uint32_t first = i;
        while (first > 1 && v.t[first - 1] == TK_SCOPE && v.is_name(first - 2)) {
            first -= 2;
        }
        bool body_follows = first && v.t[first - 1] == TK_ARROW && v.at(behind) == '{'; // auto f() -> FType {
        if ((call || v.at(behind) == '{') && !body_follows && is_class_kind(ix.decls[type].kind) && builds()) {
            use.kind = USE_CONSTRUCT;
            use.called = true;
            uint32_t ignored; // a specialization has its own; and where those of FString are, see real_class()
            Type cls = named_class(v, i, c, ignored);
            if (!is_object(cls) || !is_class_kind(ix.decls[cls.symbol].kind)) {
                cls = Type();
                cls.kind = T_CLASS;
                cls.symbol = type;
            }
            uint32_t s = choose_constructor(cls, argument_types(v, behind, c), !call, c, use.likely);
            if (s != NONE && is_function_kind(ix.decls[s].kind)) {
                use.owner = cls.symbol;
                use.symbol = s;
            }
        }
        return;
    }
    if (uint32_t s = want & WANT_VALUE ? choose(f.group, WANT_VALUE, c.file) : uint32_t(NONE); s != NONE) {
        use.symbol = s;
        use.kind = call && (ix.decls[s].flags & CBM_SYMF_VIA_MACRO) ? USE_CALL : USE_VALUE;
        use.called = call;
        return;
    }
    for (uint32_t s : f.group) {
        if (ix.decls[s].kind == CBM_SYM_NAMESPACE) {
            use.symbol = s;
            use.kind = USE_NAMESPACE;
            return;
        }
    }
    use.decided = false;
    use.kind = USE_UNKNOWN;
    use.why = WHY_NOT_FOUND;
}

// The types of a very long function: begins anew before they fill the memory.
void Resolver::reload_large(Body &b, uint32_t token) {
    enum { MANY = 64 };
    if (scratch.chunk > MANY) {
        uint32_t file = b.file;
        b.file = NONE;
        load(file, token, b.symbol, b);
    }
}

Use Resolver::resolve_sign(Body &b, uint32_t token, uint32_t wanted) {
    reload_large(b, token);
    uint32_t i = b.index_of(token);
    return i == NONE ? Use() : resolve_with(b, [&] { return resolve_sign_once(b, i, wanted); });
}

bool Resolver::is_specifier(uint32_t file, uint32_t token) {
    if (specifiers_file != file) {
        specifiers_file = file;
        specifiers.clear();
        const ni_file_t &f = ix.files[file];
        const uint32_t *names = ix.local_names + f.names;
        View v = file_view(file);
        std::vector<uint32_t> places;
        for (uint32_t macro : shared.specifier_macros) {
            Range with = ix.files_with(macro);
            if (std::binary_search(with.first, with.last, file)) {
                uint32_t local = uint32_t(std::find(names, names + f.name_count, macro) - names);
                uint16_t wanted = uint16_t(CBM_FIRST_NAME + local);
                find_tokens(v.t, v.count, wanted, wanted, places);
            }
        }
        for (uint32_t i : places) {
            if (v.at(i + 1) == '(') {
                specifiers.push_back({i + 1, skip_group(v, i + 1)});
            }
        }
        std::sort(specifiers.begin(), specifiers.end());
    }
    auto it = std::upper_bound(specifiers.begin(), specifiers.end(), std::pair<uint32_t, uint32_t>(token, 0));
    return it != specifiers.begin() && token < it[-1].second;
}

// "ReplicatedUsing = OnRep_Foo" names a function, all others mean something to the header tool only.
Use Resolver::resolve_specifier(Body &b, uint32_t token) {
    Use use;
    View v = file_view(b.file);
    if (token < 2 || v.t[token - 1] != '=' || !shared.function_specifiers.count(v.name(token - 2))) {
        use.annotation = true;
        return use;
    }
    use.kind = USE_UNKNOWN;
    use.why = WHY_NO_MEMBER;
    Type cls;
    cls.kind = T_CLASS;
    uint32_t around = enclosing(b.file, token);
    cls.symbol = class_of_scope(around == NONE ? 0 : ix.decls[around].inner, b.file);
    Found f;
    if (cls.symbol != NONE && find_member(cls, v.name(token), WANT_FUNCTION, b.file, f)) {
        use.kind = USE_FUNCTION;
        use.why = WHY_NONE;
        use.decided = true;
        use.likely = f.likely;
        use.owner = f.owner.symbol;
        use.symbol = f.made ? f.made->symbol : *f.group.begin();
        use.made = f.made ? v.name(token) : uint32_t(NONE);
    }
    return use;
}

Use Resolver::resolve(Body &b, uint32_t token) {
    if (is_specifier(b.file, token)) {
        return resolve_with(b, [&] { return resolve_specifier(b, token); });
    }
    reload_large(b, token);
    uint32_t i = b.index_of(token);
    if (i == NONE) {
        Use use;
        View file = file_view(b.file);
        uint32_t k = token;
        while (k > 0 && file.t[k - 1] != TK_LINE_END && !(file.t[k - 1] >= TK_DEFINE && file.t[k - 1] <= TK_ENDIF) &&
               token - k < 100) {
            k--;
        }
        if (k && ((file.t[k - 1] >= TK_IF && file.t[k - 1] <= TK_ELIF) || file.t[k - 1] == TK_INCLUDE_BY)) { // #if NAME
            use.called = file.at(token + 1) == '(';
            use.symbol = macro_definition(file.name(token), b.file);
            use.decided = use.symbol != NONE || !shared.is_macro(file.name(token)); // or the build defines it
            use.kind = use.decided ? USE_MACRO : USE_UNKNOWN;
            use.why = use.decided ? WHY_NONE : WHY_NOT_FOUND;
            use.likely = use.symbol != NONE && !knows_macro(use.symbol, b.file);
            return use;
        }
        use.kind = USE_UNKNOWN;
        use.why = WHY_BRANCH;
        use.called = file.at(token + 1) == '(';
        return use;
    }
    Use use = resolve_with(b, [&] { return resolve_once(b, i); });
    if (use.decided && use.symbol != NONE && ix.decls[use.symbol].name_token == token &&
        ix.decls[use.symbol].file == b.file) {
        use = Use(); // "int a, b;" and "DEFINE_LOG_CATEGORY(LogFoo)": the declaration itself
        use.declares = true;
        return use;
    }
    if (use.kind == USE_UNKNOWN && is_declared(b.symbol, token, true)) {
        use = Use();
        use.declares = true;
        return use;
    }
    if (use.kind == USE_NONE && i && b.view.t[i - 1] == '~') { // its name starts with that
        use.declares |= is_declared(b.symbol, token - 1, true);
    }
    if (use.kind == USE_UNKNOWN) {
        use.called = b.view.at(i + 1) != ')' && call_open(b.view, i) != NONE; // "(HANDLE)(x)" is mostly a cast
    }
    return use;
}

// The name at `token` is what the declaration around it declares. A macro call can declare several. `made`: also if a
// macro makes another name of it.
bool Resolver::is_declared(uint32_t symbol, uint32_t token, bool made) const {
    if (symbol == NONE) {
        return false;
    }
    const ni_file_t &f = ix.files[ix.decls[symbol].file];
    uint32_t start = ix.decls[symbol].decl_token, first = symbol;
    while (first > f.first && ix.decls[first - 1].decl_token == start) {
        first--;
    }
    for (uint32_t s = first; s < f.first + f.count && ix.decls[s].decl_token == start; s++) {
        if (ix.decls[s].name_token == token && (made || !(ix.decls[s].marks & CBM_PLACE_MADE))) {
            return true;
        }
    }
    return false;
}

// "[[clang::noinline]]"
static bool is_attribute(const View &v, uint32_t i) {
    enum { LONGEST = 16 };
    for (uint32_t k = i; k-- > 1 && i - k < LONGEST;) {
        uint16_t t = v.t[k];
        if (t == '[') {
            return v.t[k - 1] == '[';
        }
        if (t < CBM_FIRST_NAME && t != TK_SCOPE && t != ',' && t != '(' && t != ')' && t != TK_STRING) {
            return false;
        }
    }
    return false;
}

// "#define LOG(Format, ...) Print(Format, __VA_ARGS__)": within it both mean nothing else.
bool Resolver::is_macro_parameter(uint32_t macro, uint32_t name) const {
    if (macro == NONE || name == NONE || ix.decls[macro].kind != CBM_SYM_MACRO) {
        return false;
    }
    View v = file_view(ix.decls[macro].file);
    uint32_t i = ix.decls[macro].name_token + 1;
    if (v.at(i) != TK_MACRO_PARAMETERS) {
        return false;
    }
    for (i += 2; i < v.count && v.t[i] != ')' && v.t[i] != TK_LINE_END; i++) {
        if (v.name(i) == name || (v.t[i] == TK_ELLIPSIS && (name == shared.n_va_args || name == shared.n_va_opt))) {
            return true;
        }
    }
    return false;
}

// A function of an object can only be called: "x.f" without arguments behind it is a value, unless a macro adds them.
bool Resolver::is_no_function(Body &b, uint32_t i) {
    const View &v = b.view;
    if (!i || (v.t[i - 1] != '.' && v.t[i - 1] != TK_ARROW) || call_open(v, i) != NONE) {
        return false;
    }
    if (v.at(i + 1) == '<' || (v.at(i + 1) != ',' && v.at(i + 1) != ')')) {
        return v.at(i + 1) != '<';
    }
    body = &b;
    uint32_t argument, open, macro = macro_around(b, i, argument, open);
    body = nullptr;
    return macro == NONE;
}

Use Resolver::resolve_once(Body &b, uint32_t i) {
    if (is_attribute(b.view, i)) {
        Use use;
        use.annotation = true;
        return use;
    }
    if (is_declared(b.symbol, b.origin[i], false) && !(i && b.view.t[i - 1] == '~')) {
        Use use;
        use.declares = true;
        return use;
    }
    if (is_macro_parameter(b.symbol, b.view.name(i))) {
        return Use();
    }
    if (Use member; resolve_initialized(b, i, member)) {
        return member;
    }
    if (is_text_argument(b, i)) { // SCOPED_EVENT(FFoo::Run)
        Use use;
        use.in_text = true;
        return use;
    }
    uint16_t left = i ? b.view.t[i - 1] : uint16_t(0), right = b.view.at(i + 1);
    if ((left == '(' || left == ',') && is_member_argument(b, i)) { // ASSERT_THAT(IsTrue(x)) is Assert.IsTrue(x)
        Use member = resolve_expanded(b, i, true);
        if (member.kind != USE_NONE) {
            return member;
        }
        start_place();
    }
    if ((left == '(' || left == ',') &&
        (right == ')' || right == ',')) {   // UE_LOG(LogTemp, Warning, ...): Warning is a part
        Use other = resolve_expanded(b, i); // of something else
        if (other.decided && other.kind != USE_MACRO) {
            return other;
        }
        start_place();
    }
    Use use = resolve_in(b, b.view, i);
    if (!use.decided ? use.kind == USE_UNKNOWN : use.likely) {
        Use other = resolve_expanded(b, i);
        if (other.decided) {
            return other;
        }
    }
    return use;
}

Use Resolver::resolve_expanded(Body &b, uint32_t i, bool member) {
    enum { FAR_AWAY = 3000 };
    const View &v = b.view;
    Use none; // or with `member` the reason why the last one is unknown
    bool plain = false;
    int levels = 0;
    for (uint32_t k = i; k-- > 1 && i - k < FAR_AWAY && levels < 4;) {
        uint16_t t = v.t[k];
        if ((t == ')' || t == ']' || t == '}') && v.match[k] != NONE) {
            k = v.match[k];
            continue;
        }
        if (t == '{' || t == ';' || t == '}') {
            break;
        }
        if (t != '(' || !v.is_name(k - 1) || !macro_here(v.name(k - 1), b.file)) {
            continue;
        }
        levels++;
        std::unique_ptr<Expansion> e = expansion(v, k - 1, b.file, nullptr);
        if (!e) {
            continue;
        }
        for (uint32_t there = 0; there < e->view.count; there++) { // it may be there more than once
            if (e->origin[there] != i) {
                continue;
            }
            if (member && !(there && is_access(e->view.t[there - 1]))) {
                plain = true;
                continue;
            }
            depth = 0;
            Use use = resolve_in(b, e->view, there);
            if (use.decided && (member || !use.likely)) {
                return use;
            }
            if (!member) {
                break;
            }
            none = use;
        }
    }
    return plain ? Use() : none; // it stands there without an object, too: then the usual way may find it
}

// "~A();" and "p->~A();". False: the '~' at i - 1 is an operator.
bool Resolver::resolve_destructor(Body &b, const View &v, uint32_t i, Use &use) {
    if (v.t == b.view.t && b.symbol != NONE && ix.decls[b.symbol].name_token == b.origin[i - 1]) {
        return true; // the declaration itself
    }
    uint32_t dot = i > 1 ? i - 2 : 0;
    if (!dot || (v.t[dot] != '.' && v.t[dot] != TK_ARROW && v.t[dot] != TK_SCOPE)) {
        return false;
    }
    use.qualified = v.t[dot] == TK_SCOPE;
    use.kind = USE_UNKNOWN;
    use.why = WHY_TYPE_UNKNOWN;
    Type t;
    if (!use.qualified) {
        t = type_before(v, dot, b.context, nullptr);
        t = v.t[dot] == TK_ARROW ? pointee(t) : t;
    }
    if (t.kind != T_CLASS) { // the name says it, too
        use.likely = !use.qualified;
        Found f = lookup(v.name(i), WANT_TYPE, b.context);
        t = f ? type_from(f, v.name(i), nullptr, 0, b.context) : t;
    }
    if (t.kind != T_CLASS) {
        use.why = t.kind == T_PARAM ? WHY_DEPENDENT : t.why ? t.why : WHY_TYPE_UNKNOWN;
        return true;
    }
    t = known_here(t, b.file);
    use.likely |= t.guessed;
    const ni_decl_t &cls = ix.decls[real_class(t.symbol)];
    if (v.name(i) != cls.name && v.name(i) != ix.decls[t.symbol].name) {
        use = Use(); // an alias
        return false;
    }
    use.kind = USE_TYPE; // the compiler makes the destructor
    use.symbol = t.symbol;
    use.decided = true;
    uint32_t name = ix.find_name("~" + std::string(ix.name(cls.name)));
    Range declared = name == NONE ? Range() : group(cls.inner, name);
    uint32_t s = choose(declared, WANT_FUNCTION, b.file);
    if (s != NONE) {
        for (uint32_t other : declared) { // the one in the class
            s = is_repeated(s) && !is_repeated(other) ? other : s;
        }
        use.kind = USE_CALL;
        use.symbol = s;
        use.owner = t.symbol;
        use.called = v.at(i + 1) == '(';
    }
    return true;
}

// The '->' behind the parameters of a function or lambda, or in "requires { { A < B } -> CSame<bool>; }".
bool Resolver::is_trailing(const Body &b, const View &v, uint32_t arrow) {
    uint32_t i = arrow;
    auto open_of = [&](uint32_t close) { return v.match && v.match[close] != NONE ? v.match[close] : 0; };
    while (i-- > 0) {
        uint16_t t = v.t[i];
        if (t == ')' && open_of(i) && v.t[open_of(i) - 1] == K_NOEXCEPT) {
            i = open_of(i) - 1;
        } else if (t != K_CONST && t != K_MUTABLE && t != K_NOEXCEPT && t != '&' && t != TK_AND) {
            break;
        }
    }
    if (!arrow) {
        return true; // outside of functions the text begins behind a brace: "requires { { A } -> CSame<B>; }"
    }
    if (i >= arrow || (v.t[i] != ')' && v.t[i] != '}' && v.t[i] != ']')) {
        return false;
    }
    uint32_t open = open_of(i);
    if (v.t[i] == ')') {
        const ni_decl_t *d = b.symbol == NONE ? nullptr : &ix.decls[b.symbol];
        if (!d || (!is_function_kind(d->kind) && !is_value_kind(d->kind) && d->kind != CBM_SYM_MACRO)) {
            return true; // TFoo(T *) -> TFoo<T>;
        }
        if (Function f; v.t == b.view.t && is_function_kind(d->kind) && (f = function(b.symbol)).known &&
                        b.origin[open] == f.open) {
            return true;
        }
        i = open ? open - 1 : 0;
        if (v.t[i] == '>') { // []<class T>(T A) -> int
            i = angles_start(v, i);
            i -= i != 0;
        }
        if (v.t[i] != ']') {
            return false;
        }
        open = open_of(i);
    }
    return !open || (v.t[i] == '}' ? !v.is_name(open - 1) && v.t[open - 1] != '>' : !ends_operand(v, open - 1));
}

Type Resolver::offset_type(const View &v, uint32_t i, const Context &c) {
    uint32_t commas, next, open = i && v.t[i - 1] == ',' ? bracket_around(v, i, commas) : uint32_t(NONE);
    if (open == NONE || !open || v.t[open] != '(' || commas != 1 || !v.is_name(open - 1) ||
        (v.name(open - 1) != n_offsetof && v.name(open - 1) != n_builtin_offsetof)) {
        return Type();
    }
    return parse_type(v, open + 1, i - 1, c, next);
}

Use Resolver::resolve_in(Body &b, const View &v, uint32_t i) {
    const Context &c = b.context;
    Use use;
    uint32_t name = v.name(i);
    uint16_t before = i ? v.t[i - 1] : uint16_t(0);
    auto undecided = [&](Reason why) {
        use.kind = USE_UNKNOWN;
        use.why = why ? why : WHY_EXPRESSION;
        return use;
    };
    auto called_macro = [&] { // OnClicked.AddDynamic(this, &X::f)
        uint32_t macro = v.at(i + 1) == '(' && shared.is_macro(name) ? macro_definition(name, c.file) : uint32_t(NONE);
        if (macro == NONE || !takes_arguments(macro) || !reaches_macro(macro, c.file)) {
            return false;
        }
        use.kind = USE_MACRO;
        use.decided = use.called = true;
        use.symbol = macro;
        return true;
    };
    if (before == '~' && resolve_destructor(b, v, i, use)) {
        return use;
    }
    if (before == K_TEMPLATE && i > 1) {
        before = v.t[i - 2];
    }
    if (Type holder = before == ',' ? offset_type(v, i, c) : Type(); holder.kind == T_CLASS) {
        Found f;
        if (!find_member(holder, name, WANT_VALUE, c.file, f)) {
            return undecided(f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why);
        }
        f.likely |= holder.likely;
        decide(use, f, v, i, c);
        return use;
    }
    if (before == '.' || (before == TK_ARROW && !is_trailing(b, v, i - 1))) {
        uint32_t dot = i - 1 - (v.t[i - 1] == K_TEMPLATE);
        if (before == '.' && dot && (v.t[dot - 1] == '{' || v.t[dot - 1] == ',')) {
            Found f; // {.Name = 1}
            Type t = braced_member(v, i, c, &f);
            if (!f) {
                return t.why || t.kind == T_UNKNOWN ? undecided(t.why) : use;
            }
            decide(use, f, v, i, c);
            return use;
        }
        Type t = type_before(v, dot, c, nullptr);
        if (before == TK_ARROW) {
            t = pointee(t);
        }
        if (t.kind == T_LOCAL) {
            Type ignored;
            return local_member(t, name, ignored) ? use : undecided(WHY_NO_MEMBER); // nothing the index knows
        }
        if (t.kind == T_UNNAMED) {
            Found f;
            if (!unnamed_member(t, name, f)) {
                return called_macro() ? use : undecided(WHY_NO_MEMBER);
            }
            decide(use, f, v, i, c);
            return use;
        }
        if (t.kind != T_CLASS) {
            return called_macro() ? use
                                  : undecided(t.kind == T_PARAM ? WHY_DEPENDENT
                                              : t.why           ? t.why
                                                                : WHY_TYPE_UNKNOWN);
        }
        if (v.at(i + 1) == TK_SCOPE) { // x->A::f()
            Path p;
            p.count = 2;
            p.parts[0] = {i, 0, 0};
            Type scope = type_of_path(v, p, 1, c);
            if (scope.kind != T_CLASS) {
                return undecided(scope.why);
            }
            use.kind = USE_TYPE;
            use.symbol = scope.symbol;
            use.decided = true;
            return use;
        }
        Found f;
        t.pointers = 0;
        if (!find_member(t, name, WANT_ANY, c.file, f)) {
            return called_macro() ? use : undecided(f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why);
        }
        f.likely |= t.likely;
        decide(use, f, v, i, c);
        return use;
    }
    if (before == TK_SCOPE && i > 1 && (v.t[i - 2] >= CBM_FIRST_NAME || v.t[i - 2] == '>')) {
        uint32_t first = i;
        while (first > 1 && v.t[first - 1] == TK_SCOPE) {
            uint32_t k = first - 2;
            if (v.t[k] == '>') {
                k = angles_start(v, k);
                k = k ? k - 1 : 0;
            }
            if (v.t[k] < CBM_FIRST_NAME) {
                break;
            }
            first = k;
        }
        Path p;
        bool global = first && v.t[first - 1] == TK_SCOPE;
        if (!parse_path(v, first - global, true, p)) {
            return undecided(WHY_EXPRESSION);
        }
        uint32_t parts = 0;
        while (parts < p.count && p.parts[parts].at != i) {
            parts++;
        }
        if (!parts || parts == p.count) {
            return undecided(WHY_EXPRESSION);
        }
        use.qualified = true;
        Local *alias = global ? nullptr : find_local(v.name(first), place_in_body(v, first));
        Type outer =
            alias && alias->kind == LOCAL_ALIAS && parts == 1 ? local_type(*alias) : type_of_path(v, p, parts, c);
        Found f;
        if (outer.kind == T_NAMESPACE) {
            f = look_into(outer.symbol, name, is_qualifier(v, i) ? WANT_TYPE | WANT_NAMESPACE : WANT_ANY, c.file);
            if (!f) {
                return undecided(WHY_NOT_FOUND);
            }
        } else if (outer.kind == T_CLASS) {
            outer.pointers = 0;
            if (!find_member(outer, name, WANT_ANY, c.file, f)) {
                if (is_generated(name) || name == n_super || name == n_this_class) {
                    use.kind = is_generated(name) ? USE_CALL : USE_TYPE;
                    use.called = is_generated(name);
                    use.made = name;
                    use.decided = true;
                    use.owner = outer.symbol;
                    return use;
                }
                return undecided(f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why);
            }
        } else if (outer.kind == T_LOCAL && body->view.t == v.t) { // "enum class ELocal { A }": nothing the index knows
            for (uint32_t k = outer.symbol, end = skip_group(v, k); k < end; k++) {
                if (v.name(k) == name) {
                    return use;
                }
            }
            return undecided(WHY_NO_MEMBER);
        } else {
            return undecided(outer.kind == T_PARAM ? WHY_DEPENDENT : outer.why ? outer.why : WHY_TYPE_UNKNOWN);
        }
        f.likely |= outer.likely;
        decide(use, f, v, i, c);
        return use;
    }
    if (before != TK_SCOPE) {
        if (Local *local = find_local(name, place_in_body(v, i))) {
            uint32_t cls = local_class(*local);
            Range g = cls == NONE ? Range() : group(ix.decls[cls].scope, name);
            const uint32_t *own = std::find(g.begin(), g.end(), cls);
            if (own != g.end()) {
                Found f;
                f.group = {own, own + 1};
                f.scope = ix.decls[cls].scope;
                decide(use, f, v, i, c);
            }
            return use;
        }
    }
    bool is_type = false;
    if (before != TK_SCOPE && is_template_parameter(name, c, &is_type)) {
        return use;
    }
    Found f;
    if (before == TK_SCOPE) {
        f = look_into(0, name, is_qualifier(v, i) ? WANT_TYPE | WANT_NAMESPACE : WANT_ANY, c.file);
        if (!f) {
            return undecided(WHY_NOT_FOUND);
        }
    } else {
        f = lookup(name, is_qualifier(v, i) ? WANT_TYPE | WANT_NAMESPACE : WANT_ANY, c);
    }
    if (shared.is_macro(name)) { // the preprocessor comes first, if it is a macro here
        bool caps = is_caps(ix.name(name)), sure = f && !f.likely;
        uint32_t macro = macro_definition(name, c.file);
        bool arguments = macro != NONE && takes_arguments(macro), behind = v.at(i + 1) == '(';
        bool call = behind && arguments;           // check(x), whatever else has the name
        bool alone = arguments && !behind && sure; // "X = 1" is not the macro X(a, b) of some header
        if ((caps || !sure || call) && !alone && macro_here(name, c.file, sure)) {
            use.kind = USE_MACRO;
            use.decided = true;
            use.called = v.at(i + 1) == '(';
            use.symbol = macro;
            use.likely = !knows_macro(use.symbol, c.file);
            return use;
        }
    }
    if (!f && (ix.name(name).ends_with(cbm_refs_api_tail) || shared.predefined.count(name))) {
        use.kind = USE_MACRO;
        use.decided = true;
        return use;
    }
    if (!f) {
        if (name == n_super || name == n_this_class || is_generated(name)) {
            use.kind = is_generated(name) ? USE_CALL : USE_TYPE;
            use.called = is_generated(name);
            use.made = name;
            use.owner = class_of_scope(c.scope, c.file);
            use.decided = use.owner != NONE;
            return use;
        }
        Reason why = f.why;
        uint32_t open = call_open(v, i);
        if (why == WHY_NOT_FOUND || open == NONE) {
            f = lookup_anywhere(name, is_qualifier(v, i) ? WANT_TYPE | WANT_NAMESPACE : WANT_ANY, c,
                                open != NONE ? int(count_arguments(v, open)) : -1);
        }
        uint32_t macro =
            !f && shared.is_macro(name) && is_caps(ix.name(name)) ? macro_definition(name, c.file) : uint32_t(NONE);
        if (macro != NONE) { // "#if PLATFORM_MAC": where it is defined and where it is used
            use.kind = USE_MACRO;
            use.decided = true;
            use.likely = !knows_macro(macro, c.file);
            use.called = v.at(i + 1) == '(';
            use.symbol = macro;
            return use;
        }
        if (!f) {
            return undecided(f.why == WHY_AMBIGUOUS ? WHY_AMBIGUOUS : why);
        }
    }
    decide(use, f, v, i, c);
    return use;
}

} // namespace refs

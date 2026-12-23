// Constructors that run where only a type or a field is written: "FType Name(1);", "Field(1)" in front of a
// constructor's body, "MakeShared<FType>(1)", "new FType", and those that are called by another name of the class.
// Also the method that a macro calls for the object that it makes: "SNew(SType)".
#include "refs/refs_shared.h"

#include <algorithm>
#include <climits>

namespace refs {

// Symbol: the constructor, the class if it has none that fits: then the compiler made it. NONE: a type of other kind.
uint32_t Resolver::choose_constructor(const Type &cls, const std::vector<Type> &args, bool braces, const Context &c,
                                      bool &likely) {
    enum { LISTS = 1000 * FIT };
    Type owner = known_here(cls, c.file);
    uint32_t real = real_class(owner.symbol), best = NONE;
    if (!is_class_kind(ix.decls[real].kind)) {
        return NONE;
    }
    likely |= owner.guessed;
    owner.ref = NO_REF;
    owner.constant = false;
    int best_score = INT_MIN, second_score = INT_MIN;
    uint32_t second = NONE; // if none seems to fit
    for (uint32_t s : group(ix.decls[real].inner, ix.decls[real].name)) {
        const ni_decl_t &d = ix.decls[s];
        if (!is_function_kind(d.kind) || is_repeated(s) ||
            (d.parent != NONE && d.parent != real && is_class_kind(ix.decls[d.parent].kind))) {
            continue;
        }
        Function f = function(s);
        std::vector<Type> own;
        const std::vector<Type> none, &wanted = f.known ? parameters(s, owner, own) : none;
        bool list =
            braces && !args.empty() && !wanted.empty() && f.min_args <= 1 &&
            (wanted[0].kind == T_NAMED ? wanted[0].name == n_initializer_list
                                       : is_object(wanted[0]) && ix.decls[wanted[0].symbol].name == n_initializer_list);
        if (!list && f.known && (args.size() < f.min_args || args.size() > f.max_args)) {
            continue;
        }
        int score = list ? int(LISTS) : judge_arguments(s, wanted, args.data(), args.size());
        if (score > HOPELESS && score > best_score) {
            best_score = score;
            best = s;
        } else if (score > second_score) {
            second_score = score;
            second = s;
        }
    }
    if (best == NONE && second != NONE &&
        !(args.size() == 1 && is_object(args[0]) && same_class(args[0].symbol, cls.symbol))) {
        likely = true;
        return second;
    }
    return best == NONE ? real : best;
}

// The class that the name at i stands for as a type; its path ends at `behind`.
Type Resolver::named_class(const View &v, uint32_t i, const Context &c, uint32_t &behind) {
    uint32_t first = i;
    while (first > 1 && v.t[first - 1] == TK_SCOPE && v.t[first - 2] >= CBM_FIRST_NAME) {
        first -= 2;
    }
    first -= first && v.t[first - 1] == TK_SCOPE;
    Path p;
    behind = i + 1;
    if (!parse_path(v, first, false, p) || p.parts[p.count - 1].at != i) {
        return Type(); // only a part of the name
    }
    behind = p.next;
    return type_of_path(v, p, p.count, c);
}

// "FType Name(1);" with the type in front of token `name`, which becomes that of the last part of the name.
bool Resolver::declares_object(const View &v, uint32_t &name) const {
    while (v.is_name(name) && v.at(name + 1) == TK_SCOPE && v.is_name(name + 2)) { // const FType A::Name(1);
        name += 2;
    }
    if (!v.is_name(name)) {
        return false;
    }
    if (body->symbol != NONE && is_value_kind(ix.decls[body->symbol].kind) &&
        body->origin[name] == ix.decls[body->symbol].name_token) { // a field waits for the constructor
        const ni_decl_t &s = ix.decls[body->symbol];
        bool field = s.kind == CBM_SYM_FIELD && !(s.marks & CBM_PLACE_QUALIFIED);
        return !field || v.at(name + 1) == '{' || v.at(name + 1) == '=';
    }
    return std::any_of(body->locals.begin(), body->locals.end(), [&](const Local &l) {
        return l.at == name && l.name == v.name(name) && !l.parameter && l.kind == LOCAL_PLAIN;
    });
}

Use Resolver::resolve_object(Body &b, uint32_t token) {
    if (is_specifier(b.file, token)) {
        return Use();
    }
    reload_large(b, token);
    uint32_t i = b.index_of(token);
    return i == NONE ? Use() : resolve_with(b, [&] { return resolve_object_once(b, i); });
}

// The macro whose argument, the name of a class, starts at token `start`; its '(' is `open`.
const Creator *Resolver::creator_around(const View &v, uint32_t start, uint32_t &open) {
    uint16_t before = start ? v.t[start - 1] : uint16_t(0);
    uint32_t commas;
    open = before == '(' || before == ',' ? bracket_around(v, start, commas) : uint32_t(NONE);
    if (open == NONE || !open || v.t[open] != '(') {
        return nullptr;
    }
    const Creator *creator = shared.creator(v.name(open - 1));
    return creator && argument_at(v, open, creator->type) == start ? creator : nullptr;
}

// The name of the class in "SAssignNew(Field, SType)", if the macro stands at `token` of the file.
uint32_t Resolver::created_type(uint32_t file, uint32_t token) const {
    View v = file_view(file);
    const Creator *creator = v.at(token + 1) == '(' ? shared.creator(v.name(token)) : nullptr;
    Path p;
    uint32_t i = creator ? argument_at(v, token + 1, creator->type) : 0;
    i += v.at(i) == K_TYPENAME;
    return creator && parse_path(v, i, false, p) ? p.parts[p.count - 1].at : uint32_t(NONE);
}

Use Resolver::resolve_created(Body &b, uint32_t token) {
    uint32_t i = b.index_of(token);
    uint16_t before = i == NONE || !i ? uint16_t(0) : b.view.t[i - 1];
    if (shared.creators.empty() || (before != '(' && before != ',' && before != TK_SCOPE && before != K_TYPENAME) ||
        b.view.at(i + 1) == TK_SCOPE) {
        return Use();
    }
    return resolve_with(b, [&] { return resolve_created_once(b, i); });
}

Use Resolver::resolve_created_once(Body &b, uint32_t i) {
    const View &v = b.view;
    const Context &c = b.context;
    Use use;
    uint32_t start = i, open;
    while (start > 1 && v.t[start - 1] == TK_SCOPE && v.is_name(start - 2)) {
        start -= 2;
    }
    start -= start && v.t[start - 1] == TK_SCOPE;
    uint32_t first = start - (start && v.t[start - 1] == K_TYPENAME);
    const Creator *creator = creator_around(v, first, open);
    Path p;
    if (!creator || !parse_path(v, start, false, p) || p.parts[p.count - 1].at != i ||
        (v.at(p.next) != ',' && v.at(p.next) != ')')) {
        return use;
    }
    use.kind = USE_UNKNOWN;
    use.called = true;
    Type cls = type_of_path(v, p, p.count, c);
    if (!is_object(cls)) {
        use.why = cls.kind == T_PARAM ? WHY_DEPENDENT : cls.why ? cls.why : WHY_TYPE_UNKNOWN;
        return use;
    }
    Found f;
    if (!find_member(cls, creator->calls, WANT_FUNCTION, c.file, f)) {
        use.why = f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why;
        return use;
    }
    use.kind = USE_CALL;
    use.decided = use.qualified = true; // the class of the object is known: no virtual dispatch
    use.likely = cls.likely || f.likely;
    use.owner = f.owner.symbol;
    if (f.made) {
        use.symbol = f.made->symbol;
        use.made = creator->calls;
        return use;
    }
    Candidate chosen = choose_overload(f, v, open, c, &use.overloads, any_overload, uint32_t(creator->type));
    use.symbol = chosen.symbol;
    use.owner = chosen.owner.kind == T_CLASS ? chosen.owner.symbol : use.owner;
    return use;
}

// "TFunction<FType(int)>", "using F = FType (*)(int);": the type of a function, which makes no object. The path of the
// name starts at `start`, its '(' is `open`.
bool Resolver::only_names_type(const View &v, uint32_t start, uint32_t open) {
    if (v.at(open) != '(') {
        return false;
    }
    uint32_t close = skip_group(v, open), i = open + 1;
    while (v.is_name(i) && v.at(i + 1) == TK_SCOPE) { // FType (FHost::*)(int)
        i += 2;
    }
    uint16_t sign = v.at(i);
    if ((sign == '*' || sign == '&' || sign == TK_AND) && v.at(close + 1) == '(') {
        while (++i < close && (v.is_name(i) || v.t[i] == K_CONST)) {}
        if (i == close) {
            return true;
        }
    }
    uint16_t after = v.at(close + 1);
    while (start && (v.t[start - 1] == K_CONST || v.t[start - 1] == K_TYPENAME ||
                     (v.t[start - 1] >= K_CLASS && v.t[start - 1] <= K_ENUM))) {
        start--;
    }
    if (!start || (after != '>' && after != ',' && after != K_CONST && after != K_NOEXCEPT && after != TK_ELLIPSIS)) {
        return false;
    }
    for (i = start; i-- > 0;) { // the '<' around it
        uint16_t t = v.t[i];
        if (t == '<') {
            return is_bracket(v, i);
        }
        if (t == '>') {
            uint32_t angles = angles_start(v, i);
            if (!angles) {
                return false;
            }
            i = angles;
        } else if (t == ')' || t == ']' || t == '}') {
            if (!v.match || v.match[i] == NONE) {
                return false;
            }
            i = v.match[i];
        } else if (t == '(' || t == '[' || t == '{' || t == ';' || (t == '=' && i + 1 == start)) {
            return false;
        }
    }
    return false;
}

// "FType(const FType &) = delete;", which a macro puts into the class.
bool Resolver::declares_constructor(const View &v, uint32_t start, uint32_t open) {
    if (v.at(open) != '(') {
        return false;
    }
    uint32_t behind = skip_group(v, open) + 1;
    if (v.at(behind) == '=' && (v.at(behind + 1) == K_DELETE || v.at(behind + 1) == K_DEFAULT)) {
        return true;
    }
    uint16_t before = start ? v.t[start - 1] : uint16_t(0);
    bool starts = !before || before == ';' || before == '{' || before == '}' || before == ':' || before == K_EXPLICIT ||
                  before == K_CONSTEXPR || before == K_INLINE || before == K_FORCEINLINE;
    if (!starts || v.t == body->view.t) { // else the index has a symbol for it
        return false;
    }
    if (body->symbol != NONE &&
        (is_function_kind(ix.decls[body->symbol].kind) || ix.decls[body->symbol].kind == CBM_SYM_MACRO)) {
        return v.at(behind) == '{';
    }
    uint32_t around = brace_around(v, start); // of a function?
    return around == NONE || !around || (v.t[around - 1] != ')' && v.t[around - 1] != ']');
}

Use Resolver::resolve_object_once(Body &b, uint32_t i) {
    const View &v = b.view;
    const Context &c = b.context;
    uint16_t before = i ? v.t[i - 1] : uint16_t(0), after = v.at(i + 1);
    Use use;
    auto constructs = [&](const Type &cls, const std::vector<Type> &args, bool braces) {
        if (!is_object(cls)) {
            return use;
        }
        bool likely = cls.likely;
        uint32_t s = choose_constructor(cls, args, braces, c, likely);
        if (s != NONE) {
            use.kind = USE_CONSTRUCT;
            use.symbol = s;
            use.owner = is_function_kind(ix.decls[s].kind) ? cls.symbol : uint32_t(NONE);
            use.decided = use.called = true;
            use.likely = likely;
        }
        return use;
    };
    bool in_macro = b.symbol != NONE && ix.decls[b.symbol].kind == CBM_SYM_MACRO;
    if (!v.is_name(i) || before == '.' || (before == TK_ARROW && !is_trailing(b, v, i - 1)) || before == '~' ||
        before == K_OPERATOR) {
        return use;
    }
    if (initializes(b.file, b.origin[i], b.symbol)) { // A::A() : Field(1)
        Found field;
        Type self = own_class(c);
        if (self.symbol != NONE && find_member(self, v.name(i), WANT_VALUE, c.file, field)) {
            uint32_t s = field.made ? uint32_t(NONE) : choose(field.group, WANT_VALUE, c.file);
            Type type = s == NONE ? Type() : value_type(s, &field.owner);
            // A reference is bound to an object that is there already.
            return type.ref ? use : constructs(type, argument_types(v, i + 1, c), after == '{');
        }
    }
    if (find_local(v.name(i), i) && name_is(v, i) != IS_TYPE) {
        return use;
    }
    uint32_t behind, next;
    Type cls = named_class(v, i, c, behind);
    if (!is_object(cls)) {
        return use;
    }
    uint32_t start = i;
    while (start > 1 && v.t[start - 1] == TK_SCOPE && v.t[start - 2] >= CBM_FIRST_NAME) {
        start -= 2;
    }
    before = start ? v.t[start - 1] : uint16_t(0);
    after = v.at(behind);
    if (after == '(' || after == '{') {                                                // FType(1)
        bool other = b.symbol != NONE && b.origin[i] == ix.decls[b.symbol].name_token; // it is declared here
        bool statement = after == '{' && (before == K_CLASS || before == K_STRUCT || before == ':' ||
                                          before == TK_ARROW || before == K_ENUM);
        bool type = only_names_type(v, start, behind) || declares_constructor(v, start, behind);
        return other || statement || type ? use : constructs(cls, argument_types(v, behind, c), after == '{');
    }
    if (before == K_NEW ||
        (before == ')' && v.match[start - 1] != NONE && v.match[start - 1] && v.t[v.match[start - 1] - 1] == K_NEW)) {
        return after == '[' || after == '*' ? use : constructs(cls, {}, false);
    }
    if (before == '<' && after == '>' && start > 1 && v.at(behind + 1) == '(' &&
        shared.makers.count(v.name(start - 2))) {
        constructs(cls, argument_types(v, behind + 1, c), false);
        use.likely = use.owner == NONE;
        return use;
    }
    if ((before == '(' || before == ',') && (after == ')' || after == ',')) { // SNew(SType), SAssignNew(Field, SType)
        uint32_t open;
        return creator_around(v, start, open) ? constructs(cls, {}, false) : use;
    }
    while (v.at(behind) == K_CONST) {
        behind++;
    }
    if (in_macro) { // only "FType Name(1)" at the start of a statement is clear without the place of the call
        uint32_t first = start;
        while (first && v.t[first - 1] >= K_CONST && v.t[first - 1] <= K_REGISTER) {
            first--;
        }
        before = first ? v.t[first - 1] : uint16_t(0);
        bool starts = before == ';' || before == '{' || before == '}' || before == ')' ||
                      (first && b.origin[first - 1] == ix.decls[b.symbol].name_token);
        uint16_t open = v.is_name(behind) ? v.at(behind + 1) : uint16_t(0);
        bool built = starts && ((open == '(' && v.at(behind + 2) != ')') || open == '{');
        return built ? constructs(cls, argument_types(v, behind + 1, c), open == '{') : use;
    }
    if (!declares_object(v, behind)) {
        return use;
    }
    for (uint32_t k = start; k-- > 0 && (v.t[k] >= K_CONST && v.t[k] <= K_REGISTER);) {
        if (v.t[k] == K_EXTERN) {
            return use;
        }
    }
    after = v.at(behind + 1);
    if (after == '(' || after == '{') {
        bool function = after == '(' && v.at(behind + 2) == ')'; // FType Name();
        return function ? use : constructs(cls, argument_types(v, behind + 1, c), after == '{');
    }
    if (after == '=') {
        Type value = expression(v, behind + 2, v.count, c, next);
        bool same = is_object(value) && same_class(value.symbol, cls.symbol);
        if (value.kind == T_UNKNOWN || (same && value.ref != LVALUE_REF)) {
            return use; // the value is built in place
        }
        return constructs(cls, {value}, false);
    }
    return after == ';' || after == ',' || after == '[' || after == TK_END ? constructs(cls, {}, false) : use;
}

} // namespace refs

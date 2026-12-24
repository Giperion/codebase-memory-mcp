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

// ---- objects that a function template makes ----

uint32_t Resolver::object_constructor(const Type &cls, const Context &c) {
    std::vector<Type> args;
    for (int i = 0; i < 2; i++) {
        bool misfit = false;
        uint32_t s = choose_constructor(cls, args, false, c, misfit);
        if (s == NONE) {
            return s;
        }
        std::vector<Type> own;
        const std::vector<Type> none, &wanted = function(s).known ? parameters(s, cls, own) : none;
        if (!misfit && is_function_kind(ix.decls[s].kind) &&
            (!i || (!wanted.empty() && is_object(wanted[0]) && same_class(wanted[0].symbol, args[0].symbol)))) {
            return s;
        }
        if (shared.object_argument == NONE) {
            break;
        }
        Type argument;
        argument.kind = T_CLASS;
        argument.symbol = shared.object_argument;
        argument.ref = LVALUE_REF;
        argument.constant = true;
        args.push_back(argument);
    }
    return real_class(known_here(cls, c.file).symbol);
}

Resolver::TemplateCall Resolver::template_call(const View &v, uint32_t start, uint32_t behind) const {
    enum { REACH = 200 };
    TemplateCall none, found;
    auto is_prefix = [](uint16_t t) { return t == K_CONST || t == K_TYPENAME || (t >= K_CLASS && t <= K_ENUM); };
    while (start && is_prefix(v.t[start - 1])) {
        start--;
    }
    while (v.at(behind) == K_CONST) {
        behind++;
    }
    uint16_t before = start ? v.t[start - 1] : uint16_t(0), after = v.at(behind);
    if ((before != '<' && before != ',') || (after != '>' && after != ',')) {
        return none;
    }
    found.last = after == '>';
    uint32_t i = start - 1;
    for (uint32_t stop = start > REACH ? start - REACH : 0; v.t[i] != '<'; i--) {
        uint16_t t = v.t[i];
        found.index += t == ',';
        if (t == '>') {
            i = angles_start(v, i);
        } else if (t == ')' || t == ']' || t == '}') {
            i = v.match && v.match[i] != NONE ? v.match[i] : 0;
        } else if (t == '(' || t == '[' || t == '{' || t == ';' || t == '=') {
            return none;
        }
        if (i <= stop + 1) {
            return none;
        }
    }
    found.open = i && v.is_name(i - 1) ? skip_angles(v, i) : 0;
    found.name = i ? i - 1 : 0;
    return found.open > start ? found : none;
}

// Which of its template arguments a function template makes an object of, one bit each: its body says "new T(",
// "MakeShared<T>(", or hands T on to another template that does. `level`: over so many others.
uint32_t Resolver::made_by_body(uint32_t function, int level) {
    enum { MOST = 32 };
    const ni_decl_t &d = ix.decls[function];
    if (!is_function_kind(d.kind) || !(d.flags & CBM_SYMF_TEMPLATE) || d.body_token == NONE) {
        return 0;
    }
    View v = file_view(d.file);
    std::vector<Parameter> parameters = template_parameters(function);
    uint32_t made = 0;
    auto add = [&](uint32_t i) {
        i += v.at(i) == K_TYPENAME;
        for (size_t k = 0; k < parameters.size() && k < MOST; k++) {
            if (parameters[k].is_type && parameters[k].name == v.name(i) && v.is_name(i) && v.at(i + 1) != TK_SCOPE) {
                made |= 1u << k;
            }
        }
    };
    for (uint32_t i = d.body_token + 1; i < d.end_token && i < v.count; i++) {
        if (v.t[i] == K_NEW) { // new (Memory) T(1)
            add(v.at(i + 1) == '(' ? skip_group(v, i + 1) + 1 : i + 1);
        } else if (v.is_name(i) && v.at(i + 1) == '<') {
            uint32_t behind = skip_angles(v, i + 1), index = 0;
            if (!behind || v.at(behind) != '(') {
                continue;
            }
            auto maker = shared.makers.find(v.name(i));
            uint32_t inner = 0; // a function of the same file; others of this name may have nothing to do with it
            for (uint32_t s : maker == shared.makers.end() && level ? ix.symbols_named(v.name(i)) : Range()) {
                inner |= ix.decls[s].file == d.file ? made_by_body(s, level - 1) : 0;
            }
            for (uint32_t k = i + 2; k < behind - 1; k = next_argument(v, k, behind - 1), index++) {
                bool fits = maker == shared.makers.end()       ? index < MOST && (inner >> index & 1)
                            : maker->second == CBM_REFS_OBJECT ? next_argument(v, k, behind - 1) >= behind - 1
                                                               : !index;
                if (fits) {
                    add(k);
                }
            }
        }
    }
    return made;
}

// The same for all functions of a name in a scope, or of the name; NONE: whatever the scope.
uint32_t Resolver::templates_made(uint32_t scope, uint32_t name) {
    enum { MOST = 200, LEVELS = 2 };
    uint32_t made = 0, count = 0;
    for (uint32_t s : scope == NONE ? ix.symbols_named(name) : group(scope, name)) {
        const uint32_t *known = shared.templates_made.find(s);
        made |= known ? *known : *shared.templates_made.store(s, made_by_body(s, LEVELS));
        if (++count == MOST) {
            break;
        }
    }
    return made;
}

// "MakeShared<FType>(1)", "NewObject<FType>(this)", "Graph.AddNode<FType>(1)". The name of the class starts at `start`
// and ends at `behind`.
Use Resolver::resolve_made(Body &b, uint32_t start, uint32_t behind, const Type &cls) {
    const View &v = b.view;
    const Context &c = b.context;
    Use use;
    TemplateCall call = template_call(v, start, behind);
    if (call.name == NONE) {
        return use;
    }
    uint32_t name = v.name(call.name), s = NONE;
    auto maker = shared.makers.find(name);
    bool likely = cls.likely;
    if (maker == shared.makers.end()) {
        if (v.at(call.open) != '(' || call.index >= 32 || !(templates_made(NONE, name) >> call.index & 1)) {
            return use;
        }
        Use function = resolve_in(b, v, call.name);
        if (!function.decided || function.symbol == NONE) {
            use.handed = true;
            return use;
        }
        const ni_decl_t &f = ix.decls[function.symbol];
        if (!is_function_kind(f.kind) || !(templates_made(f.scope, f.name) >> call.index & 1)) {
            return use;
        }
        s = choose_constructor(cls, argument_types(v, call.open, c), false, c, likely);
        likely = true;                          // it may only do so on some condition
    } else if (maker->second == CBM_REFS_TAG) { // TVariant<FType, int> Value(TInPlaceType<FType>(), 1)
        uint32_t commas, open = bracket_around(v, call.name, commas);
        uint16_t after = v.at(call.open);
        if (open == NONE || call.index || (after != '(' && after != '{' && after != ',' && after != ')')) {
            return use;
        }
        std::vector<Type> args = argument_types(v, open, c);
        args.erase(args.begin(), args.begin() + ptrdiff_t(std::min<size_t>(args.size(), commas + 1)));
        s = choose_constructor(cls, args, false, c, likely);
    } else if (v.at(call.open) != '(') {
        return use;
    } else if (maker->second == CBM_REFS_OBJECT) {
        if (!call.last) { // CreateDefaultSubobject<FBase, FType>()
            return use;
        }
        s = object_constructor(cls, c);
        likely = true;        // an argument can name another class
    } else if (!call.index) { // MakeShared<FType, ESPMode::ThreadSafe>(1)
        s = choose_constructor(cls, argument_types(v, call.open, c), false, c, likely);
        likely |= s != NONE && !is_function_kind(ix.decls[s].kind);
    }
    if (s != NONE) {
        use.kind = USE_CONSTRUCT;
        use.symbol = s;
        use.owner = is_function_kind(ix.decls[s].kind) ? cls.symbol : uint32_t(NONE);
        use.decided = use.called = true;
        use.likely = likely;
    }
    return use;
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
    if (Use made = resolve_made(b, start, behind, cls); made.kind != USE_NONE || made.handed) {
        return made;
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
    if (after == '=' && v.at(behind + 2) == '{') { // FType Name = {1, 2};
        return constructs(cls, argument_types(v, behind + 2, c), true);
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

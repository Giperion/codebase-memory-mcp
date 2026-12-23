#include "walker.h"
#include <algorithm>
#include <unordered_set>

std::string take(CXString s) {
    const char *text = clang_getCString(s);
    std::string out = text ? text : "";
    clang_disposeString(s);
    return out;
}

// ---- cursors

enum { NO_CURSOR = 70, FIRST_TU_KIND = 300, INTERNAL_LINKAGE = 2 };

static bool word(char c) {
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

static CXCursor no_cursor() {
    CXCursor c{};
    c.kind = NO_CURSOR;
    return c;
}

static CXCursor first_child(CXCursor c) {
    CXCursor out = no_cursor();
    clang_visitChildren(
        c,
        [](CXCursor child, CXCursor, void *data) {
            *(CXCursor *)data = child;
            return CXChildVisit_Break;
        },
        &out);
    return out;
}

static std::vector<CXCursor> children(CXCursor c) {
    std::vector<CXCursor> out;
    clang_visitChildren(
        c,
        [](CXCursor child, CXCursor, void *data) {
            ((std::vector<CXCursor> *)data)->push_back(child);
            return CXChildVisit_Continue;
        },
        &out);
    return out;
}

static bool valid(CXCursor c) {
    return !clang_isInvalid(c.kind) && !clang_Cursor_isNull(c);
}

// Without implicit casts and parentheses.
static CXCursor strip(CXCursor c) {
    while (c.kind == CXCursor_UnexposedExpr || c.kind == CXCursor_ParenExpr) {
        CXCursor child = first_child(c);
        if (!valid(child)) {
            break;
        }
        c = child;
    }
    return c;
}

static bool is_function(int kind) {
    return kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor ||
           kind == CXCursor_Destructor || kind == CXCursor_ConversionFunction || kind == CXCursor_FunctionTemplate;
}

static bool is_type(int kind) {
    return (kind >= CXCursor_StructDecl && kind <= CXCursor_ClassDecl) || kind == CXCursor_EnumDecl ||
           kind == CXCursor_TypedefDecl || kind == CXCursor_TypeAliasDecl || kind == CXCursor_ClassTemplate ||
           kind == CXCursor_ClassTemplatePartialSpecialization;
}

static bool is_symbolic(const std::string &name) { // operator+, but not "operator bool" or "operatorX"
    return name.rfind("operator", 0) == 0 && name.size() > 8 && !word(name[8]) && !(name[8] == ' ' && word(name[9]));
}

static int own_kind(CXCursor c) { // what a function template makes: CXXMethod, Constructor ...
    int kind = c.kind == CXCursor_FunctionTemplate ? clang_getTemplateCursorKind(c) : c.kind;
    return kind > 0 ? kind : c.kind;
}

static const char *kind_name(CXCursor c) {
    switch (own_kind(c)) {
    case CXCursor_StructDecl:
        return "struct";
    case CXCursor_UnionDecl:
        return "union";
    case CXCursor_ClassDecl:
    case CXCursor_ClassTemplate:
    case CXCursor_ClassTemplatePartialSpecialization:
        return "class";
    case CXCursor_EnumDecl:
        return "enum";
    case CXCursor_FieldDecl:
        return "field";
    case CXCursor_EnumConstantDecl:
        return "enum_member";
    case CXCursor_FunctionDecl:
    case CXCursor_FunctionTemplate:
        return "function";
    case CXCursor_VarDecl:
        return "variable";
    case CXCursor_ParmDecl:
        return "parameter";
    case CXCursor_TypedefDecl:
    case CXCursor_TypeAliasDecl:
        return "alias";
    case CXCursor_CXXMethod:
        return "method";
    case CXCursor_Constructor:
        return "constructor";
    case CXCursor_Destructor:
        return "destructor";
    case CXCursor_ConversionFunction:
        return "conversion";
    case CXCursor_MacroDefinition:
        return "macro";
    case CXCursor_Namespace:
    case CXCursor_NamespaceAlias:
        return "namespace";
    default:
        return "other";
    }
}

static bool is_member(CXCursor c) {
    CXCursor p = clang_getCursorSemanticParent(c);
    return valid(p) && is_type(p.kind) && p.kind != CXCursor_EnumDecl;
}

static bool is_templated(CXCursor c) {
    for (; valid(c) && c.kind < FIRST_TU_KIND; c = clang_getCursorSemanticParent(c)) {
        if (c.kind == CXCursor_FunctionTemplate || c.kind == CXCursor_ClassTemplate ||
            c.kind == CXCursor_ClassTemplatePartialSpecialization) {
            return true;
        }
    }
    return false;
}

static bool has_body(CXCursor c) {
    if (!clang_isCursorDefinition(c)) {
        return false;
    }
    std::vector<CXCursor> parts = children(c);
    return std::any_of(parts.begin(), parts.end(),
                       [](CXCursor p) { return p.kind == CXCursor_CompoundStmt || p.kind == CXCursor_CXXTryStmt; });
}

// Without template arguments, unnamed namespaces and unnamed types.
static std::string qualified_name(CXCursor c) {
    std::string out = take(clang_getCursorSpelling(c));
    int kind = own_kind(c);
    if (kind == CXCursor_Constructor || kind == CXCursor_Destructor) {
        out = out.substr(0, out.find('<')); // "TArray<T>" is called TArray
    }
    for (CXCursor p = clang_getCursorSemanticParent(c); valid(p) && p.kind < FIRST_TU_KIND;
         p = clang_getCursorSemanticParent(p)) {
        if (p.kind == CXCursor_LinkageSpec || p.kind == CXCursor_UnexposedDecl || clang_Cursor_isAnonymous(p)) {
            continue;
        }
        std::string name = take(clang_getCursorSpelling(p));
        if (!name.empty() && name[0] != '(' && !is_function(p.kind)) {
            out = name.substr(0, name.find('<')) + "::" + out;
        }
    }
    return out;
}

// ---- places

namespace {
struct Position {
    CXFile file = nullptr;
    unsigned line = 0, column = 0, offset = 0;
    bool macro_argument = false;
    unsigned macro_offset = 0; // of the macro name, for arguments
};

struct Frame {
    CXCursor cursor;
    const Frame *up;
    int function;
    bool lambda, in_template;
};
} // namespace

static Position position(CXSourceLocation at) {
    Position p, e;
    clang_getFileLocation(at, &p.file, &p.line, &p.column, &p.offset);
    clang_getExpansionLocation(at, &e.file, &e.line, &e.column, &e.offset);
    p.macro_argument = e.offset != p.offset;
    p.macro_offset = e.offset;
    return p;
}

static Position name_position(CXCursor c) {
    return position(clang_getCursorLocation(c));
}

static bool same_place(CXCursor a, CXCursor b) {
    Position p = name_position(a), q = name_position(b);
    return p.offset == q.offset && p.file == q.file;
}

// From an instantiation to the code it was made from. An explicit specialization stays and gets a `primary`.
static CXCursor source_of(CXCursor c, CXCursor &primary) {
    primary = no_cursor();
    for (int i = 0; i < 8; i++) {
        CXCursor t = clang_getSpecializedCursorTemplate(c);
        if (!valid(t) || clang_equalCursors(t, c)) {
            break;
        }
        CXCursor c0 = clang_getCanonicalCursor(c), t0 = clang_getCanonicalCursor(t);
        if (!same_place(c, t) && !same_place(c0, t0) && !same_place(c0, t) && !same_place(c, t0)) {
            primary = t;
            break;
        }
        c = t;
    }
    return c;
}

// ---- the walk

namespace {
class Walker {
  public:
    Walker(CXTranslationUnit tu, CXFile file, const std::string &root, CallFile &out)
        : tu_(tu), main_(file), root_(lower(root) + "/"), out_(out) {
        size_t size = 0;
        const char *data = clang_getFileContents(tu, file, &size);
        text_.assign(data ? data : "", data ? size : 0);
        code_ = code_only(text_);
    }

    void run() {
        std::vector<CXCursor> declarations, macros;
        std::unordered_map<std::string, CXCursor> definitions; // of macros with parameters
        for (CXCursor c : children(clang_getTranslationUnitCursor(tu_))) {
            Position p = name_position(c);
            if (c.kind == CXCursor_MacroDefinition && clang_Cursor_isMacroFunctionLike(c)) {
                definitions[take(clang_getCursorSpelling(c))] = c;
            }
            if (!in_main(p)) {
                continue;
            }
            if (c.kind == CXCursor_MacroExpansion) {
                macros_[p.offset] = take(clang_getCursorSpelling(c));
                macros.push_back(c);
            } else if (clang_isDeclaration(c.kind)) {
                declarations.push_back(c);
            }
        }
        add_inactive();
        std::vector<std::pair<Position, CXCursor>> forgotten = find_forgotten_macros(definitions);
        for (CXCursor c : declarations) {
            visit(c, nullptr);
        }
        for (CXCursor c : macros) {
            add_macro(name_position(c), clang_getCursorReferenced(c), take(clang_getCursorSpelling(c)), "");
        }
        for (auto &[p, definition] : forgotten) {
            add_macro(p, definition, take(clang_getCursorSpelling(definition)), "x");
        }
        for (const auto &[c, f] : lists_) { // last, so that all the rest is numbered as without them
            list(c, f);
        }
    }

  private:
    CXTranslationUnit tu_;
    CXFile main_;
    std::string root_, text_, code_; // code_: without comments and literals
    CallFile &out_;
    std::unordered_map<std::string, int> ids_;
    std::unordered_map<unsigned, std::string> macros_; // expansions, by offset of the name
    std::unordered_set<uint64_t> callees_;             // places of function names that belong to a call
    std::unordered_set<std::string> seen_;
    std::vector<std::pair<CXCursor, Frame>> lists_; // "{1, 2}"

    // ---- text

    bool in_main(const Position &p) const {
        return p.file && clang_File_isEqual(p.file, main_);
    }

    Place place(const Position &p) const {
        std::string file = p.file ? join_path("", take(clang_getFileName(p.file))) : "";
        if (lower(file).rfind(root_, 0) == 0) {
            file.erase(0, root_.size());
        }
        return {file, (int)p.line, (int)p.column};
    }

    std::string identifier_at(unsigned offset) const {
        size_t end = offset;
        while (end < text_.size() && word(text_[end])) {
            end++;
        }
        return offset < text_.size() ? text_.substr(offset, end - offset) : "";
    }

    bool written_at(unsigned offset, const std::string &name) const {
        if (offset >= text_.size() || name.empty()) {
            return false;
        }
        if (is_symbolic(name)) {
            std::string symbol = name.substr(name.find_first_not_of(' ', 8));
            symbol = symbol == "()" || symbol == "[]" ? symbol.substr(0, 1) : symbol;
            return text_.compare(offset, symbol.size(), symbol) == 0 || text_.compare(offset, 8, "operator") == 0;
        }
        if (name[0] == '~') {
            return text_[offset] == '~' || identifier_at(offset) == name.substr(1);
        }
        return identifier_at(offset) == name;
    }

    // The name at the end of an expression: "a->b<int>" gives b.
    std::string name_before_end(CXCursor c, Position &at) const {
        Position end = position(clang_getRangeEnd(clang_getCursorExtent(c)));
        if (!in_main(end) || end.offset > text_.size()) {
            return "";
        }
        size_t i = end.offset;
        auto skip_spaces = [&] {
            while (i > 0 && isspace((unsigned char)text_[i - 1])) {
                i--;
            }
        };
        skip_spaces();
        if (i > 0 && text_[i - 1] == '>') {
            for (int depth = 0; i > 0;) {
                i--;
                depth += (text_[i] == '>' && (i == 0 || text_[i - 1] != '-')) - (text_[i] == '<');
                if (depth == 0) {
                    break;
                }
            }
            skip_spaces();
        }
        size_t last = i;
        while (i > 0 && word(text_[i - 1])) {
            i--;
        }
        at = end;
        at.offset = (unsigned)i;
        at.line -= (unsigned)std::count(text_.begin() + (long long)i, text_.begin() + end.offset, '\n');
        size_t newline = i == 0 ? std::string::npos : text_.rfind('\n', i - 1);
        at.column = (unsigned)(newline == std::string::npos ? i + 1 : i - newline);
        return text_.substr(i, last - i);
    }

    // ---- symbols

    int symbol(CXCursor c, int depth = 0) {
        enum { MAX_DEPTH = 60 };
        if (!valid(c) || depth > MAX_DEPTH) {
            return -1;
        }
        CXCursor primary;
        c = source_of(c, primary);
        Symbol s;
        s.usr = take(clang_getCursorUSR(c));
        Position here = name_position(c);
        std::string key = s.usr.empty() ? place(here).file + ":" + std::to_string(here.offset) : s.usr;
        auto [it, fresh] = ids_.try_emplace(key, (int)out_.symbols.size());
        int id = it->second;
        if (!fresh) {
            return id;
        }
        out_.symbols.emplace_back(); // reserves the id: overriding is never circular, but templates are
        s.kind = kind_name(c);
        s.name = c.kind == CXCursor_MacroDefinition ? take(clang_getCursorSpelling(c)) : qualified_name(c);
        s.signature = is_function(c.kind) ? take(clang_getCursorDisplayName(c)) : "";
        CXCursor canonical = clang_getCanonicalCursor(c), definition = clang_getCursorDefinition(c);
        Position declared = name_position(valid(canonical) ? canonical : c);
        s.decl = place(declared);
        if (valid(definition)) {
            s.def = place(name_position(definition));
        }
        if (c.kind != CXCursor_MacroDefinition) {
            s.flags = symbol_flags(c, declared, last_name(s.name));
        }
        if (own_kind(c) == CXCursor_CXXMethod || c.kind == CXCursor_Destructor) {
            CXCursor *list = nullptr;
            unsigned count = 0;
            clang_getOverriddenCursors(c, &list, &count);
            for (unsigned i = 0; i < count; i++) {
                int overridden = symbol(list[i], depth + 1);
                if (overridden >= 0) {
                    s.overrides.push_back(overridden);
                }
            }
            clang_disposeOverriddenCursors(list);
        }
        s.primary = valid(primary) ? symbol(primary, depth + 1) : -1;
        out_.symbols[(size_t)id] = std::move(s);
        return id;
    }

    std::string symbol_name(int id) const {
        return last_name(out_.symbols[(size_t)id].name);
    }

    std::string symbol_flags(CXCursor c, const Position &declared, const std::string &name) const {
        std::string flags;
        int kind = own_kind(c);
        if (kind == CXCursor_CXXMethod || kind == CXCursor_Destructor) {
            flags += clang_CXXMethod_isVirtual(c) ? "V" : "";
            flags += clang_CXXMethod_isPureVirtual(c) ? "P" : "";
            flags += clang_CXXMethod_isStatic(c) ? "S" : "";
        }
        bool generated = false;
        if (is_function(kind)) {
            flags += clang_CXXMethod_isDefaulted(c) || clang_CXXMethod_isDeleted(c) ? "D" : "";
            Position p = name_position(clang_getCursorSemanticParent(c));
            generated = is_member(c) && p.offset == declared.offset && p.file == declared.file;
            flags += generated ? "G" : "";
            flags += clang_getCursorLinkage(c) == INTERNAL_LINKAGE ? "I" : "";
        }
        flags += is_templated(c) ? "T" : "";
        size_t size = 0;
        const char *text = declared.file ? clang_getFileContents(tu_, declared.file, &size) : nullptr;
        bool plain = !name.empty() && word(name[0]) && name.rfind("operator", 0) != 0;
        if (text && plain && !generated && // the source has another word at this place
            (declared.offset + name.size() > size ||
             name.compare(0, name.size(), text + declared.offset, name.size()) != 0)) {
            flags += "M";
        }
        return flags;
    }

    // ---- recording

    void add(std::vector<Use> &list, const Frame &f, const Position &p, const char *kind, std::string flags, int id,
             const std::string &name, std::string via = "") {
        if (!in_main(p)) {
            return;
        }
        auto macro = macros_.find(p.macro_argument ? p.macro_offset : p.offset);
        if (p.macro_argument) {
            flags += "a";
            via = via.empty() ? (macro != macros_.end() ? macro->second : identifier_at(p.macro_offset)) : via;
            flags += written_at(p.offset, name) ? "" : "i";
        } else if (macro != macros_.end()) {
            flags += "m";
            via = macro->second;
        } else if (!written_at(p.offset, name)) {
            flags += "i";
        }
        flags += f.lambda ? "l" : "";
        flags += f.in_template ? "t" : "";
        std::string key =
            std::to_string(p.offset) + (&list == &out_.calls ? "C" : "R") + std::to_string(id) + kind + name;
        if (seen_.insert(key).second) {
            list.push_back({f.function, (int)p.line, (int)p.column, kind, flags, id, name, via});
        }
    }

    static uint64_t spot(const Position &p) {
        return (uint64_t)p.offset << 32 | p.macro_offset;
    }

    // clang stops recording a macro after "#pragma push_macro, #undef, #pragma pop_macro", which happens to TEXT
    // around the Windows headers. So names of macros with parameters are looked up in the text, too.
    std::vector<std::pair<Position, CXCursor>> find_forgotten_macros(
        const std::unordered_map<std::string, CXCursor> &definitions) {
        std::vector<std::pair<Position, CXCursor>> out;
        Position p;
        p.file = main_;
        p.line = 1;
        for (size_t i = 0, line_start = 0; i < code_.size(); i++) {
            if (code_[i] == '\n') {
                p.line++;
                line_start = i + 1;
            }
            if (!word(code_[i]) || (i > 0 && word(code_[i - 1]))) {
                continue;
            }
            std::string name = identifier_at((unsigned)i);
            size_t next = code_.find_first_not_of(" \t\r\n", i + name.size());
            auto definition = definitions.find(name);
            if (definition == definitions.end() || next == std::string::npos || code_[next] != '(' ||
                macros_.count((unsigned)i) || out_.is_inactive((int)p.line)) {
                continue;
            }
            p.offset = p.macro_offset = (unsigned)i;
            p.column = (unsigned)(i - line_start + 1);
            macros_[p.offset] = name;
            out.push_back({p, definition->second});
        }
        return out;
    }

    void add_macro(const Position &p, CXCursor definition, const std::string &name, const char *flags) {
        int function = -1; // the innermost one comes last
        for (size_t i = 0; i < out_.functions.size(); i++) {
            const Function &fn = out_.functions[i];
            function = (int)p.line >= fn.first && (int)p.line <= fn.last ? (int)i : function;
        }
        int id = valid(definition) ? symbol(definition) : -1;
        out_.uses.push_back({function, (int)p.line, (int)p.column, "macro", flags, id, name, ""});
    }

    void add_inactive() {
        CXSourceRangeList *list = clang_getSkippedRanges(tu_, main_);
        for (unsigned i = 0; list && i < list->count; i++) {
            Position a = position(clang_getRangeStart(list->ranges[i])),
                     b = position(clang_getRangeEnd(list->ranges[i]));
            out_.inactive.push_back({(int)a.line, (int)b.line});
        }
        clang_disposeSourceRangeList(list);
    }

    // ---- uses

    static const char *access(CXCursor c, const Frame *f) {
        static const std::unordered_set<std::string> changing = {
            "operator+=", "operator-=", "operator*=",  "operator/=",  "operator|=", "operator&=",
            "operator^=", "operator%=", "operator<<=", "operator>>=", "operator++", "operator--"};
        for (; f; c = f->cursor, f = f->up) {
            CXCursor p = f->cursor;
            switch (p.kind) {
            case CXCursor_UnexposedExpr:
            case CXCursor_ParenExpr:
                continue;
            case CXCursor_BinaryOperator: {
                bool assigned = clang_getCursorBinaryOperatorKind(p) == CXBinaryOperator_Assign &&
                                clang_equalCursors(first_child(p), c);
                return assigned ? "write" : "read";
            }
            case CXCursor_CompoundAssignOperator:
                return clang_equalCursors(first_child(p), c) ? "rw" : "read";
            case CXCursor_UnaryOperator: {
                int op = clang_getCursorUnaryOperatorKind(p);
                return op == CXUnaryOperator_AddrOf ? "addr" : op <= CXUnaryOperator_PreDec ? "rw" : "read";
            }
            case CXCursor_CallExpr: {
                if (!clang_equalCursors(clang_Cursor_getArgument(p, 0), c)) {
                    return "read";
                }
                std::string name = take(clang_getCursorSpelling(p));
                return name == "operator=" ? "write" : changing.count(name) ? "rw" : "read";
            }
            default:
                return "read";
            }
        }
        return "read";
    }

    // libclang names a member like this in front of a constructor's body, in "{.Name = 1}" and in offsetof(T, Name).
    // Only the last one writes nothing.
    const char *named_member(const Frame &f) const {
        CXCursor p = f.cursor;
        size_t start = position(clang_getRangeStart(clang_getCursorExtent(p))).offset;
        bool braced = start < code_.size() && (code_[start] == '.' || code_[start] == '[');
        return p.kind == CXCursor_UnexposedExpr && !braced ? "read" : "write";
    }

    void function_named(CXCursor function, const Position &p, const Frame &f) {
        std::string name = take(clang_getCursorSpelling(function));
        if (!in_main(p) || (is_symbolic(name) && text_.compare(p.offset, 8, "operator") != 0)) {
            return; // "a * b" with operands that a template decides on: libclang gives any operator* it can see
        }
        if (!callees_.count(spot(p))) {
            int id = symbol(function);
            add(out_.uses, f, p, "funcref", "", id, symbol_name(id));
        }
    }

    void use(CXCursor c, const Frame &f) {
        CXCursor r = clang_getCursorReferenced(c);
        Position p = name_position(c);
        if (c.kind == CXCursor_OverloadedDeclRef || (valid(r) && r.kind == CXCursor_OverloadedDeclRef)) {
            CXCursor list = c.kind == CXCursor_OverloadedDeclRef ? c : r;
            CXCursor first = clang_getNumOverloadedDecls(list) ? clang_getOverloadedDecl(list, 0) : no_cursor();
            if (valid(first) && is_function(first.kind)) {
                function_named(first, name_position(list), f);
            }
            return;
        }
        if (!valid(r)) {
            std::string name = c.kind == CXCursor_TypeRef ? "" : name_before_end(c, p);
            if (!name.empty() && !callees_.count(spot(p))) {
                add(out_.uses, f, p, "dependent", "", -1, name);
            }
            return;
        }
        const char *kind = nullptr;
        if (is_function(r.kind)) {
            if (c.kind != CXCursor_TypeRef) {
                function_named(r, p, f);
            }
            return;
        }
        if (r.kind == CXCursor_EnumConstantDecl) {
            kind = "enum";
        } else if (r.kind == CXCursor_FieldDecl) {
            kind = c.kind == CXCursor_MemberRef ? named_member(f) : access(c, &f);
        } else if (r.kind == CXCursor_VarDecl && clang_getCursorLinkage(r) != CXLinkage_NoLinkage) {
            kind = access(c, &f);
        } else if (is_type(r.kind)) {
            kind = "type";
        } else if (r.kind == CXCursor_Namespace || r.kind == CXCursor_NamespaceAlias) {
            kind = "namespace";
        }
        if (kind) {
            int id = symbol(r);
            add(out_.uses, f, p, kind, "", id, symbol_name(id));
        }
    }

    // ---- fields that get a value by its position: "FFoo{1, 2}"

    struct Values {
        std::vector<CXCursor> all;
        size_t next;
        unsigned list; // where it starts
        bool braces;   // else parentheses: each value is for one field
    };

    static std::vector<CXCursor> parts_of(CXType record) { // its base classes, then the fields
        std::vector<CXCursor> out;
        auto keep = [](CXCursor c, void *data) {
            ((std::vector<CXCursor> *)data)->push_back(c);
            return CXVisit_Continue;
        };
        clang_visitCXXBaseClasses(record, keep, &out);
        clang_Type_visitFields(record, keep, &out);
        return out;
    }

    static bool is_record(CXCursor declaration) {
        return declaration.kind == CXCursor_StructDecl || declaration.kind == CXCursor_ClassDecl ||
               declaration.kind == CXCursor_UnionDecl;
    }

    // An object of the class can only be made by a constructor that somebody wrote.
    static bool has_constructor(CXCursor record) {
        CXCursor general = clang_getSpecializedCursorTemplate(record), source = valid(general) ? general : record,
                 definition = clang_getCursorDefinition(source);
        std::vector<CXCursor> parts = children(valid(definition) ? definition : source);
        return std::any_of(parts.begin(), parts.end(), [](CXCursor c) { return own_kind(c) == CXCursor_Constructor; });
    }

    static bool derives_from(CXType type, CXCursor base, int depth = 0) {
        enum { MAX_DEPTH = 20 };
        type = clang_getCanonicalType(type);
        CXCursor own = clang_getTypeDeclaration(type);
        if (!is_record(own) || depth > MAX_DEPTH) {
            return false;
        }
        std::vector<CXCursor> parts = parts_of(type);
        return clang_equalCursors(clang_getCanonicalCursor(own), clang_getCanonicalCursor(base)) ||
               std::any_of(parts.begin(), parts.end(), [&](CXCursor p) {
                   return p.kind == CXCursor_CXXBaseSpecifier && derives_from(clang_getCursorType(p), base, depth + 1);
               });
    }

    void add_position(CXCursor field, CXCursor value, const Values &values, const Frame &f) {
        Position p = position(clang_getRangeStart(clang_getCursorExtent(value)));
        if (!in_main(p) || p.offset <= values.list) { // or all of the list comes from a macro
            return;
        }
        int id = symbol(field);
        std::string flags =
            std::string("pi") + (p.macro_argument ? "a" : "") + (f.lambda ? "l" : "") + (f.in_template ? "t" : "");
        if (seen_.insert(std::to_string(p.offset) + "P" + std::to_string(id)).second) {
            out_.uses.push_back({f.function, (int)p.line, (int)p.column, "write", flags, id, symbol_name(id), ""});
        }
    }

    // One value for something of this type, or its parts one after the other: inner braces may be left out.
    void fill(CXType type, Values &values, const Frame &f, int depth) {
        enum { MAX_DEPTH = 20 };
        CXCursor value = values.all[values.next], record = clang_getTypeDeclaration(type);
        long long size = clang_getArraySize(type);
        CXType element = clang_getCanonicalType(clang_getArrayElementType(type));
        bool whole = !values.braces || strip(value).kind == CXCursor_InitListExpr || depth > MAX_DEPTH;
        if (!whole && size > 0) {
            bool text = strip(value).kind == CXCursor_StringLiteral && !is_record(clang_getTypeDeclaration(element));
            for (long long i = 0; !text && i < size && values.next < values.all.size(); i++) {
                fill(element, values, f, depth + 1);
            }
            whole = text;
        } else if (!whole && is_record(record) && !has_constructor(record) &&
                   !derives_from(clang_getCursorType(value), record)) {
            fill_record(type, values, f, depth + 1);
        } else {
            whole = true;
        }
        values.next += whole;
    }

    void fill_record(CXType type, Values &values, const Frame &f, int depth) {
        for (CXCursor part : parts_of(type)) {
            if (values.next >= values.all.size()) {
                return;
            }
            CXType its = clang_getCanonicalType(clang_getCursorType(part));
            std::string name = take(clang_getCursorSpelling(part));
            bool named = !name.empty() && name.find('(') == std::string::npos; // "(anonymous union at ...)"
            if (part.kind == CXCursor_FieldDecl && named) {
                add_position(part, values.all[values.next], values, f);
            } else if (part.kind == CXCursor_FieldDecl && clang_Cursor_isBitField(part)) {
                continue; // int : 4;
            }
            fill(its, values, f, depth);
            if (clang_getTypeDeclaration(type).kind == CXCursor_UnionDecl) {
                return;
            }
        }
    }

    void list(CXCursor c, const Frame &f) {
        CXType type = clang_getCanonicalType(clang_getCursorType(c));
        Position start = position(clang_getRangeStart(clang_getCursorExtent(c)));
        Values values = {children(c), 0, start.offset, c.kind == CXCursor_InitListExpr};
        bool written = in_main(start) && start.offset < code_.size() && (!values.braces || code_[start.offset] == '{');
        if (!written || values.all.empty()) { // or a macro makes the list
            return;
        }
        size_t first = position(clang_getRangeStart(clang_getCursorExtent(values.all[0]))).offset;
        if (first < code_.size() && (code_[first] == '.' || code_[first] == '[')) {
            bool lambda = strip(values.all[0]).kind == CXCursor_LambdaExpr;
            bool number = first + 1 < code_.size() && isdigit((unsigned char)code_[first + 1]);
            if (!lambda && !number) {
                return; // {.Name = 1}
            }
        }
        if (is_record(clang_getTypeDeclaration(type))) {
            if (values.all.size() > 1 ||
                !derives_from(clang_getCursorType(values.all[0]), clang_getTypeDeclaration(type))) {
                fill_record(type, values, f, 0);
            }
        } else if (clang_getArraySize(type) > 0) {
            fill(type, values, f, 0);
        }
    }

    // ---- calls

    static bool is_delegate(const std::string &scope, const std::string &name) {
        static const std::unordered_set<std::string> names = {"Broadcast", "Execute", "ExecuteIfBound"};
        return names.count(name) && contains_nocase(scope, "delegate");
    }

    // Where "TFoo<FBar>(...)" or "new FFoo" names the class.
    static bool find_type(const std::vector<CXCursor> &parts, bool placement, CXCursor &out) {
        for (CXCursor part : parts) {
            if (part.kind == CXCursor_TemplateRef) {
                out = part;
                return true; // what follows are its arguments
            }
            if (part.kind == CXCursor_TypeRef) {
                out = part; // "FOuter::FInner": the last one counts
            } else if (part.kind == CXCursor_CallExpr || (part.kind != CXCursor_NamespaceRef && !placement)) {
                break;
            }
        }
        return out.kind == CXCursor_TypeRef;
    }

    // "FFoo Name(1)" and "FFoo Name{1}", but not "FFoo Name = 1".
    bool in_parentheses(CXCursor variable, const Position &call) const {
        Position p = name_position(variable);
        size_t next = p.offset == call.offset && in_main(p)
                          ? code_.find_first_not_of(" \t\r\n", p.offset + identifier_at(p.offset).size())
                          : std::string::npos;
        return next != std::string::npos && (code_[next] == '(' || code_[next] == '{');
    }

    // What stands in front of the name of a variable, without the class that has it: "FFoo FHost::Name(1)".
    std::vector<CXCursor> type_parts(CXCursor variable) const {
        std::vector<CXCursor> parts = children(variable);
        size_t start = name_position(variable).offset;
        while (start > 2 && code_.compare(start - 2, 2, "::") == 0) {
            for (start -= 2; start > 0 && word(code_[start - 1]); start--) {}
        }
        std::erase_if(parts, [&](CXCursor c) {
            return c.kind == CXCursor_TypeRef && in_main(name_position(c)) && name_position(c).offset >= start &&
                   name_position(c).offset < name_position(variable).offset;
        });
        return parts;
    }

    void constructor(CXCursor call, CXCursor function, const Frame &f) {
        const Frame *up = &f;
        while (up && (up->cursor.kind == CXCursor_UnexposedExpr || up->cursor.kind == CXCursor_ParenExpr)) {
            up = up->up;
        }
        int parent = up ? up->cursor.kind : 0;
        CXCursor type = no_cursor();
        std::string flags, alias;
        Position p = name_position(call);
        bool in_new = parent == CXCursor_CXXNewExpr; // "new (Memory) FFoo": other expressions come before the type
        if (find_type(children(in_new || parent == CXCursor_CXXFunctionalCastExpr ? up->cursor : call), in_new, type)) {
            p = name_position(type);
            flags = "n";
        } else if (parent == CXCursor_VarDecl || parent == CXCursor_FieldDecl) {
            flags = in_parentheses(up->cursor, p) ? "vp" : "v";
            find_type(type_parts(up->cursor), false, type);
        } else if (parent == CXCursor_Constructor) {
            flags = "b";
        }
        flags += clang_Cursor_getNumArguments(call) <= 0 ? "z" : "";
        int id = symbol(function);
        Position written = name_position(type);
        if (valid(type) && in_main(written)) {
            alias = identifier_at(written.offset);
        }
        add(out_.calls, f, p, "ctor", flags, id, symbol_name(id), alias == symbol_name(id) ? "" : alias);
    }

    void dependent(CXCursor callee, const Frame &f) {
        CXCursor list = callee.kind == CXCursor_OverloadedDeclRef ? callee : clang_getCursorReferenced(callee);
        if (callee.kind != CXCursor_OverloadedDeclRef) {
            for (CXCursor c : children(callee)) {
                list = c.kind == CXCursor_OverloadedDeclRef ? c : list;
            }
        }
        unsigned count = valid(list) && list.kind == CXCursor_OverloadedDeclRef ? clang_getNumOverloadedDecls(list) : 0;
        CXCursor function = no_cursor();
        for (unsigned i = 0; i < count && !valid(function); i++) {
            CXCursor candidate = clang_getOverloadedDecl(list, i);
            function = is_function(candidate.kind) ? candidate : function; // the others are using-declarations
        }
        Position p = name_position(list);
        int id = valid(function) ? symbol(function) : -1;
        std::string name = id >= 0 ? symbol_name(id) : name_before_end(callee, p);
        size_t next = code_.find_first_not_of(" \t\r\n", p.offset + name.size());
        if (id < 0 && count && !p.macro_argument &&
            (next == std::string::npos || (code_[next] != '(' && code_[next] != '<'))) {
            return; // a variable template
        }
        if (!name.empty()) {
            callees_.insert(spot(p));
            add(out_.calls, f, p, "dependent", "", id, name, std::to_string(count));
        }
    }

    void through_variable(CXCursor callee, CXCursor variable, const Frame &f) {
        Position p = name_position(callee);
        bool lasting = valid(variable) &&
                       (variable.kind == CXCursor_FieldDecl ||
                        (variable.kind == CXCursor_VarDecl && clang_getCursorLinkage(variable) != CXLinkage_NoLinkage));
        std::string name = valid(variable) ? take(clang_getCursorSpelling(variable)) : "";
        add(out_.calls, f, p, "pointer", "", lasting ? symbol(variable) : -1, name);
    }

    // "a < b" in a template: a call of an operator that is not known yet.
    bool dependent_operator(CXCursor call, const Frame &f) {
        for (CXCursor c : children(call)) {
            CXCursor list = strip(c), r = clang_getCursorReferenced(list);
            list = list.kind != CXCursor_OverloadedDeclRef && valid(r) ? r : list;
            if (list.kind != CXCursor_OverloadedDeclRef || !clang_getNumOverloadedDecls(list)) {
                continue;
            }
            CXCursor first = clang_getOverloadedDecl(list, 0);
            std::string name = take(clang_getCursorSpelling(first));
            if (is_symbolic(name) && is_function(first.kind)) {
                Position p = name_position(list);
                callees_.insert(spot(p));
                add(out_.calls, f, p, "operator", "d", -1, name);
                return true;
            }
        }
        // Without any candidate there is only the text to tell: a real call has a parenthesis behind the callee.
        Position end = position(clang_getRangeEnd(clang_getCursorExtent(first_child(call))));
        size_t next = in_main(end) ? text_.find_first_not_of(" \t\r\n", end.offset) : std::string::npos;
        if (next != std::string::npos && text_[next] != '(') {
            if (!end.macro_argument) {
                add(out_.calls, f, end, "operator", "d", -1, "");
            }
            return true;
        }
        return false;
    }

    void operator_call(CXCursor call, CXCursor function, const Frame &f) {
        Position p = name_position(call);
        for (CXCursor c : children(call)) {
            CXCursor s = strip(c);
            if ((s.kind == CXCursor_DeclRefExpr || s.kind == CXCursor_MemberRefExpr) &&
                clang_equalCursors(clang_getCursorReferenced(s), function)) {
                p = name_position(s);
                callees_.insert(spot(p));
                break;
            }
        }
        int id = symbol(function);
        std::string name = symbol_name(id);
        const char *kind = "operator";
        if (name == "operator()") {
            std::string owner = take(clang_getCursorSpelling(clang_getCursorSemanticParent(function)));
            kind = contains_nocase(owner, "lambda") ? "lambda" : "functor";
            CXCursor object = strip(clang_Cursor_getArgument(call, 0));
            if (object.kind == CXCursor_DeclRefExpr || object.kind == CXCursor_MemberRefExpr) { // "Callback(x)"
                std::string variable = take(clang_getCursorSpelling(object));
                p = name_position(object);
                name = variable.empty() ? name : variable;
            }
        }
        add(out_.calls, f, p, kind, "", id, name);
    }

    void named_call(CXCursor call, CXCursor callee, CXCursor function, const Frame &f) {
        Position p = name_position(callee);
        int id = symbol(function), kind = own_kind(function);
        const Symbol &s = out_.symbols[(size_t)id];
        std::string name = last_name(s.name), flags;
        callees_.insert(spot(p));
        const char *type = "free";
        if (kind == CXCursor_ConversionFunction) {
            type = "conversion";
        } else if (kind == CXCursor_Destructor) {
            type = "dtor";
        } else if (is_member(function)) {
            bool dispatched = s.has('V') && clang_Cursor_isDynamicCall(call);
            type = s.has('S') ? "static" : dispatched ? "virtual" : "method";
            flags = s.has('V') && !dispatched ? "q" : "";
            type = is_delegate(scope_of(s.name), name) ? "delegate" : type;
        } else if (s.decl.file.empty()) {
            type = "builtin";
        }
        add(out_.calls, f, p, type, flags, id, name);
    }

    void call(CXCursor c, const Frame &f) {
        CXCursor function = clang_getCursorReferenced(c);
        bool known = valid(function) && is_function(function.kind);
        if (known && own_kind(function) == CXCursor_Constructor) {
            constructor(c, function, f);
            return;
        }
        if (known && own_kind(function) != CXCursor_ConversionFunction &&
            is_symbolic(take(clang_getCursorSpelling(function)))) {
            operator_call(c, function, f);
            return;
        }
        if (f.in_template && !known && dependent_operator(c, f)) {
            return;
        }
        CXCursor callee = strip(first_child(c));
        switch (callee.kind) {
        case CXCursor_DeclRefExpr:
        case CXCursor_MemberRefExpr:
        case CXCursor_OverloadedDeclRef:
        case CXCursor_UnexposedExpr:
            break;
        case CXCursor_TypeRef: // T(x) in a template
        case CXCursor_TemplateRef:
        case CXCursor_NamespaceRef:
            return;
        default: // Get()(x), (*p)(x): libclang names the inner function
            if (valid(callee)) {
                through_variable(callee, no_cursor(), f);
            }
            return;
        }
        CXCursor r = clang_getCursorReferenced(callee);
        if (valid(r) && is_function(r.kind)) {
            named_call(c, callee, r, f);
        } else if (valid(r) && clang_isDeclaration(r.kind) && !(f.in_template && r.kind == CXCursor_UnexposedDecl)) {
            through_variable(callee, r, f);
        } else {
            dependent(callee, f);
        }
    }

    // ---- the tree

    bool has_base_method(int method) const { // a declaration and its definition are the same symbol
        return std::any_of(out_.hides.begin(), out_.hides.end(), [&](auto &h) { return h.first == method; });
    }

    // Methods called `name` in the base classes of `type`.
    void find_hidden(CXCursor type, const std::string &name, int method, int depth) {
        enum { MAX_DEPTH = 40 };
        CXCursor definition = clang_getCursorDefinition(type);
        for (CXCursor part :
             depth < MAX_DEPTH ? children(valid(definition) ? definition : type) : std::vector<CXCursor>()) {
            if (part.kind == CXCursor_CXXBaseSpecifier) {
                CXCursor base = clang_getTypeDeclaration(clang_getCanonicalType(clang_getCursorType(part)));
                if (valid(base) && clang_isDeclaration(base.kind)) {
                    find_hidden(base, name, method, depth + 1);
                }
            } else if (depth > 0 && own_kind(part) == CXCursor_CXXMethod &&
                       take(clang_getCursorSpelling(part)) == name) {
                int hidden = symbol(part);
                if (hidden != method) {
                    out_.hides.push_back({method, hidden});
                }
            }
        }
    }

    int function_body(CXCursor c) {
        Position name = name_position(c);
        if (!in_main(name)) {
            return -1;
        }
        CXSourceRange range = clang_getCursorExtent(c);
        Position a = position(clang_getRangeStart(range)), b = position(clang_getRangeEnd(range));
        Function fn;
        fn.symbol = symbol(c);
        fn.line = (int)name.line, fn.column = (int)name.column;
        fn.first = (int)std::min(a.line, name.line), fn.last = (int)std::max(b.line, name.line);
        fn.flags = is_templated(c) ? "T" : "";
        fn.flags += macros_.count(name.offset) || name.macro_argument ? "M" : "";
        out_.functions.push_back(fn);
        return (int)out_.functions.size() - 1;
    }

    void visit(CXCursor c, const Frame *up) {
        if (clang_isAttribute(c.kind)) {
            return;
        }
        Frame here = up ? *up : Frame{c, nullptr, -1, false, false};
        here.up = up;
        here.cursor = c;
        if (is_function(c.kind)) {
            here.lambda = false;
            here.in_template |= is_templated(c); // a friend defined in a class template belongs to it as well
            here.function = has_body(c) ? function_body(c) : -1;
            int id = symbol(c); // for what it overrides
            if (own_kind(c) == CXCursor_CXXMethod && in_main(name_position(c)) &&
                out_.symbols[(size_t)id].overrides.empty() && !has_base_method(id)) {
                find_hidden(clang_getCursorSemanticParent(c), take(clang_getCursorSpelling(c)), id, 0);
            }
        } else if (c.kind == CXCursor_LambdaExpr) {
            here.lambda = true;
        } else if (c.kind == CXCursor_ClassTemplate || c.kind == CXCursor_ClassTemplatePartialSpecialization) {
            here.in_template = true;
        } else if (up && c.kind == CXCursor_CallExpr) {
            call(c, *up);
        } else if (up && (c.kind == CXCursor_InitListExpr || c.kind == CXCursor_CXXParenListInitExpr)) {
            lists_.push_back({c, *up});
        } else if (up && ((c.kind >= CXCursor_TypeRef && c.kind <= CXCursor_VariableRef) ||
                          c.kind == CXCursor_DeclRefExpr || c.kind == CXCursor_MemberRefExpr)) {
            if (c.kind != CXCursor_LabelRef && c.kind != CXCursor_CXXBaseSpecifier) {
                use(c, *up);
            }
        }
        struct Context {
            Walker *self;
            Frame *frame;
        } context{this, &here};
        clang_visitChildren(
            c,
            [](CXCursor child, CXCursor, void *data) {
                auto *context = (Context *)data;
                context->self->visit(child, context->frame);
                return CXChildVisit_Continue;
            },
            &context);
    }
};
} // namespace

void walk(CXTranslationUnit tu, CXFile main_file, const std::string &root, CallFile &out) {
    Walker(tu, main_file, root, out).run();
}

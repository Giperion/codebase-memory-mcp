#include "clangd.h"
#include "yyjson/yyjson.h"
#include <cstdlib>
#include <cstring>
#include <set>

struct Clangd::Answers {
    const std::string *text = nullptr;
    bool diagnostics = false, inactive = false, symbols = false;
};

static std::string file_uri(const std::string &path) {
    std::string out = "file:///";
    for (unsigned char c : path) {
        char hex[8];
        snprintf(hex, sizeof hex, "%%%02X", c);
        out += isalnum(c) || strchr("/:._-~", c) ? std::string(1, (char)c) : std::string(hex);
    }
    return out;
}

static std::string to_json(yyjson_mut_doc *doc) {
    size_t size = 0;
    char *text = yyjson_mut_write(doc, 0, &size);
    std::string out(text ? text : "", size);
    free(text);
    yyjson_mut_doc_free(doc);
    return out;
}

static yyjson_mut_val *message(yyjson_mut_doc *doc, const char *method, int id) {
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_str(doc, root, "method", method);
    if (id >= 0) {
        yyjson_mut_obj_add_int(doc, root, "id", id);
    }
    return yyjson_mut_obj_add_obj(doc, root, "params");
}

static std::string compile_command(const std::string &file, const Strings &command, const std::string &cwd) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val *params = message(doc, "workspace/didChangeConfiguration", -1);
    yyjson_mut_val *settings = yyjson_mut_obj_add_obj(doc, params, "settings");
    yyjson_mut_val *changes = yyjson_mut_obj_add_obj(doc, settings, "compilationDatabaseChanges");
    yyjson_mut_val *entry = yyjson_mut_obj_add_obj(doc, changes, file.c_str());
    yyjson_mut_obj_add_strcpy(doc, entry, "workingDirectory", cwd.c_str());
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, entry, "compilationCommand");
    for (const std::string &arg : command) {
        yyjson_mut_arr_add_strcpy(doc, list, arg.c_str());
    }
    return to_json(doc);
}

static std::string open_message(const std::string &uri, const std::string &text, bool c, int version) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val *item = yyjson_mut_obj_add_obj(doc, message(doc, "textDocument/didOpen", -1), "textDocument");
    yyjson_mut_obj_add_strcpy(doc, item, "uri", uri.c_str());
    yyjson_mut_obj_add_str(doc, item, "languageId", c ? "c" : "cpp");
    yyjson_mut_obj_add_int(doc, item, "version", version);
    yyjson_mut_obj_add_strncpy(doc, item, "text", text.data(), text.size());
    return to_json(doc);
}

static std::string document_message(const char *method, const std::string &uri, int id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val *item = yyjson_mut_obj_add_obj(doc, message(doc, method, id), "textDocument");
    yyjson_mut_obj_add_strcpy(doc, item, "uri", uri.c_str());
    return to_json(doc);
}

bool Clangd::send(const std::string &json) {
    return process_.write("Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json);
}

bool Clangd::receive(std::string &json, double deadline) {
    size_t head;
    while ((head = input_.find("\r\n\r\n")) == std::string::npos) {
        if (!process_.read(input_, deadline)) {
            return false;
        }
    }
    size_t length = strtoull(input_.c_str() + input_.find("Content-Length:") + 15, nullptr, 10);
    while (input_.size() < head + 4 + length) {
        if (!process_.read(input_, deadline)) {
            return false;
        }
    }
    json = input_.substr(head + 4, length);
    input_.erase(0, head + 4 + length);
    return true;
}

bool Clangd::ensure_started() {
    if (process_.running() && process_.memory() < memory_limit_ / 2) {
        return true;
    }
    input_.clear();
    // The empty compile command folder keeps clangd from looking for compile_commands.json in the source tree.
    bool ok = process_.start({llvm_bin_ + "/clangd.exe", "--background-index=false", "--clang-tidy=false",
                              "--enable-config=false", "--offset-encoding=utf-8", "--pch-storage=memory", "-j=2",
                              "--log=error", "--compile-commands-dir=" + work_dir_},
                             work_dir_, memory_limit_);
    std::string answer;
    ok = ok &&
         send("{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{\"processId\":null,\"rootUri\":null,"
              "\"capabilities\":{\"textDocument\":{\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true},"
              "\"inactiveRegionsCapabilities\":{\"inactiveRegions\":true}}}}}") &&
         receive(answer, seconds_now() + 60) && send("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    if (!ok) {
        process_.stop();
    }
    return ok;
}

static int line_of(yyjson_val *range, const char *end) {
    return (int)yyjson_get_int(yyjson_obj_get(yyjson_obj_get(range, end), "line")) + 1;
}

static void read_diagnostics(yyjson_val *list, Reference &out) {
    size_t i, n;
    yyjson_val *item;
    out.errors = out.fatal = 0;
    out.messages.clear();
    yyjson_arr_foreach(list, i, n, item) {
        if (yyjson_get_int(yyjson_obj_get(item, "severity")) != 1) {
            continue;
        }
        std::string text = yyjson_get_str(yyjson_obj_get(item, "message"));
        out.errors++;
        out.fatal += text.find("file not found") != std::string::npos;
        if (out.messages.size() < 20) {
            out.messages.push_back({line_of(yyjson_obj_get(item, "range"), "start"), text});
        }
    }
}

static void read_inactive(yyjson_val *list, Reference &out) {
    size_t i, n;
    yyjson_val *item;
    out.inactive.clear();
    yyjson_arr_foreach(list, i, n, item) {
        out.inactive.push_back({line_of(item, "start"), line_of(item, "end")});
    }
}

void Clangd::handle(const std::string &json, Answers &answers, Reference &out) {
    yyjson_doc *doc = yyjson_read(json.data(), json.size(), 0);
    yyjson_val *root = yyjson_doc_get_root(doc), *params = yyjson_obj_get(root, "params");
    const char *method = yyjson_get_str(yyjson_obj_get(root, "method"));
    yyjson_val *id = yyjson_obj_get(root, "id");
    if (method && !strcmp(method, "textDocument/publishDiagnostics")) {
        if (yyjson_get_int(yyjson_obj_get(params, "version")) == version_) {
            read_diagnostics(yyjson_obj_get(params, "diagnostics"), out);
            answers.diagnostics = true;
        }
    } else if (method && !strcmp(method, "textDocument/inactiveRegions")) {
        read_inactive(yyjson_obj_get(params, "regions"), out); // has no version, but only one file is open at a time
        answers.inactive = true;
    } else if (!method && id && yyjson_get_int(id) == version_) {
        yyjson_val *result = yyjson_obj_get(root, "result");
        if (yyjson_is_arr(result)) {
            append_symbols(*answers.text, result, out.symbols);
        } else {
            const char *text = yyjson_get_str(yyjson_obj_get(yyjson_obj_get(root, "error"), "message"));
            out.failure = std::string("documentSymbol: ") + (text ? text : "no result");
            answers.diagnostics = answers.inactive = true;
        }
        answers.symbols = true;
    }
    yyjson_doc_free(doc);
}

bool Clangd::parse(const std::string &file, const std::string &text, const Strings &arguments, const std::string &cwd,
                   double timeout, Reference &out) {
    if (!ensure_started()) {
        out.failure = "clangd does not start";
        return false;
    }
    Strings command = {llvm_bin_ + "/clang-cl.exe"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    command.push_back(file);
    std::string uri = file_uri(file);
    Answers answers;
    answers.text = &text;
    version_++;
    bool c = extension(file) == ".c";
    bool ok = send(compile_command(file, command, cwd)) && send(open_message(uri, text, c, version_)) &&
              send(document_message("textDocument/documentSymbol", uri, version_));
    double deadline = seconds_now() + timeout;
    std::string json;
    while (ok && !(answers.symbols && answers.diagnostics && answers.inactive)) {
        ok = receive(json, deadline);
        if (ok) {
            handle(json, answers, out);
        }
    }
    if (!ok) {
        out.failure = seconds_now() > deadline ? "timeout" : "clangd crashed or ran out of memory";
        process_.stop();
        return false;
    }
    send(document_message("textDocument/didClose", uri, -1));
    return out.failure.empty();
}

// ---- document symbols --------------------------------------------------------------------------------------------

namespace {
bool is_word(char c) {
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

// Turns the tree of clangd, in which macro invocations are nodes of their own, into flat symbols.
class SymbolReader {
  public:
    SymbolReader(const std::string &text, std::vector<RefSymbol> &out) : text_(text), out_(out) {
        for (size_t i = 0; i <= text.size(); i++) {
            if (i == 0 || text[i - 1] == '\n') {
                lines_.push_back(i);
            }
        }
    }
    struct Context {
        std::string scope;
        std::string macro; // the invocation around the current node
        size_t macro_start = 0, macro_end = 0;
        std::set<std::string> macro_arguments;
        std::string type_name;
        bool in_type = false, in_enum = false;
    };
    void read(yyjson_val *list, const Context &context) {
        size_t i, n;
        yyjson_val *item;
        yyjson_arr_foreach(list, i, n, item) {
            node(item, context, name_after(list, i));
        }
    }

  private:
    const std::string &text_;
    std::vector<RefSymbol> &out_;
    std::vector<size_t> lines_;
    std::set<std::string> seen_; // one macro argument can name a class, its constructor and more

    size_t offset(yyjson_val *position) const {
        size_t line = (size_t)yyjson_get_int(yyjson_obj_get(position, "line"));
        size_t at = lines_[std::min(line, lines_.size() - 1)];
        return std::min(at + (size_t)yyjson_get_int(yyjson_obj_get(position, "character")), text_.size());
    }

    // clangd names "operator T()" after the resolved type, "operator type-parameter-0-0".
    std::string conversion_name(size_t at) const {
        std::string out;
        for (char c : text_.substr(at, text_.find('(', at) - at)) {
            bool space = isspace((unsigned char)c);
            if (!space || out.back() != ' ') {
                out += space ? ' ' : c;
            }
        }
        while (out.back() == ' ') {
            out.pop_back();
        }
        return out;
    }

    // "typedef struct { ... } Name;": the declaration after an unnamed type starts where the type starts or before.
    std::string name_after(yyjson_val *list, size_t i) const {
        yyjson_val *type = yyjson_arr_get(list, i), *next = yyjson_arr_get(list, i + 1);
        if (!next || string_of(type, "name")[0] != '(') {
            return "";
        }
        size_t start = offset(yyjson_obj_get(yyjson_obj_get(next, "range"), "start"));
        bool same = start <= offset(yyjson_obj_get(yyjson_obj_get(type, "range"), "start"));
        std::string name = string_of(next, "name");
        return same && name[0] != '(' ? name : "";
    }

    static std::string string_of(yyjson_val *node, const char *key) {
        const char *s = yyjson_get_str(yyjson_obj_get(node, key));
        return s ? s : "";
    }

    // Reads "NAME(arguments)".
    void enter_macro(size_t at, Context &out) const {
        out.macro_start = at;
        out.macro_arguments.clear();
        while (at < text_.size() && is_word(text_[at])) {
            at++;
        }
        out.macro_end = at;
        while (at < text_.size() && isspace((unsigned char)text_[at])) {
            at++;
        }
        int depth = 0;
        for (std::string word; at < text_.size() && (depth > 0 || text_[at] == '('); at++) {
            if (is_word(text_[at])) {
                word += text_[at];
                continue;
            }
            if (!word.empty()) {
                out.macro_arguments.insert(word);
            }
            word.clear();
            depth += (text_[at] == '(') - (text_[at] == ')');
            out.macro_end = at + 1;
        }
    }

    std::string word_at(size_t at) const {
        size_t end = at > 0 && is_word(text_[at - 1]) ? text_.size() : at; // the place may be one in another file
        while (end < text_.size() && is_word(text_[end])) {
            end++;
        }
        return end == text_.size() ? "" : text_.substr(at, end - at);
    }

    // "A::B<C::D>::name" -> "A::B<C::D>" and "name"
    static void split_qualifier(std::string &name, std::string &qualifier) {
        int depth = 0;
        size_t cut = 0;
        for (size_t i = 0; i + 1 < name.size(); i++) {
            if (depth == 0 && name.compare(i, 8, "operator") == 0 && (i == 0 || name[i - 1] == ':') &&
                (i + 8 == name.size() || !is_word(name[i + 8]))) {
                break;
            }
            depth += (name[i] == '<') - (name[i] == '>');
            if (depth == 0 && name[i] == ':' && name[i + 1] == ':') {
                cut = i + 2;
            }
        }
        qualifier = cut ? name.substr(0, cut - 2) : "";
        name = name.substr(cut);
    }

    static std::string base_of(const std::string &name) {
        if (name.rfind("operator", 0) == 0 && (name.size() == 8 || !is_word(name[8]))) {
            return "operator";
        }
        return name.substr(0, name.find('<'));
    }

    bool spelled_at(size_t at, const std::string &name) const {
        std::string base = base_of(name);
        if (name[0] == '~') {
            return at < text_.size() && text_[at] == '~';
        }
        return text_.compare(at, base.size(), base) == 0 &&
               (at + base.size() >= text_.size() || !is_word(text_[at + base.size()]));
    }

    static std::string kind_of(int64_t lsp, const std::string &detail, const std::string &name, const Context &ctx,
                               bool qualified) {
        std::string what = detail.rfind("template ", 0) == 0 ? detail.substr(9) : detail;
        switch (lsp) {
        case 3:
            return "namespace";
        case 5:
            return what == "type alias" ? "alias" : what == "union" || what == "struct" ? what : "class";
        case 6:
        case 9:
            return "method";
        case 7:
        case 8:
            return "field";
        case 10:
            return ctx.in_enum ? "enum_member" : "enum";
        case 11:
            return "interface";
        case 12:
            return name.rfind("operator ", 0) == 0 && (ctx.in_type || qualified) ? "method" : "function";
        default:
            return "variable";
        }
    }

    void classify(RefSymbol &s, const std::string &code, const Context &ctx, bool spelled) const {
        bool type = s.kind == "class" || s.kind == "struct" || s.kind == "union" || s.kind == "enum";
        bool body = !code.empty() && code.back() == '}';
        s.flags |= spelled ? SYM_SPELLED : 0;
        s.flags |= body || code.find('{') != std::string::npos ? SYM_DEFINITION : 0;
        s.flags |= type && ctx.macro.empty() && !(s.flags & SYM_DEFINITION) ? SYM_FORWARD : 0;
        s.flags |= s.kind == "function" && ctx.in_type ? SYM_IN_CLASS_FRIEND : 0;
        if (code.rfind("using", 0) == 0 && s.kind != "alias") {
            s.flags |= SYM_OPTIONAL;
        }
        size_t after = code.find_first_not_of(" \t\r\n", code.rfind("extern", 0) == 0 ? 6 : 0);
        if (after != std::string::npos && code.compare(after, 8, "template") == 0) {
            after = code.find_first_not_of(" \t\r\n", after + 8);
            s.flags |= after != std::string::npos && code[after] != '<' ? SYM_OPTIONAL : 0;
        }
        if (s.name[0] == '<') { // <deduction guide for X>
            s.flags |= SYM_OPTIONAL;
        }
    }

    void note_paste(RefSymbol &s, const Context &ctx) const {
        for (const std::string &argument : ctx.macro_arguments) {
            if (argument.size() > s.pasted_from.size() && s.name.find(argument) != std::string::npos) {
                s.pasted_from = argument;
            }
        }
    }

    void node(yyjson_val *item, Context outer, const std::string &name_after) {
        yyjson_val *range = yyjson_obj_get(item, "range"), *selection = yyjson_obj_get(item, "selectionRange");
        size_t at = offset(yyjson_obj_get(selection, "start"));
        int64_t lsp = yyjson_get_int(yyjson_obj_get(item, "kind"));
        if (at < outer.macro_start || at >= outer.macro_end) { // after "NAMESPACE_BEGIN" ordinary code follows
            outer.macro.clear();
        }
        Context inner = outer;
        RefSymbol s;
        s.name = string_of(item, "name");
        if (lsp == 1) { // "#pragma mark" groups what follows it
            read(yyjson_obj_get(item, "children"), outer);
            return;
        }
        if (lsp == 15) {
            inner.macro = s.name;
            enter_macro(at, inner);
            read(yyjson_obj_get(item, "children"), inner);
            return;
        }
        bool anonymous = s.name.empty() || s.name[0] == '(';
        std::string qualifier, detail = string_of(item, "detail");
        split_qualifier(s.name, qualifier);
        s.kind = kind_of(lsp, detail, s.name, outer, !qualifier.empty());
        bool spelled = !anonymous && spelled_at(at, s.name);
        if (spelled && s.name.rfind("operator ", 0) == 0 && s.name != "operator new" && s.name != "operator delete") {
            s.name = conversion_name(at);
        }
        if (!anonymous && !spelled && outer.macro.empty()) { // "namespace VERSION_NAME {"
            s.pasted_from = word_at(at);
        }
        if (!anonymous) {
            size_t start = offset(yyjson_obj_get(range, "start")), end = offset(yyjson_obj_get(range, "end"));
            std::string code = text_.substr(start, end - start);
            classify(s, code, outer, spelled);
            if (s.kind == "namespace" && spelled && code.find('{') == std::string::npos && outer.macro.empty() &&
                !(s.flags & SYM_OPTIONAL)) {
                s.kind = "alias"; // namespace A = B;
            }
            add(s, at, qualifier, item, outer);
        }
        std::string part = spelled                           ? s.name
                           : anonymous && name_after.empty() ? ""
                                                             : "?" + (anonymous ? name_after : s.name);
        part += s.pasted_from.empty() ? "" : "|" + s.pasted_from;
        for (const std::string &p : {qualifier, part}) {
            inner.scope += (inner.scope.empty() || p.empty() ? "" : "::") + p;
        }
        inner.type_name = s.name;
        inner.in_enum = s.kind == "enum";
        inner.in_type = s.kind == "class" || s.kind == "struct" || s.kind == "union";
        read(yyjson_obj_get(item, "children"), inner);
    }

    // What the compiler sees and what somebody wanted to say with the macro differ. False: leave the symbol out.
    bool adapt_to_macro(RefSymbol &s, size_t at, yyjson_val *item, const Context &ctx) {
        bool type = s.kind == "class" || s.kind == "struct";
        bool delegate = contains_nocase(s.macro, "DELEGATE") || s.macro.rfind("DECLARE_EVENT", 0) == 0 ||
                        s.macro == "DECLARE_DERIVED_EVENT" || s.macro.rfind("DECLARE_TS_MULTICAST", 0) == 0;
        if (type && !delegate && yyjson_arr_size(yyjson_obj_get(item, "children")) == 0) {
            s.flags |= SYM_FORWARD; // DECLARE_CAST_BY_FLAG(FThis)
        }
        if (s.kind == "namespace") {
            s.flags |= SYM_OPTIONAL; // UE_DECLARE_ERROR(Module, ...) opens it for its own names
        }
        if (s.kind == "method" && ctx.in_type && s.name == base_of(ctx.type_name)) {
            s.flags |= SYM_OPTIONAL; // UE_NONCOPYABLE(FThis) declares constructors
        }
        if (!(s.flags & SYM_SPELLED)) {
            note_paste(s, ctx);
            return true;
        }
        if (delegate && (type || s.kind == "alias")) {
            s.kind = "delegate";
        }
        return seen_.insert(std::to_string(at)).second;
    }

    void add(RefSymbol s, size_t at, const std::string &qualifier, yyjson_val *item, const Context &ctx) {
        s.line = line_of(yyjson_obj_get(item, "selectionRange"), "start");
        s.column = (int)(at - lines_[(size_t)s.line - 1]) + 1;
        s.end_line = line_of(yyjson_obj_get(item, "range"), "end");
        s.scope = ctx.scope + (ctx.scope.empty() || qualifier.empty() ? "" : "::") + qualifier;
        s.flags |= qualifier.empty() ? 0 : SYM_QUALIFIED;
        s.macro = ctx.macro;
        if (s.macro.empty() || adapt_to_macro(s, at, item, ctx)) {
            out_.push_back(std::move(s));
        }
    }
};
} // namespace

void append_symbols(const std::string &text, const void *document_symbols, std::vector<RefSymbol> &out) {
    SymbolReader(text, out).read((yyjson_val *)document_symbols, {});
}

// ---- macros ------------------------------------------------------------------------------------------------------

namespace {
// Follows "#line N "file"" and picks the "#define" lines of one file out of the preprocessor output.
class MacroReader {
  public:
    MacroReader(const std::string &file, Reference &out) : file_(lower(file)), out_(out) {}
    void line(std::string_view s) {
        if (s.rfind("#line ", 0) == 0 || s.rfind("# ", 0) == 0) {
            marker(s.substr(s[1] == ' ' ? 2 : 6));
            return;
        }
        if (inside_ && s.rfind("#define ", 0) == 0) {
            size_t end = 8;
            while (end < s.size() && is_word(s[end])) {
                end++;
            }
            add(std::string(s.substr(8, end - 8)));
        }
        line_++;
    }

  private:
    std::string file_;
    Reference &out_;
    std::set<std::pair<int, std::string>> seen_;
    int line_ = 0;
    bool inside_ = false;

    void marker(std::string_view s) {
        line_ = atoi(std::string(s.substr(0, 12)).c_str());
        size_t open = s.find('"'), close = s.rfind('"');
        if (open == std::string::npos || open == close) {
            return;
        }
        std::string name;
        for (char c : s.substr(open + 1, close - open - 1)) {
            if (c == '\\') {
                c = '/';
            }
            if (c != '/' || name.empty() || name.back() != '/') {
                name += c;
            }
        }
        inside_ = lower(name) == file_;
    }

    void add(const std::string &name) {
        if (seen_.insert({line_, name}).second) {
            RefSymbol s;
            s.kind = "macro";
            s.name = name;
            s.line = s.end_line = line_;
            s.flags = SYM_SPELLED | SYM_DEFINITION;
            out_.symbols.push_back(s);
        }
    }
};
} // namespace

bool collect_macros(const std::string &llvm_bin, const std::string &work_dir, const std::string &file,
                    const Strings &arguments, const std::string &cwd, Reference &out) {
    char name[32];
    snprintf(name, sizeof name, "/%016llx.rsp", (unsigned long long)fnv1a(file));
    std::string rsp = work_dir + name; // the include folders of a plugin do not fit on a command line
    write_file(rsp, quote_command(arguments, '\n'));
    Process process;
    if (!process.start({llvm_bin + "/clang-cl.exe", "@" + rsp, "/E", "-Xclang", "-dD", file}, cwd, 8ull << 30)) {
        return false;
    }
    process.close_input();
    MacroReader reader(file, out);
    std::string buffer;
    double deadline = seconds_now() + 300;
    size_t lines = 0;
    while (process.read(buffer, deadline)) {
        size_t start = 0;
        for (size_t end; (end = buffer.find('\n', start)) != std::string::npos; start = end + 1) {
            size_t stop = end > start && buffer[end - 1] == '\r' ? end - 1 : end;
            reader.line(std::string_view(buffer).substr(start, stop - start));
            lines++;
        }
        buffer.erase(0, start);
    }
    remove_file(rsp);
    return lines > 0;
}

#include "../commands.h"
#include "links.h"
#include <algorithm>
#include <set>

static bool word(char c) {
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

// ---- the scanner

static std::vector<NamedSymbol> scan_file(const std::string &root, const std::string &file) {
    enum { PADDING = 64 };
    std::vector<NamedSymbol> out;
    std::string text;
    const cbm_lang_module_t *language = cbm_lang_for_path(file.c_str());
    if (!language || !read_file(root + "/" + file, text)) {
        return out;
    }
    size_t start = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0, size = text.size() - start;
    text.append(PADDING, '\0');
    cbm_sym_sink_t sink;
    cbm_sym_sink_init(&sink);
    language->scan(file.c_str(), text.data() + start, size, &sink);
    std::string scope(4096, '\0');
    for (uint32_t i = 0; i < sink.count; i++) {
        const cbm_symbol_t &s = sink.items[i];
        size_t length = cbm_sym_scope(&sink, (int32_t)i, "::", scope.data(), scope.size());
        out.push_back({file,
                       scope.substr(0, std::min(length, scope.size() - 1)),
                       {s.name, s.name_len},
                       (int)s.line,
                       s.kind,
                       s.flags});
    }
    cbm_sym_sink_free(&sink);
    return out;
}

const std::vector<NamedSymbol> &SymbolIndex::symbols(const std::string &file) {
    auto [it, fresh] = files_.try_emplace(lower(file));
    if (fresh && is_indexed(file)) {
        it->second = scan_file(root_, file);
    }
    return it->second;
}

static void list_tree(const std::string &root, const std::string &dir, Strings &out) {
    static const std::set<std::string> output = {"Intermediate", "Binaries", "Saved", "DerivedDataCache"};
    for (const DirEntry &e : list_dir(dir.empty() ? root : root + "/" + dir)) {
        std::string path = dir.empty() ? e.name : dir + "/" + e.name;
        if (!e.is_dir) {
            if (cbm_lang_for_path(path.c_str())) {
                out.push_back(path);
            }
        } else if (e.name[0] != '.' && !(output.count(e.name) && path.find("/Source/") == std::string::npos)) {
            list_tree(root, path, out);
        }
    }
}

size_t SymbolIndex::scan_tree() {
    Strings files;
    list_tree(root_, "", files);
    std::sort(files.begin(), files.end());
    std::vector<std::vector<NamedSymbol>> found(files.size());
    parallel_for(files.size(), 24, [&](size_t i) {
        for (NamedSymbol &s : scan_file(root_, files[i])) {
            bool function = s.kind == CBM_SYM_FUNCTION || s.kind == CBM_SYM_METHOD;
            if (function && s.flags & CBM_SYMF_DEFINITION) {
                found[i].push_back(std::move(s));
            }
        }
    });
    for (auto &list : found) {
        for (NamedSymbol &s : list) {
            functions_[s.name].push_back(std::move(s));
        }
    }
    return files.size();
}

bool SymbolIndex::defines_type(const std::string &file, const std::string &name) {
    for (const NamedSymbol &s : symbols(file)) {
        bool type = s.kind >= CBM_SYM_CLASS && s.kind <= CBM_SYM_INTERFACE;
        if (type && !(s.flags & CBM_SYMF_FORWARD) && s.name == name) {
            return true;
        }
    }
    return false;
}

const NamedSymbol *SymbolIndex::locate(const std::string &file, int line, const std::string &name) {
    enum { SLACK = 12 };
    const NamedSymbol *best = nullptr;
    for (const NamedSymbol &s : symbols(file)) {
        if (s.name == name && s.line >= line && s.line <= line + SLACK && (!best || s.line < best->line)) {
            best = &s;
        }
    }
    return best;
}

const Strings &SymbolIndex::lines(const std::string &file) {
    auto [it, fresh] = lines_.try_emplace(lower(file));
    if (fresh) {
        std::string text;
        read_file(root_ + "/" + file, text);
        it->second = split(text, '\n');
    }
    return it->second;
}

// ---- parameter lists

static Strings tokens_of(const std::string &text) {
    static const std::set<std::string> noise = {"class",    "struct", "enum", "typename",
                                                "register", "UPARAM", "OUT",  "IN"};
    Strings out;
    for (size_t i = 0; i < text.size();) {
        if (isspace((unsigned char)text[i])) {
            i++;
            continue;
        }
        size_t end = i + 1;
        while (word(text[i]) && end < text.size() && word(text[end])) {
            end++;
        }
        std::string token = text.substr(i, end - i);
        i = end;
        if (token == ":" && !out.empty() && out.back() == ":") { // "A::B" is B
            out.pop_back();
            if (!out.empty() && word(out.back()[0])) {
                out.pop_back();
            }
        } else if (!noise.count(token)) {
            out.push_back(token);
        }
    }
    return out;
}

static std::string parameter_type(const std::string &text) {
    static const std::set<std::string> basic = {"const", "volatile", "unsigned", "signed", "long", "short", "int",
                                                "char",  "bool",     "float",    "double", "void", "auto"};
    std::string cut = text;
    int depth = 0;
    for (size_t i = 0; i < text.size(); i++) { // the default value
        depth +=
            (text[i] == '(' || text[i] == '<' || text[i] == '{') - (text[i] == ')' || text[i] == '>' || text[i] == '}');
        if (text[i] == '=' && depth <= 0) {
            cut = text.substr(0, i);
            break;
        }
    }
    Strings tokens = tokens_of(cut);
    size_t types = 0;
    for (const std::string &t : tokens) {
        types += word(t[0]) && t != "const" && t != "volatile";
    }
    if (tokens.size() > 1 && types > 1 && word(tokens.back()[0]) && !basic.count(tokens.back())) {
        tokens.pop_back(); // the name
    }
    std::string out;
    for (const std::string &t : tokens) {
        out += t + " ";
    }
    return out == "void " ? "" : out;
}

static std::string without_comments(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s.compare(i, 2, "//") == 0) {
            i = std::min(s.find('\n', i), s.size() - 1);
        } else if (s.compare(i, 2, "/*") == 0) {
            i = std::min(s.find("*/", i), s.size() - 2) + 1;
        }
        out += s[i];
    }
    return out;
}

std::string SymbolIndex::parameters(const std::string &file, int line, const std::string &name) {
    enum { MAX_LINES = 40 };
    const Strings &source = lines(file);
    std::string text;
    for (int i = line - 1; i >= 0 && i < line + MAX_LINES && i < (int)source.size(); i++) {
        text += source[(size_t)i] + "\n";
    }
    text = without_comments(text);
    size_t at = 0;
    do {
        at = text.find(name, at);
        if (at == std::string::npos) {
            return "?";
        }
        at += name.size();
    } while ((at < text.size() && word(text[at]) && word(name.back())) ||
             (at > name.size() && word(name[0]) && word(text[at - name.size() - 1])));
    at = text.find('(', at);
    if (at == std::string::npos) {
        return "?";
    }
    std::string out, current;
    int depth = 0;
    size_t i = at;
    for (; i < text.size(); i++) {
        char c = text[i];
        depth += (c == '(' || c == '<' || c == '[' || c == '{') -
                 (c == ')' || c == ']' || c == '}' || (c == '>' && text[i - 1] != '-'));
        if (depth == 0 || (depth == 1 && c == ',')) {
            out += parameter_type(current) + "|";
            current.clear();
            if (depth == 0) {
                break;
            }
        } else if (i > at) {
            current += c;
        }
    }
    i = std::min(text.find_first_not_of(" \t\r\n", i + 1), text.size());
    return out + (text.compare(i, 5, "const") == 0 && (i + 5 == text.size() || !word(text[i + 5])) ? "const" : "");
}

// ---- definitions

std::string plain_scope(const std::string &scope) {
    std::string out, bare;
    int depth = 0;
    for (char c : scope) {
        depth += c == '<';
        if (depth == 0) {
            bare += c;
        }
        depth -= c == '>' && depth > 0;
    }
    for (const std::string &part : split(bare, ':')) {
        if (!part.empty() && part[0] != '(' && part != " " && !contains_nocase(part, "anonymous")) {
            out += (out.empty() ? "" : "::") + part;
        }
    }
    return out;
}

// One may lack the outer namespaces: they can come from a macro.
bool same_scope(const std::string &a, const std::string &b) {
    if (a == b) {
        return true;
    }
    const std::string &shorter = a.size() < b.size() ? a : b, &longer = a.size() < b.size() ? b : a;
    return !shorter.empty() && longer.size() > shorter.size() + 2 &&
           longer.compare(longer.size() - shorter.size() - 2, std::string::npos, "::" + shorter) == 0;
}

bool is_indexed(const std::string &file) {
    return !file.empty() && file.find(':') == std::string::npos && !contains_nocase(file, "/Intermediate/");
}

std::vector<Place> SymbolIndex::definitions(const Symbol &symbol, std::string &how) {
    std::string name = last_name(symbol.name), scope = plain_scope(scope_of(symbol.name));
    std::vector<NamedSymbol> exact, loose;
    for (const NamedSymbol &s : functions_[name]) {
        std::string its_scope = plain_scope(s.scope);
        if (same_scope(scope, its_scope)) {
            (scope == its_scope ? exact : loose).push_back(s);
        }
    }
    std::vector<NamedSymbol> &candidates = exact.empty() ? loose : exact;
    std::vector<Place> out;
    how = "none";
    if (candidates.empty()) {
        return out;
    }
    std::string wanted = parameters(symbol.decl.file, symbol.decl.line, name);
    for (const NamedSymbol &s : candidates) {
        if (parameters(s.file, s.line, name) == wanted) {
            out.push_back({s.file, s.line, 0});
        }
    }
    how = out.empty() ? "guess" : out.size() == 1 ? "exact" : "several";
    if (out.empty() && candidates.size() == 1) { // its parameters may be written in another way
        out.push_back({candidates[0].file, candidates[0].line, 0});
    }
    how = out.empty() ? "unclear" : how;
    enum { MAX_PLACES = 8 };
    out.resize(std::min<size_t>(out.size(), MAX_PLACES));
    return out;
}

// ---- command

int calls_link(const Options &options) {
    SymbolIndex index(options.get("root", "K:/UE6_Git"));
    std::string folder = options.get("ref"), out_file = options.get("out");
    if (folder.empty() || out_file.empty() || !options.has("list") || !index.scan_tree()) {
        fprintf(stderr, "usage: oracle calls link --ref <folder> --list <files> --out <file> "
                        "[--root <r>]\n"
                        "  Writes: usr, qualified name, how it was found, file:line of each definition.\n");
        return 2;
    }
    std::map<std::string, Symbol> wanted, known;
    for (const std::string &path : read_lines(options.get("list"))) {
        CallFile r;
        if (!load_calls(folder, path, r)) {
            continue;
        }
        for (Symbol &s : r.symbols) {
            bool function = s.kind == "function" || s.kind == "method" || s.kind == "constructor" ||
                            s.kind == "destructor" || s.kind == "conversion";
            if (!function || s.usr.empty() || s.has('G') || s.has('P') || s.has('M') || !is_indexed(s.decl.file)) {
                continue;
            }
            if (s.def.file.empty()) {
                wanted.emplace(s.usr, std::move(s));
            } else if (s.def.file != s.decl.file && is_indexed(s.def.file)) {
                known.emplace(s.usr, std::move(s));
            }
        }
    }
    std::map<std::string, size_t> ways;
    std::string text, how, wrong;
    for (const auto &[usr, s] : wanted) {
        std::vector<Place> places = index.definitions(s, how);
        ways[known.count(usr) ? "seen elsewhere" : how]++;
        if (known.count(usr)) {
            how = "seen";
            places = {known[usr].def};
        }
        text += usr + "\t" + s.name + "\t" + how + "\t";
        for (size_t i = 0; i < places.size(); i++) {
            text += (i ? ";" : "") + places[i].file + ":" + std::to_string(places[i].line);
        }
        text += "\n";
    }
    size_t right = 0, silent = 0;
    for (const auto &[usr, s] : known) { // here libclang knows the answer
        std::vector<Place> places = index.definitions(s, how);
        bool ok = std::find(places.begin(), places.end(), s.def) != places.end();
        right += ok;
        silent += places.empty();
        if (!ok) {
            wrong += s.name + "\t" + how + "\t" + s.def.file + ":" + std::to_string(s.def.line) + "\t" +
                     (places.empty() ? "" : places[0].file + ":" + std::to_string(places[0].line)) + "\n";
        }
    }
    printf("%zu functions without a definition in their translation unit:\n", wanted.size());
    for (const auto &[way, count] : ways) {
        printf("  %-15s %7zu\n", way.c_str(), count);
    }
    printf("check: of %zu definitions libclang has seen, %zu are found by name and parameters, %zu "
           "not, %zu wrong\n",
           known.size(), right, silent, known.size() - right - silent);
    write_file(out_file + ".check.txt", wrong);
    return write_file(out_file, text) ? 0 : 1;
}

bool load_links(const std::string &file, Links &out) {
    std::string text;
    if (!read_file(file, text)) {
        return false;
    }
    for (const std::string &line : split(text, '\n')) {
        Strings f = split(line, '\t');
        if (f.size() == 4 && !f[3].empty()) {
            for (const std::string &place : split(f[3], ';')) {
                size_t colon = place.rfind(':');
                out[f[0]].push_back({place.substr(0, colon), atoi(place.c_str() + colon + 1), 0});
            }
        }
    }
    return true;
}

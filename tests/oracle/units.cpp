#include "units.h"
#include "commands.h"
#include "yyjson/yyjson.h"
#include <algorithm>
#include <cstdlib>
#include <set>

static std::string source_dir(const std::string &root) {
    return root + "/Engine/Source"; // relative paths in response files start here
}

// ---- response files ----------------------------------------------------------------------------------------------

static Strings tokenize(const std::string &text) {
    Strings out;
    std::string token;
    bool quoted = false, any = false;
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (c == '\\' && i + 1 < text.size() && text[i + 1] == '"') {
            token += text[++i];
        } else if (c == '"') {
            quoted = !quoted;
            any = true;
        } else if (!quoted && (unsigned char)c <= ' ') {
            if (any || !token.empty()) {
                out.push_back(token);
            }
            token.clear();
            any = false;
        } else {
            token += c;
        }
    }
    if (!token.empty()) {
        out.push_back(token);
    }
    return out;
}

static void expand_rsp(const std::string &base, const std::string &path, Strings &out) {
    std::string text;
    read_file(path, text);
    for (std::string &token : tokenize(text)) {
        if (token[0] == '@') {
            expand_rsp(base, join_path(base, token.substr(1)), out);
        } else {
            out.push_back(std::move(token));
        }
    }
}

static void add_include(const std::string &dir, Strings &out) {
    bool toolchain = contains_nocase(dir, "/VC/Tools/MSVC/") || contains_nocase(dir, "/Windows Kits/");
    out.push_back((toolchain ? "/imsvc" : "/I") + dir); // clang's own intrinsics headers must win over MSVC's
    size_t at = lower(dir).find("/tools/msvc/14.");
    if (at != std::string::npos) {
        out.push_back("-fms-compatibility-version=19." + dir.substr(at + 15, dir.find('.', at + 15) - at - 15));
    }
}

Strings clang_arguments(const std::string &root, const std::string &rsp, bool with_pch, const std::string &source) {
    Strings tokens, out;
    std::string base = source_dir(root);
    expand_rsp(base, rsp, tokens);
    bool c = extension(source) == ".c";
    out = {c ? "/TC" : "/TP", "/EHsc", "/GR-", "/X", "/Zc:preprocessor", "-Wno-everything", "-ferror-limit=0"};
    std::string standard = "-std=c++23";
    for (size_t i = 1; i < tokens.size(); i++) {
        std::string t = tokens[i];
        for (const char *option : {"/external:I", "/I", "/FI", "/D"}) {
            if (t == option && i + 1 < tokens.size()) {
                t += tokens[++i];
            }
        }
        if (t.rfind("/external:I", 0) == 0) {
            add_include(join_path(base, t.substr(11)), out);
        } else if (t.rfind("/I", 0) == 0) {
            add_include(join_path(base, t.substr(2)), out);
        } else if (t.rfind("/FI", 0) == 0) {
            if (with_pch || !contains_nocase(base_name(t), "PCH.")) {
                out.push_back("/FI" + join_path(base, t.substr(3)));
            }
        } else if (t.rfind("/D", 0) == 0 || t == "/GR") {
            out.push_back(t);
        } else if (t.rfind("/std:c++20", 0) == 0) {
            standard = "-std=c++20";
        }
    }
    if (!c) {
        out.push_back("/clang:" + standard);
    }
    return out;
}

std::string find_llvm_bin() {
    const char *program_files = getenv("ProgramFiles(x86)");
    Process vswhere;
    std::string text;
    std::string exe = std::string(program_files ? program_files : "C:/Program Files (x86)") +
                      "/Microsoft Visual Studio/Installer/vswhere.exe";
    if (!vswhere.start({exe, "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Llvm.Clang",
                        "-property", "installationPath", "-utf8"},
                       "", 1ull << 30)) {
        return "";
    }
    while (vswhere.read(text, seconds_now() + 30)) {}
    return join_path("", text.substr(0, text.find_first_of("\r\n"))) + "/VC/Tools/Llvm/x64/bin";
}

// ---- scanning the Intermediate folders ---------------------------------------------------------------------------

namespace {
struct Module {
    std::string name, dir;
    std::string source_root;                                   // lower case
    std::vector<std::pair<std::string, std::string>> compiled; // file, rsp
    std::map<std::string, std::string> included;               // lower-case absolute path, rsp
};

// Real names of files: the dependency lists are in lower case.
class TrueCase {
  public:
    std::string resolve(const std::string &root, const std::string &relative_lower) {
        std::string out, dir = root;
        for (const std::string &part : split(relative_lower, '/')) {
            const auto &names = folder(dir);
            auto it = names.find(lower(part));
            if (it == names.end()) {
                return "";
            }
            out += (out.empty() ? "" : "/") + it->second;
            dir = root + "/" + out;
        }
        return out;
    }

  private:
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> cache_;
    const std::unordered_map<std::string, std::string> &folder(const std::string &dir) {
        auto [it, fresh] = cache_.try_emplace(dir);
        if (fresh) {
            for (const DirEntry &e : list_dir(dir)) {
                it->second[lower(e.name)] = e.name;
            }
        }
        return it->second;
    }
};
} // namespace

static void find_build_dirs(const std::string &dir, const std::string &target, int depth, Strings &out) {
    static const std::set<std::string> skipped = {"Content", "Source", "Binaries", "Saved", "DerivedDataCache", ".git"};
    for (const DirEntry &e : list_dir(dir)) {
        if (!e.is_dir || skipped.count(e.name)) {
            continue;
        }
        std::string sub = dir + "/" + e.name;
        if (e.name == "Intermediate") {
            sub += "/Build/Win64/x64/" + target + "/Development";
            if (file_exists(sub)) {
                out.push_back(sub);
            }
        } else if (depth > 0) {
            find_build_dirs(sub, target, depth - 1, out);
        }
    }
}

static Strings project_dirs(const std::string &root) {
    Strings out;
    for (const DirEntry &e : list_dir(root)) {
        if (!e.is_dir || e.name == "Engine") {
            continue;
        }
        for (const DirEntry &f : list_dir(root + "/" + e.name)) {
            if (extension(f.name) == ".uproject") {
                out.push_back(root + "/" + e.name);
            }
        }
    }
    return out;
}

static void add_compiled(Module &m, const std::string &base, const std::string &rsp) {
    std::string text;
    read_file(rsp, text);
    std::string source = join_path(base, tokenize(text.substr(0, text.find('\n'))).at(0));
    if (base_name(source).rfind("Module.", 0) != 0 || !contains_nocase(source, "/Intermediate/")) {
        m.compiled.push_back({source, rsp});
        return;
    }
    read_file(source, text);
    for (const std::string &line : split(text, '\n')) {
        size_t open = line.find('"'), close = line.rfind('"');
        if (line.rfind("#include", 0) == 0 && open < close) {
            m.compiled.push_back({join_path(base, line.substr(open + 1, close - open - 1)), rsp});
        }
    }
}

static void add_included(Module &m, const std::string &dep_json, const std::string &rsp) {
    std::string text;
    if (rsp.empty() || !read_file(dep_json, text)) {
        return;
    }
    yyjson_doc *doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val *list = yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "Data"), "Includes");
    size_t i, n;
    yyjson_val *item;
    yyjson_arr_foreach(list, i, n, item) {
        m.included.emplace(lower(join_path("", yyjson_get_str(item))), rsp);
    }
    yyjson_doc_free(doc);
}

static std::string module_root(const Module &m) {
    static const std::set<std::string> inner = {"private", "public", "classes", "internal"};
    Strings common;
    bool first = true;
    for (const auto &[file, rsp] : m.compiled) {
        if (contains_nocase(file, "/Intermediate/")) {
            continue;
        }
        Strings parts = split(lower(parent_dir(file)), '/');
        parts.erase(std::find_if(parts.begin(), parts.end(), [](auto &p) { return inner.count(p) != 0; }), parts.end());
        size_t same = 0;
        while (same < parts.size() && same < common.size() && parts[same] == common[same]) {
            same++;
        }
        common = first ? parts : Strings(common.begin(), common.begin() + same);
        first = false;
    }
    std::string out;
    for (const std::string &part : common) {
        out += part + "/";
    }
    return out;
}

static Module read_module(const std::string &base, const std::string &dir) {
    Module m;
    m.name = base_name(dir);
    m.dir = dir;
    std::string header_rsp;
    Strings pch_deps;
    for (const DirEntry &e : list_dir(dir)) {
        std::string stem = e.name.substr(0, e.name.size() > 8 ? e.name.size() - 8 : 0); // without .obj.rsp
        bool pch = e.name.rfind("PCH.", 0) == 0 || e.name.rfind("SharedPCH.", 0) == 0;
        if (pch && e.name.size() > 9 && e.name.substr(e.name.size() - 9) == ".dep.json") {
            pch_deps.push_back(dir + "/" + e.name);
        }
        std::string ext = extension(stem);
        if (pch || e.name.substr(stem.size()) != ".obj.rsp" || (ext != ".cpp" && ext != ".c" && ext != ".cc")) {
            continue;
        }
        std::string rsp = dir + "/" + e.name;
        add_compiled(m, base, rsp);
        add_included(m, dir + "/" + stem + ".dep.json", rsp);
        header_rsp = header_rsp.empty() || ext != ".c" ? rsp : header_rsp;
    }
    for (const std::string &dep : pch_deps) {
        add_included(m, dep, header_rsp);
    }
    m.source_root = module_root(m);
    return m;
}

// The module a header belongs to is the one whose sources lie closest to it.
static size_t closeness(const std::string &path, const std::string &source_root) {
    size_t same = 0, score = 0;
    while (same < path.size() && same < source_root.size() && path[same] == source_root[same]) {
        score += path[same++] == '/';
    }
    return score * 2 + (same == source_root.size() && same > 0);
}

static std::vector<SourceUnit> merge_modules(const std::string &root, const std::vector<Module> &modules) {
    struct Best {
        size_t score = 0;
        char role = 0;
        const std::string *rsp = nullptr;
        const Module *module = nullptr;
    };
    std::map<std::string, Best> files;
    for (const Module &m : modules) {
        for (const auto &[file, rsp] : m.compiled) {
            files.emplace(lower(file), Best{~size_t(0), 'c', &rsp, &m});
        }
        for (const auto &[file, rsp] : m.included) {
            size_t score = closeness(file, m.source_root) + 1;
            Best &best = files[file];
            if (score > best.score) {
                best = Best{score, 'h', &rsp, &m};
            }
        }
    }
    TrueCase names;
    std::string prefix = lower(root) + "/";
    std::vector<SourceUnit> out;
    for (const auto &[file, best] : files) {
        if (file.rfind(prefix, 0) != 0 || file.find("/intermediate/") != std::string::npos) {
            continue;
        }
        std::string real = names.resolve(root, file.substr(prefix.size()));
        if (!real.empty()) {
            out.push_back({real, best.role, best.rsp->substr(root.size() + 1), best.module->name});
        }
    }
    return out;
}

int scan_command(const Options &options) {
    std::string root = join_path("", options.get("root")), target = options.get("target", "UnrealEditor");
    std::string out_file = options.get("units");
    if (root.empty() || out_file.empty()) {
        fprintf(stderr, "usage: oracle scan --root <engine root> --units <output file> [--target UnrealEditor]\n");
        return 2;
    }
    Strings build_dirs;
    find_build_dirs(root + "/Engine", target, 0, build_dirs);
    find_build_dirs(root + "/Engine/Plugins", target, 9, build_dirs);
    for (const std::string &project : project_dirs(root)) {
        find_build_dirs(project, target, 9, build_dirs);
    }
    Strings module_dirs;
    for (const std::string &dir : build_dirs) {
        for (const DirEntry &e : list_dir(dir)) {
            if (e.is_dir) {
                module_dirs.push_back(dir + "/" + e.name);
            }
        }
    }
    std::vector<Module> modules(module_dirs.size());
    parallel_for(modules.size(), 16, [&](size_t i) { modules[i] = read_module(source_dir(root), module_dirs[i]); });
    std::vector<SourceUnit> units = merge_modules(root, modules);
    std::string text = "# root\t" + root + "\n";
    size_t compiled = 0;
    for (const SourceUnit &u : units) {
        text += u.path + "\t" + u.role + "\t" + u.rsp + "\t" + u.module + "\n";
        compiled += u.role == 'c';
    }
    printf("%zu modules, %zu compiled files, %zu included files\n", modules.size(), compiled, units.size() - compiled);
    return write_file(out_file, text) ? 0 : 1;
}

bool UnitIndex::load(const std::string &index_file) {
    std::string text;
    if (!read_file(index_file, text)) {
        fprintf(stderr, "cannot read %s, run \"oracle scan\" first\n", index_file.c_str());
        return false;
    }
    for (const std::string &line : split(text, '\n')) {
        Strings f = split(line, '\t');
        if (f[0] == "# root") {
            root = f.at(1);
        } else if (f.size() == 4) {
            by_path_[lower(f[0])] = units.size();
            units.push_back({f[0], f[1][0], f[2], f[3]});
        }
    }
    return true;
}

const SourceUnit *UnitIndex::find(const std::string &path) const {
    std::string key = lower(join_path("", path));
    std::string prefix = lower(root) + "/";
    auto it = by_path_.find(key.rfind(prefix, 0) == 0 ? key.substr(prefix.size()) : key);
    return it == by_path_.end() ? nullptr : &units[it->second];
}

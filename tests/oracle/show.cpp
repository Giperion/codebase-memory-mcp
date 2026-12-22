#include "commands.h"
#include "reference.h"

// Every source line followed by the symbols the reference has for it.
int show_command(const Options &options) {
    std::string folder = options.get("ref"), root = options.get("root"), text;
    if (folder.empty() || root.empty() || options.positional.empty()) {
        fprintf(stderr, "usage: oracle show --ref <folder> --root <engine root> <source files>\n");
        return 2;
    }
    for (const std::string &path : options.positional) {
        Reference r;
        if (!load_reference(folder, path, r) || !read_file(root + "/" + path, text)) {
            fprintf(stderr, "no reference for %s\n", path.c_str());
            return 1;
        }
        printf("=== %s: %s, %d errors\n", path.c_str(), r.variant.c_str(), r.errors);
        std::multimap<int, const RefSymbol *> by_line;
        for (const RefSymbol &s : r.symbols) {
            by_line.emplace(s.line, &s);
        }
        int number = 0;
        for (const std::string &line : split(text, '\n')) {
            number++;
            printf("%5d%c%s\n", number, r.is_inactive(number) ? '#' : '|', line.c_str());
            for (auto [it, end] = by_line.equal_range(number); it != end; ++it) {
                const RefSymbol &s = *it->second;
                printf("     ^^^ %s %s [%s]%s%s%s%s%s\n", s.kind.c_str(), s.name.c_str(), s.scope.c_str(),
                       s.flags & SYM_SPELLED ? "" : " made-up", s.flags & SYM_FORWARD ? " forward" : "",
                       s.flags & SYM_OPTIONAL ? " optional" : "", s.macro.empty() ? "" : " via ", s.macro.c_str());
            }
        }
    }
    return 0;
}

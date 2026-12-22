#include "commands.h"
#include "units.h"
#include <algorithm>
#include <set>

static const char *const USAGE =
    "usage: oracle sample --units <file> --out <folder> [--seed <n>] [--headers <prefix>]... [--pick "
    "<n>:<c|h|*>:<prefix>]...\n"
    "  --headers takes all headers below a folder, --pick n random files: c = compiled files, h = headers.\n"
    "  A prefix may be a list a,b,c; one that starts with * may stand anywhere in the path.\n"
    "  Third-party files are taken only when the prefix contains \"ThirdParty\".\n"
    "  Writes all.list, dev.list and holdout.list (a random third).\n";

static bool matches(const std::string &path, const std::string &prefixes) {
    bool wanted = false;
    for (const std::string &prefix : split(prefixes, ',')) {
        wanted |= prefix[0] == '*' ? contains_nocase(path, prefix.substr(1)) : starts_with_nocase(path, prefix);
    }
    return wanted && (contains_nocase(prefixes, "ThirdParty") || !contains_nocase(path, "/ThirdParty/"));
}

static bool is_source(const SourceUnit &unit, char role) {
    static const std::set<std::string> headers = {".h", ".hpp", ".hh", ".hxx"};
    bool header = unit.role == 'h' && headers.count(extension(unit.path));
    return role == 'h' ? header : role == 'c' ? unit.role == 'c' : header || unit.role == 'c';
}

static void pick(const UnitIndex &index, const std::string &spec, uint64_t seed, std::set<std::string> &chosen) {
    size_t first = spec.find(':'), second = spec.find(':', first + 1);
    size_t wanted = strtoull(spec.c_str(), nullptr, 10);
    std::string prefixes = spec.substr(second + 1);
    std::vector<std::pair<uint64_t, std::string>> candidates;
    for (const SourceUnit &u : index.units) {
        if (is_source(u, spec[first + 1]) && matches(u.path, prefixes) && !chosen.count(u.path)) {
            candidates.push_back({fnv1a(u.path, seed), u.path});
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.resize(std::min(wanted, candidates.size()));
    for (auto &[hash, path] : candidates) {
        chosen.insert(path);
    }
    printf("%6zu files for %s\n", candidates.size(), spec.c_str());
}

int sample_command(const Options &options) {
    UnitIndex index;
    std::string folder = options.get("out");
    if (folder.empty() || !index.load(options.get("units"))) {
        fputs(USAGE, stderr);
        return 2;
    }
    uint64_t seed = fnv1a(options.get("seed", "1"));
    std::set<std::string> chosen;
    for (const std::string &prefix : options.all("headers")) {
        pick(index, "1000000:h:" + prefix, seed, chosen);
    }
    for (const std::string &spec : options.all("pick")) {
        pick(index, spec, seed, chosen);
    }
    std::string all, dev, holdout;
    for (const std::string &path : chosen) {
        all += path + "\n";
        (fnv1a(path, seed + 1) % 3 == 0 ? holdout : dev) += path + "\n";
    }
    printf("%6zu files in all\n", chosen.size());
    return write_file(folder + "/all.list", all) && write_file(folder + "/dev.list", dev) &&
                   write_file(folder + "/holdout.list", holdout)
               ? 0
               : 1;
}

#include "clangd.h"
#include "commands.h"
#include "units.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

static const char *const USAGE =
    "usage: oracle collect --units <file> --ref <folder> [--jobs <n>] [--timeout <seconds>] [--force] [--retry]\n"
    "                      <--list <file> | source files>\n"
    "  Files that have a reference already are skipped; --retry repeats those without a result, --force all.\n";

namespace {
struct Job {
    const UnitIndex &units;
    std::string llvm_bin, work_dir;
    double timeout;
    uint64_t memory_limit;
};
} // namespace

// JSON must be UTF-8. Every byte that is not becomes one '?', so lines and columns stay.
static std::string valid_utf8(std::string s) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t length = c < 0x80                ? 1
                        : c >= 0xc2 && c < 0xe0 ? 2
                        : c >= 0xe0 && c < 0xf0 ? 3
                        : c >= 0xf0 && c < 0xf5 ? 4
                                                : 0;
        bool ok = length != 0 && i + length <= s.size();
        for (size_t k = 1; ok && k < length; k++) {
            ok = ((unsigned char)s[i + k] & 0xc0) == 0x80;
        }
        if (ok && length > 2) {
            unsigned second = (unsigned char)s[i + 1];
            ok = !((c == 0xe0 && second < 0xa0) || (c == 0xed && second > 0x9f) || (c == 0xf0 && second < 0x90) ||
                   (c == 0xf4 && second > 0x8f));
        }
        if (!ok) {
            s[i] = '?';
        }
        i += ok ? length : 1;
    }
    return s;
}

static std::vector<int> friend_lines(const std::string &text) {
    std::vector<int> out;
    int line = 0;
    for (const std::string &s : split(text, '\n')) {
        line++;
        size_t at = s.find("friend");
        if (at != std::string::npos && at + 6 < s.size() && isspace((unsigned char)s[at + 6])) {
            out.push_back(line);
        }
    }
    return out;
}

static bool better(const Reference &a, const Reference &b) {
    if (a.failure.empty() != b.failure.empty()) {
        return a.failure.empty();
    }
    return a.fatal != b.fatal ? a.fatal < b.fatal : a.errors < b.errors;
}

// Without the precompiled header first: it is much faster, and a header that is part of it would be parsed twice.
static Reference examine(const Job &job, Clangd &clangd, const std::string &path) {
    Reference best;
    best.path = path;
    const SourceUnit *unit = job.units.find(path);
    std::string file = job.units.root + "/" + path, text;
    if (!unit || !read_file(file, text)) {
        best.failure = unit ? "cannot be read" : "not compiled by this build";
        return best;
    }
    text = valid_utf8(std::move(text));
    std::string rsp = job.units.root + "/" + unit->rsp, cwd = job.units.root + "/Engine/Source";
    Strings best_arguments;
    for (bool with_pch : {false, true}) {
        Strings arguments = clang_arguments(job.units.root, rsp, with_pch, path);
        if (with_pch && arguments == best_arguments) {
            break;
        }
        Reference r;
        r.path = path;
        r.module = unit->module;
        r.variant = with_pch ? "pch" : "plain";
        clangd.parse(file, text, arguments, cwd, job.timeout, r);
        if (!with_pch || better(r, best)) {
            best = std::move(r);
            best_arguments = std::move(arguments);
        }
        if (best.failure.empty() && best.errors == 0) {
            break;
        }
    }
    best.friends = friend_lines(text);
    if (!collect_macros(job.llvm_bin, job.work_dir, file, best_arguments, cwd, best) && best.failure.empty()) {
        best.failure = "the preprocessor gave no output";
    }
    return best;
}

static bool wanted(const Options &options, const std::string &folder, const std::string &path) {
    Reference old;
    return options.has("force") || !load_reference(folder, path, old) ||
           (options.has("retry") && old.trust() == Trust::UNRELIABLE);
}

int collect_command(const Options &options) {
    UnitIndex units;
    std::string folder = options.get("ref");
    Strings files = options.has("list") ? read_lines(options.get("list")) : options.positional;
    if (folder.empty() || files.empty() || !units.load(options.get("units"))) {
        fputs(USAGE, stderr);
        return 2;
    }
    Strings todo;
    for (const std::string &file : files) {
        const SourceUnit *unit = units.find(file);
        std::string path = unit ? unit->path : file;
        if (wanted(options, folder, path)) {
            todo.push_back(path);
        }
    }
    Job job{units, find_llvm_bin(), absolute_path(folder + "/../clangd_work"),
            atof(options.get("timeout", "240").c_str()), 8ull << 30};
    write_file(job.work_dir + "/readme.txt", "Working folder of clangd, started by \"oracle collect\".\n");
    printf("%zu files, %zu to do\n", files.size(), todo.size());
    std::atomic<size_t> next{0}, done{0};
    std::mutex print;
    double start = seconds_now();
    int jobs = atoi(options.get("jobs", "12").c_str());
    parallel_for((size_t)jobs, jobs, [&](size_t) {
        Clangd clangd(job.llvm_bin, job.work_dir, job.memory_limit);
        for (size_t i; (i = next++) < todo.size();) {
            double begin = seconds_now();
            Reference r = examine(job, clangd, todo[i]);
            if (!write_file(reference_file(folder, todo[i]), r.to_text())) {
                r.failure = "the reference file cannot be written";
            }
            std::lock_guard<std::mutex> guard(print);
            printf("%5zu/%zu %5.1fs %-6s %4d errors %6zu symbols  %s %s\n", ++done, todo.size(), seconds_now() - begin,
                   r.variant.c_str(), r.errors, r.symbols.size(), todo[i].c_str(), r.failure.c_str());
            fflush(stdout);
        }
    });
    printf("finished after %.0f s\n", seconds_now() - start);
    return 0;
}

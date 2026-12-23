#include "../commands.h"
#include "../reference.h"
#include "refs.h"
#include "../units.h"
#include <atomic>
#include <algorithm>
#include <mutex>

static const char *const USAGE = "usage: oracle calls collect --units <file> --ref <folder> [--jobs <n>] "
                                 "[--timeout <seconds>] [--force] <--list <file> | "
                                 "source files>\n"
                                 "  Files that have a reference already are skipped.\n";

static std::string run_parser(const Strings &command, const std::string &cwd, double timeout, double &peak) {
    Process process;
    std::string output;
    if (!process.start(command, cwd, 16ull << 30)) {
        return "the parser does not start";
    }
    double deadline = seconds_now() + timeout;
    while (process.read(output, seconds_now() + 0.2) || seconds_now() < deadline) {
        peak = std::max(peak, (double)process.memory());
        if (output.find("done") != std::string::npos) {
            return "";
        }
        if (!process.alive()) {
            return "the parser crashed";
        }
    }
    return "timeout";
}

int calls_collect(const Options &options) {
    UnitIndex units;
    std::string folder = options.get("ref"), llvm = find_llvm_bin();
    Strings files = options.has("list") ? read_lines(options.get("list")) : options.positional, todo;
    if (folder.empty() || files.empty() || !units.load(options.get("units"))) {
        fputs(USAGE, stderr);
        return 2;
    }
    folder = absolute_path(folder);
    for (const std::string &file : files) {
        const SourceUnit *unit = units.find(file);
        std::string path = unit ? unit->path : file;
        CallFile old;
        if (options.has("force") || !load_calls(folder, path, old)) {
            todo.push_back(path);
        }
    }
    printf("%zu files, %zu to do\n", files.size(), todo.size());
    std::atomic<size_t> done{0};
    std::mutex print;
    double start = seconds_now();
    parallel_for(todo.size(), atoi(options.get("jobs", "12").c_str()), [&](size_t i) {
        double begin = seconds_now(), peak = 0;
        std::string file = reference_file(folder, todo[i]);
        CallFile r;
        std::string failure =
            run_parser({own_program(), "calls", "parse", "--units", absolute_path(options.get("units")), "--llvm", llvm,
                        "--out", file, todo[i]},
                       units.root + "/Engine/Source", atof(options.get("timeout", "300").c_str()), peak);
        if (!failure.empty() || !load_calls(folder, todo[i], r)) {
            r = CallFile();
            r.path = todo[i];
            r.failure = failure.empty() ? "no result" : failure;
            write_file(file, r.to_text());
        }
        std::lock_guard<std::mutex> guard(print);
        printf("%5zu/%zu %5.1fs %5.0f MB %-5s %3d errors %5zu functions %6zu calls %6zu uses  %s %s\n", ++done,
               todo.size(), seconds_now() - begin, peak / 1e6, r.variant.c_str(), r.errors, r.functions.size(),
               r.calls.size(), r.uses.size(), todo[i].c_str(), r.failure.c_str());
        fflush(stdout);
    });
    printf("finished after %.0f s\n", seconds_now() - start);
    return 0;
}

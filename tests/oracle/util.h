// Files, paths, text and child processes for the oracle. All paths are UTF-8 with forward slashes.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

using Strings = std::vector<std::string>;

bool read_file(const std::string &path, std::string &out);
bool write_file(const std::string &path, std::string_view data); // creates the folder
void remove_file(const std::string &path);
bool file_exists(const std::string &path);
Strings read_lines(const std::string &path); // without empty lines and # comments

std::wstring widen(std::string_view s);
std::string narrow(std::wstring_view s);
std::string lower(std::string_view s);
Strings split(std::string_view s, char separator);
bool starts_with_nocase(std::string_view s, std::string_view prefix);
bool contains_nocase(std::string_view s, std::string_view part);
uint64_t fnv1a(std::string_view s, uint64_t seed = 1469598103934665603ull);
void keep_random(Strings &items, size_t count, uint64_t seed); // the same ones each time, in random order

std::string join_path(const std::string &base, std::string path); // resolves "..", keeps absolute paths
std::string absolute_path(const std::string &path);
std::string parent_dir(const std::string &path);
std::string base_name(const std::string &path);
std::string extension(const std::string &path); // lower case, with the dot
std::string own_program();                      // the path of oracle.exe

struct DirEntry {
    std::string name;
    bool is_dir;
};
std::vector<DirEntry> list_dir(const std::string &dir);

void parallel_for(size_t count, int threads, const std::function<void(size_t)> &body);
double seconds_now();

// "--name value" options; a repeated option keeps all its values.
struct Options {
    std::map<std::string, Strings> values;
    Strings positional;
    bool has(const std::string &name) const {
        return values.count(name) != 0;
    }
    std::string get(const std::string &name, const std::string &fallback = "") const;
    std::string root() const; // --root, else the environment variable ORACLE_ROOT; without both the program ends
    const Strings &all(const std::string &name) const;
};

std::string quote_command(const Strings &command, char separator); // also the format of response files

// A child process with piped stdin and stdout. It dies with this object and with this program.
class Process {
  public:
    Process() = default;
    Process(const Process &) = delete;
    Process &operator=(const Process &) = delete;
    ~Process() {
        stop();
    }
    bool start(const Strings &command, const std::string &cwd, uint64_t memory_limit);
    void stop();
    bool running() const {
        return process_ != nullptr;
    }
    bool write(std::string_view data);
    void close_input();
    // Appends what is available; false at the end of the stream or after the deadline.
    bool read(std::string &buffer, double deadline);
    uint64_t memory() const;
    bool alive() const;

  private:
    void *process_ = nullptr, *job_ = nullptr, *in_ = nullptr, *out_ = nullptr;
};

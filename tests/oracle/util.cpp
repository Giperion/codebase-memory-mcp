#include "util.h"
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

std::wstring widen(std::string_view s) {
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), (int)out.size());
    return out;
}

std::string narrow(std::wstring_view s) {
    std::string out(WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), (int)out.size(), nullptr, nullptr);
    return out;
}

// The \\?\ form has no length limit but needs backslashes.
static std::wstring native(const std::string &path) {
    std::wstring w = widen(path);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w.size() > 2 && w[1] == L':' ? L"\\\\?\\" + w : w;
}

bool read_file(const std::string &path, std::string &out) {
    out.clear();
    HANDLE h = CreateFileW(native(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    DWORD got = 0;
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart < 0x7fffffff;
    if (ok) {
        out.resize((size_t)size.QuadPart);
        ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}

static void make_dirs(const std::string &dir) {
    if (dir.empty() || dir.back() == ':' || GetFileAttributesW(native(dir).c_str()) != INVALID_FILE_ATTRIBUTES) {
        return;
    }
    make_dirs(parent_dir(dir));
    CreateDirectoryW(native(dir).c_str(), nullptr);
}

bool write_file(const std::string &path, std::string_view data) {
    make_dirs(parent_dir(path));
    HANDLE h = CreateFileW(native(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD put = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    CloseHandle(h);
    return ok;
}

void remove_file(const std::string &path) {
    DeleteFileW(native(path).c_str());
}

bool file_exists(const std::string &path) {
    return GetFileAttributesW(native(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

Strings read_lines(const std::string &path) {
    std::string text;
    Strings out;
    read_file(path, text);
    for (std::string &line : split(text, '\n')) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (!line.empty() && line[0] != '#') {
            out.push_back(std::move(line));
        }
    }
    return out;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char &c : out) {
        c = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
    }
    return out;
}

Strings split(std::string_view s, char separator) {
    Strings out;
    for (size_t start = 0; start <= s.size();) {
        size_t end = std::min(s.find(separator, start), s.size());
        out.emplace_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

bool starts_with_nocase(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && _strnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}

bool contains_nocase(std::string_view s, std::string_view part) {
    return lower(s).find(lower(part)) != std::string::npos;
}

uint64_t fnv1a(std::string_view s, uint64_t seed) {
    uint64_t h = seed;
    for (unsigned char c : s) {
        h = (h ^ c) * 1099511628211ull;
    }
    h ^= h >> 33; // plain FNV has weak low bits for similar paths
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 33);
}

void keep_random(Strings &items, size_t count, uint64_t seed) {
    std::vector<std::pair<uint64_t, std::string>> order;
    for (std::string &item : items) {
        uint64_t hash = fnv1a(item, seed);
        order.push_back({hash, std::move(item)});
    }
    std::sort(order.begin(), order.end());
    order.resize(std::min(count, order.size()));
    items.clear();
    for (auto &[hash, item] : order) {
        items.push_back(std::move(item));
    }
}

std::string join_path(const std::string &base, std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    bool absolute = path.size() > 1 && path[1] == ':';
    Strings parts;
    for (std::string &part : split(absolute || base.empty() ? path : base + "/" + path, '/')) {
        if (part == ".." && !parts.empty()) {
            parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(std::move(part));
        }
    }
    std::string out;
    for (const std::string &part : parts) {
        out += (out.empty() ? "" : "/") + part;
    }
    return out;
}

std::string absolute_path(const std::string &path) {
    wchar_t out[4096];
    DWORD length = GetFullPathNameW(widen(path).c_str(), 4096, out, nullptr);
    return join_path("", narrow({out, length}));
}

std::string parent_dir(const std::string &path) {
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? "" : path.substr(0, slash);
}

std::string base_name(const std::string &path) {
    return path.substr(path.find_last_of("/\\") + 1);
}

std::string extension(const std::string &path) {
    std::string name = base_name(path);
    size_t dot = name.rfind('.');
    return dot == std::string::npos ? "" : lower(name.substr(dot));
}

std::vector<DirEntry> list_dir(const std::string &dir) {
    std::vector<DirEntry> out;
    WIN32_FIND_DATAW data;
    HANDLE h = FindFirstFileExW((native(dir) + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        return out;
    }
    do {
        std::string name = narrow(data.cFileName);
        if (name != "." && name != "..") {
            out.push_back({name, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
        }
    } while (FindNextFileW(h, &data));
    FindClose(h);
    return out;
}

void parallel_for(size_t count, int threads, const std::function<void(size_t)> &body) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; t++) {
        pool.emplace_back([&] {
            for (size_t i; (i = next++) < count;) {
                body(i);
            }
        });
    }
    for (std::thread &t : pool) {
        t.join();
    }
}

double seconds_now() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return (double)now.QuadPart / (double)frequency.QuadPart;
}

std::string Options::get(const std::string &name, const std::string &fallback) const {
    auto it = values.find(name);
    return it == values.end() ? fallback : it->second.back();
}

std::string Options::root() const {
    const char *set = std::getenv("ORACLE_ROOT");
    std::string folder = get("root", set ? set : "");
    if (folder.empty()) {
        std::fprintf(stderr, "which tree? Give --root <folder> or set ORACLE_ROOT\n");
        std::exit(2);
    }
    return folder;
}

const Strings &Options::all(const std::string &name) const {
    static const Strings none;
    auto it = values.find(name);
    return it == values.end() ? none : it->second;
}

static std::string quote_argument(const std::string &arg) {
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '"') {
            out.append(backslashes + 1, '\\');
        }
        backslashes = c == '\\' ? backslashes + 1 : 0;
        out += c;
    }
    out.append(backslashes, '\\');
    return out + '"';
}

std::string quote_command(const Strings &command, char separator) {
    std::string out;
    for (const std::string &arg : command) {
        out += quote_argument(arg) + separator;
    }
    return out;
}

static HANDLE make_job(uint64_t memory_limit) {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PRIORITY_CLASS | JOB_OBJECT_LIMIT_JOB_MEMORY;
    info.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    info.JobMemoryLimit = memory_limit;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info);
    return job;
}

bool Process::start(const Strings &command, const std::string &cwd, uint64_t memory_limit) {
    // One start at a time: otherwise a child inherits the pipe ends of another one and that one never sees EOF.
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    stop();
    HANDLE child_in, child_out;
    CreatePipe(&child_in, &in_, nullptr, 1 << 20);
    CreatePipe(&out_, &child_out, nullptr, 1 << 20);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, 0);
    SetHandleInformation(child_in, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(child_out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child_in;
    si.hStdOutput = child_out;
    si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    std::wstring line = widen(quote_command(command, ' '));
    bool ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr,
                             cwd.empty() ? nullptr : widen(cwd).c_str(), &si, &pi);
    CloseHandle(child_in);
    CloseHandle(child_out);
    CloseHandle(nul);
    if (!ok) {
        stop();
        return false;
    }
    process_ = pi.hProcess;
    job_ = make_job(memory_limit);
    AssignProcessToJobObject(job_, process_);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return true;
}

void Process::stop() {
    if (job_) {
        TerminateJobObject(job_, 1);
    }
    for (void **h : {&in_, &out_, &process_, &job_}) {
        if (*h) {
            CloseHandle(*h);
        }
        *h = nullptr;
    }
}

bool Process::write(std::string_view data) {
    while (!data.empty()) {
        DWORD put = 0;
        if (!WriteFile(in_, data.data(), (DWORD)std::min<size_t>(data.size(), 1 << 20), &put, nullptr)) {
            return false;
        }
        data.remove_prefix(put);
    }
    return true;
}

void Process::close_input() {
    CloseHandle(in_);
    in_ = nullptr;
}

bool Process::read(std::string &buffer, double deadline) {
    DWORD available = 0;
    while (PeekNamedPipe(out_, nullptr, 0, nullptr, &available, nullptr) && available == 0) {
        if (seconds_now() > deadline) {
            return false;
        }
        Sleep(1);
    }
    if (available == 0) {
        return false;
    }
    size_t used = buffer.size();
    DWORD got = 0;
    buffer.resize(used + available);
    bool ok = ReadFile(out_, buffer.data() + used, available, &got, nullptr);
    buffer.resize(used + got);
    return ok && got > 0;
}

uint64_t Process::memory() const {
    PROCESS_MEMORY_COUNTERS counters{};
    return process_ && GetProcessMemoryInfo(process_, &counters, sizeof counters) ? counters.PagefileUsage : 0;
}

bool Process::alive() const {
    return process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

std::string own_program() {
    wchar_t out[4096];
    return join_path("", narrow({out, GetModuleFileNameW(nullptr, out, 4096)}));
}

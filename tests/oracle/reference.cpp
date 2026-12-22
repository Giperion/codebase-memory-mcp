#include "reference.h"
#include <cstdlib>

static const char *const HEADER = "oracle-reference 1";

Trust Reference::trust() const {
    if (!failure.empty() || fatal > 0 || errors > 10) {
        return Trust::UNRELIABLE;
    }
    return errors == 0 ? Trust::CLEAN : Trust::TOLERABLE;
}

bool Reference::is_inactive(int line) const {
    for (auto [first, last] : inactive) {
        if (line >= first && line <= last) {
            return true;
        }
    }
    return false;
}

static std::string number(long long n) {
    return std::to_string(n);
}

static std::string one_line(std::string s) {
    for (char &c : s) {
        c = (unsigned char)c < ' ' ? ' ' : c;
    }
    return s.substr(0, 200);
}

std::string Reference::to_text() const {
    std::string out = std::string(HEADER) + "\npath\t" + path + "\nmodule\t" + module + "\nvariant\t" + variant +
                      "\nerrors\t" + number(errors) + "\t" + number(fatal) + "\n";
    if (!failure.empty()) {
        out += "failure\t" + one_line(failure) + "\n";
    }
    for (const auto &[line, text] : messages) {
        out += "error\t" + number(line) + "\t" + one_line(text) + "\n";
    }
    for (auto [first, last] : inactive) {
        out += "inactive\t" + number(first) + "\t" + number(last) + "\n";
    }
    for (int line : friends) {
        out += "friend\t" + number(line) + "\n";
    }
    for (const RefSymbol &s : symbols) {
        out += "symbol\t" + s.kind + "\t" + number(s.line) + "\t" + number(s.column) + "\t" + number(s.end_line) +
               "\t" + number(s.flags) + "\t" + s.scope + "\t" + s.name + "\t" + s.macro + "\t" + s.pasted_from + "\n";
    }
    return out;
}

bool Reference::from_text(const std::string &text) {
    *this = Reference{};
    Strings lines = split(text, '\n');
    if (lines[0] != HEADER) {
        return false;
    }
    for (const std::string &line : lines) {
        Strings f = split(line, '\t');
        f.resize(10);
        const std::string &tag = f[0];
        if (tag == "symbol") {
            symbols.push_back({f[1], atoi(f[2].c_str()), atoi(f[3].c_str()), atoi(f[4].c_str()),
                               (unsigned)atoi(f[5].c_str()), f[6], f[7], f[8], f[9]});
        } else if (tag == "inactive") {
            inactive.push_back({atoi(f[1].c_str()), atoi(f[2].c_str())});
        } else if (tag == "friend") {
            friends.push_back(atoi(f[1].c_str()));
        } else if (tag == "error") {
            messages.push_back({atoi(f[1].c_str()), f[2]});
        } else if (tag == "errors") {
            errors = atoi(f[1].c_str());
            fatal = atoi(f[2].c_str());
        } else if (tag == "path") {
            path = f[1];
        } else if (tag == "module") {
            module = f[1];
        } else if (tag == "variant") {
            variant = f[1];
        } else if (tag == "failure") {
            failure = f[1];
        }
    }
    return true;
}

// One flat folder: the full paths would become too long for many programs.
std::string reference_file(const std::string &folder, const std::string &path) {
    char hash[20];
    snprintf(hash, sizeof hash, "%08x", (unsigned)fnv1a(lower(path)));
    return folder + "/" + base_name(path) + "." + hash + ".tsv";
}

bool load_reference(const std::string &folder, const std::string &path, Reference &out) {
    std::string text;
    return read_file(reference_file(folder, path), text) && out.from_text(text);
}

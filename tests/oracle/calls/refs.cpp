#include "refs.h"
#include "../reference.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

static const char *const HEADER = "oracle-calls\t4", *const HEADER_3 = "oracle-calls\t3",
                         *const HEADER_2 = "oracle-calls\t2";

bool CallFile::is_inactive(int line) const {
    for (auto [first, last] : inactive) {
        if (line >= first && line <= last) {
            return true;
        }
    }
    return false;
}

bool CallFile::usable() const {
    enum { MAX_ERRORS = 10 };
    return failure.empty() && fatal == 0 && errors <= MAX_ERRORS;
}

static std::string clean(std::string s) {
    for (char &c : s) {
        c = c == '\t' || c == '\n' || c == '\r' ? ' ' : c;
    }
    return s;
}

static void add_use(std::string &out, char tag, const Use &u) {
    out += tag;
    for (int v : {u.function, u.line, u.column}) {
        out += "\t" + std::to_string(v);
    }
    out += "\t" + u.kind + "\t" + u.flags + "\t" + std::to_string(u.symbol) + "\t" + clean(u.name) + "\t" +
           clean(u.via) + "\n";
}

std::string CallFile::to_text() const {
    std::string out = std::string(HEADER) + "\npath\t" + path + "\nmodule\t" + module + "\nvariant\t" + variant +
                      "\nerrors\t" + std::to_string(errors) + "\t" + std::to_string(fatal) + "\n";
    if (!failure.empty()) {
        out += "failure\t" + clean(failure) + "\n";
    }
    for (auto &[line, text] : messages) {
        out += "message\t" + std::to_string(line) + "\t" + clean(text) + "\n";
    }
    for (auto [first, last] : inactive) {
        out += "inactive\t" + std::to_string(first) + "\t" + std::to_string(last) + "\n";
    }
    for (size_t i = 0; i < symbols.size(); i++) {
        const Symbol &s = symbols[i];
        std::string overrides;
        for (int o : s.overrides) {
            overrides += (overrides.empty() ? "" : ",") + std::to_string(o);
        }
        out += "S\t" + std::to_string(i) + "\t" + s.kind + "\t" + clean(s.name) + "\t" + clean(s.signature) + "\t" +
               s.flags + "\t" + s.decl.file + "\t" + std::to_string(s.decl.line) + "\t" +
               std::to_string(s.decl.column) + "\t" + s.def.file + "\t" + std::to_string(s.def.line) + "\t" +
               std::to_string(s.primary) + "\t" + overrides + "\t" + clean(s.usr) + "\n";
    }
    for (auto [method, base] : hides) {
        out += "H\t" + std::to_string(method) + "\t" + std::to_string(base) + "\n";
    }
    for (size_t i = 0; i < functions.size(); i++) {
        const Function &f = functions[i];
        out += "F\t" + std::to_string(i);
        for (int v : {f.symbol, f.line, f.column, f.first, f.last}) {
            out += "\t" + std::to_string(v);
        }
        out += "\t" + f.flags + "\n";
    }
    for (const Use &u : calls) {
        add_use(out, 'C', u);
    }
    for (const Use &u : uses) {
        add_use(out, 'R', u);
    }
    return out;
}

bool CallFile::from_text(const std::string &text) {
    *this = CallFile();
    bool ok = false;
    for (const std::string &line : split(text, '\n')) {
        Strings f = split(line, '\t');
        auto number = [&](size_t i) { return i < f.size() ? atoi(f[i].c_str()) : 0; };
        if (f[0] == "S" && f.size() == 14) {
            Symbol s;
            s.kind = f[2], s.name = f[3], s.signature = f[4], s.flags = f[5], s.usr = f[13];
            s.decl = {f[6], number(7), number(8)};
            s.def = {f[9], number(10), 0};
            s.primary = number(11);
            for (const std::string &o : split(f[12], ',')) {
                if (!o.empty()) {
                    s.overrides.push_back(atoi(o.c_str()));
                }
            }
            symbols.push_back(std::move(s));
        } else if (f[0] == "H" && f.size() == 3) {
            hides.push_back({number(1), number(2)});
        } else if (f[0] == "F" && f.size() == 8) {
            functions.push_back({number(2), number(3), number(4), number(5), number(6), f[7]});
        } else if ((f[0] == "C" || f[0] == "R") && f.size() == 9) {
            (f[0] == "C" ? calls : uses)
                .push_back({number(1), number(2), number(3), f[4], f[5], number(6), f[7], f[8]});
        } else if (f[0] == "oracle-calls") {
            has_positions = line == HEADER;
            has_namespaces = has_positions || line == HEADER_3;
            ok = has_namespaces || line == HEADER_2;
        } else if (f[0] == "path") {
            path = f.at(1);
        } else if (f[0] == "module") {
            module = f.at(1);
        } else if (f[0] == "variant") {
            variant = f.at(1);
        } else if (f[0] == "errors") {
            errors = number(1), fatal = number(2);
        } else if (f[0] == "failure") {
            failure = f.at(1);
        } else if (f[0] == "message") {
            messages.push_back({number(1), f.at(2)});
        } else if (f[0] == "inactive") {
            inactive.push_back({number(1), number(2)});
        }
    }
    return ok;
}

bool load_calls(const std::string &folder, const std::string &path, CallFile &out) {
    std::string text;
    return read_file(reference_file(folder, path), text) && out.from_text(text);
}

static size_t name_start(const std::string &qualified) {
    size_t limit = qualified.find("operator"), cut = 0;
    while (limit != std::string::npos && limit > 0 && qualified[limit - 1] != ':') {
        limit = qualified.find("operator", limit + 1); // "my_operator"
    }
    for (size_t at;
         (at = qualified.find("::", cut)) != std::string::npos && (limit == std::string::npos || at < limit);) {
        cut = at + 2;
    }
    return cut;
}

std::string last_name(const std::string &qualified) {
    return qualified.substr(name_start(qualified));
}

std::string scope_of(const std::string &qualified) {
    size_t cut = name_start(qualified);
    return cut < 2 ? "" : qualified.substr(0, cut - 2);
}

// Comments, literals and preprocessor lines become blanks; lines and columns stay.
std::string code_only(std::string s) {
    auto blank = [&](size_t from, size_t to) {
        for (size_t i = from; i < to && i < s.size(); i++) {
            s[i] = s[i] == '\n' ? '\n' : ' ';
        }
    };
    bool line_start = true;
    for (size_t i = 0; i < s.size(); i++) {
        size_t end = i;
        if (s.compare(i, 2, "//") == 0) {
            end = s.find('\n', i);
        } else if (s.compare(i, 2, "/*") == 0) {
            end = s.find("*/", i + 2) + 2;
        } else if (s[i] == '"' && i > 0 && s[i - 1] == 'R') {
            size_t open = s.find('(', i);
            end = s.find(")" + s.substr(i + 1, open - i - 1) + "\"", open);
            end += end == std::string::npos ? 0 : open - i + 1;
        } else if (s[i] == '"' || (s[i] == '\'' && !(i > 0 && isdigit((unsigned char)s[i - 1])))) {
            for (end = i + 1; end < s.size() && s[end] != s[i] && s[end] != '\n'; end++) {
                end += s[end] == '\\';
            }
            end++;
        } else if (s[i] == '#' && line_start) {
            for (end = s.find('\n', i); end != std::string::npos && s[end - 1 - (s[end - 1] == '\r')] == '\\';) {
                end = s.find('\n', end + 1);
            }
        }
        if (end != i) {
            end = std::min(end, s.size());
            blank(i, end);
            i = end - 1;
        } else {
            line_start = s[i] == '\n' || (line_start && isspace((unsigned char)s[i]));
        }
    }
    return s;
}

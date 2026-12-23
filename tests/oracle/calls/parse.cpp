// "calls parse": the calls and uses of one file. A process of its own, so a crash of libclang costs one file only.
#include "../commands.h"
#include "../units.h"
#include "walker.h"
#include <windows.h>

// The numbers in clang_c.h are not promised for ever; all that matters is checked at every start.
static bool check_libclang() {
    static const struct {
        int kind;
        const char *name;
    } expected[] = {{CXCursor_CXXMethod, "CXXMethod"},
                    {CXCursor_TypeRef, "TypeRef"},
                    {CXCursor_OverloadedDeclRef, "OverloadedDeclRef"},
                    {CXCursor_CallExpr, "CallExpr"},
                    {CXCursor_LambdaExpr, "LambdaExpr"},
                    {CXCursor_CXXNewExpr, "CXXNewExpr"},
                    {CXCursor_InitListExpr, "InitListExpr"},
                    {CXCursor_CXXParenListInitExpr, "CXXParenListInitExpr"},
                    {CXCursor_CompoundStmt, "CompoundStmt"},
                    {CXCursor_CXXTryStmt, "CXXTryStmt"},
                    {CXCursor_CompoundAssignOperator, "CompoundAssignOperator"},
                    {CXCursor_MacroExpansion, "macro expansion"}};
    bool ok = take(clang_getBinaryOperatorKindSpelling(CXBinaryOperator_Assign)) == "=" &&
              take(clang_getUnaryOperatorKindSpelling(CXUnaryOperator_AddrOf)) == "&";
    for (auto &e : expected) {
        ok = ok && take(clang_getCursorKindSpelling(e.kind)) == e.name;
    }
    if (!ok) {
        fprintf(stderr, "unexpected libclang: %s, '=' is %s\n", take(clang_getClangVersion()).c_str(),
                take(clang_getBinaryOperatorKindSpelling(CXBinaryOperator_Assign)).c_str());
        for (auto &e : expected) {
            fprintf(stderr, "  %d %s %s\n", e.kind, e.name, take(clang_getCursorKindSpelling(e.kind)).c_str());
        }
    }
    return ok;
}

static void add_diagnostics(CXTranslationUnit tu, CallFile &out) {
    enum { MAX_MESSAGES = 20, LEVEL_ERROR = 3, LEVEL_FATAL = 4 };
    for (unsigned i = 0; i < clang_getNumDiagnostics(tu); i++) {
        CXDiagnostic d = clang_getDiagnostic(tu, i);
        int severity = clang_getDiagnosticSeverity(d);
        if (severity >= LEVEL_ERROR) {
            CXFile file;
            unsigned line = 0, column, offset;
            clang_getExpansionLocation(clang_getDiagnosticLocation(d), &file, &line, &column, &offset);
            out.errors++;
            out.fatal += severity == LEVEL_FATAL;
            if (out.messages.size() < MAX_MESSAGES) {
                std::string where = file ? base_name(take(clang_getFileName(file))) + ": " : "";
                out.messages.push_back({(int)line, where + take(clang_getDiagnosticSpelling(d))});
            }
        }
        clang_disposeDiagnostic(d);
    }
}

static CallFile examine(const std::string &llvm_bin, const std::string &root, const SourceUnit &unit, bool with_pch) {
    CallFile out;
    out.path = unit.path;
    out.module = unit.module;
    out.variant = with_pch ? "pch" : "plain";
    Strings arguments = {llvm_bin + "/clang-cl.exe"};
    for (std::string &a : clang_arguments(root, root + "/" + unit.rsp, with_pch, unit.path)) {
        arguments.push_back(std::move(a));
    }
    std::vector<const char *> raw;
    for (const std::string &a : arguments) {
        raw.push_back(a.c_str());
    }
    std::string file = root + "/" + unit.path;
    CXTranslationUnit tu = nullptr;
    int error = clang_parseTranslationUnit2FullArgv(
        clang_createIndex(0, 0), file.c_str(), raw.data(), (int)raw.size(), nullptr, 0,
        CXTranslationUnit_DetailedPreprocessingRecord | CXTranslationUnit_KeepGoing, &tu);
    CXFile main = tu ? clang_getFile(tu, file.c_str()) : nullptr;
    if (error || !main) {
        out.failure = "libclang error " + std::to_string(error);
        return out;
    }
    add_diagnostics(tu, out);
    walk(tu, main, root, out);
    return out; // the process ends soon, so nothing is disposed of
}

int calls_parse(const Options &options) {
    UnitIndex units;
    std::string file = options.positional.empty() ? "" : options.positional[0], out_file = options.get("out");
    std::string llvm = options.get("llvm", find_llvm_bin());
    SetDllDirectoryW(widen(llvm).c_str()); // libclang.dll is loaded at the first call
    if (file.empty() || out_file.empty() || !units.load(options.get("units")) || !check_libclang()) {
        fprintf(stderr, "usage: oracle calls parse --units <file> --out <file> [--llvm <bin folder>] <source file>\n");
        return 2;
    }
    const SourceUnit *unit = units.find(file);
    if (!unit) {
        fprintf(stderr, "not compiled by this build\n");
        return 3;
    }
    CallFile best = examine(llvm, units.root, *unit, false);
    if (best.errors || !best.failure.empty()) {
        CallFile other = examine(llvm, units.root, *unit, true);
        bool better =
            !best.failure.empty() || std::pair(other.fatal, other.errors) < std::pair(best.fatal, best.errors);
        if (other.failure.empty() && better) {
            best = std::move(other);
        }
    }
    if (!write_file(out_file, best.to_text())) {
        return 1;
    }
    puts("done");
    fflush(stdout);
    _exit(0); // without tearing down libclang
}

// The part of libclang's stable C interface that is used here. Visual Studio ships libclang.dll and libclang.lib but no
// headers. Values were checked against libclang 22 with clang_getCursorKindSpelling, see check_libclang() in parse.cpp.
#pragma once

extern "C" {
typedef void *CXIndex;
typedef struct CXTranslationUnitImpl *CXTranslationUnit;
typedef void *CXFile;
typedef void *CXDiagnostic;

typedef struct {
    const void *data;
    unsigned private_flags;
} CXString;
typedef struct {
    const void *ptr_data[2];
    unsigned int_data;
} CXSourceLocation;
typedef struct {
    const void *ptr_data[2];
    unsigned begin_int_data, end_int_data;
} CXSourceRange;
typedef struct {
    unsigned count;
    CXSourceRange *ranges;
} CXSourceRangeList;
typedef struct {
    int kind;
    int xdata;
    const void *data[3];
} CXCursor;
typedef struct {
    int kind;
    void *data[2];
} CXType;

enum {
    CXCursor_UnexposedDecl = 1,
    CXCursor_StructDecl = 2,
    CXCursor_UnionDecl = 3,
    CXCursor_ClassDecl = 4,
    CXCursor_EnumDecl = 5,
    CXCursor_FieldDecl = 6,
    CXCursor_EnumConstantDecl = 7,
    CXCursor_FunctionDecl = 8,
    CXCursor_VarDecl = 9,
    CXCursor_ParmDecl = 10,
    CXCursor_TypedefDecl = 20,
    CXCursor_CXXMethod = 21,
    CXCursor_Namespace = 22,
    CXCursor_LinkageSpec = 23,
    CXCursor_Constructor = 24,
    CXCursor_Destructor = 25,
    CXCursor_ConversionFunction = 26,
    CXCursor_TemplateTypeParameter = 27,
    CXCursor_NonTypeTemplateParameter = 28,
    CXCursor_TemplateTemplateParameter = 29,
    CXCursor_FunctionTemplate = 30,
    CXCursor_ClassTemplate = 31,
    CXCursor_ClassTemplatePartialSpecialization = 32,
    CXCursor_NamespaceAlias = 33,
    CXCursor_UsingDirective = 34,
    CXCursor_UsingDeclaration = 35,
    CXCursor_TypeAliasDecl = 36,
    CXCursor_TypeRef = 43,
    CXCursor_CXXBaseSpecifier = 44,
    CXCursor_TemplateRef = 45,
    CXCursor_NamespaceRef = 46,
    CXCursor_MemberRef = 47,
    CXCursor_LabelRef = 48,
    CXCursor_OverloadedDeclRef = 49,
    CXCursor_VariableRef = 50,
    CXCursor_UnexposedExpr = 100,
    CXCursor_DeclRefExpr = 101,
    CXCursor_MemberRefExpr = 102,
    CXCursor_CallExpr = 103,
    CXCursor_StringLiteral = 109,
    CXCursor_ParenExpr = 111,
    CXCursor_UnaryOperator = 112,
    CXCursor_ArraySubscriptExpr = 113,
    CXCursor_BinaryOperator = 114,
    CXCursor_CompoundAssignOperator = 115,
    CXCursor_ConditionalOperator = 116,
    CXCursor_InitListExpr = 119,
    CXCursor_CXXFunctionalCastExpr = 128,
    CXCursor_CXXNewExpr = 134,
    CXCursor_LambdaExpr = 144,
    CXCursor_CXXParenListInitExpr = 155,
    CXCursor_CompoundStmt = 202,
    CXCursor_ReturnStmt = 214,
    CXCursor_CXXTryStmt = 224,
    CXCursor_CXXForRangeStmt = 225,
    CXCursor_MacroDefinition = 501,
    CXCursor_MacroExpansion = 502,
};
enum { CXLinkage_NoLinkage = 1 };
enum { CXBinaryOperator_Assign = 22 }; // checked with clang_getBinaryOperatorKindSpelling
enum {
    CXUnaryOperator_PostInc = 1,
    CXUnaryOperator_PostDec,
    CXUnaryOperator_PreInc,
    CXUnaryOperator_PreDec,
    CXUnaryOperator_AddrOf,
};
enum CXChildVisitResult { CXChildVisit_Break, CXChildVisit_Continue, CXChildVisit_Recurse };
typedef CXChildVisitResult (*CXCursorVisitor)(CXCursor cursor, CXCursor parent, void *client_data);
enum { CXTranslationUnit_DetailedPreprocessingRecord = 1, CXTranslationUnit_KeepGoing = 0x200 };
struct CXUnsavedFile;

const char *clang_getCString(CXString);
void clang_disposeString(CXString);
CXString clang_getClangVersion();
CXIndex clang_createIndex(int exclude_declarations_from_pch, int display_diagnostics);
int clang_parseTranslationUnit2FullArgv(CXIndex, const char *source, const char *const *args, int count,
                                        CXUnsavedFile *, unsigned unsaved_count, unsigned options, CXTranslationUnit *);
unsigned clang_getNumDiagnostics(CXTranslationUnit);
CXDiagnostic clang_getDiagnostic(CXTranslationUnit, unsigned);
int clang_getDiagnosticSeverity(CXDiagnostic); // 3 error, 4 fatal
CXSourceLocation clang_getDiagnosticLocation(CXDiagnostic);
CXString clang_getDiagnosticSpelling(CXDiagnostic);
void clang_disposeDiagnostic(CXDiagnostic);

CXFile clang_getFile(CXTranslationUnit, const char *);
int clang_File_isEqual(CXFile, CXFile);
CXString clang_getFileName(CXFile);
const char *clang_getFileContents(CXTranslationUnit, CXFile, size_t *);
CXSourceRangeList *clang_getSkippedRanges(CXTranslationUnit, CXFile);
void clang_disposeSourceRangeList(CXSourceRangeList *);

void clang_getExpansionLocation(CXSourceLocation, CXFile *, unsigned *line, unsigned *column, unsigned *offset);
void clang_getFileLocation(CXSourceLocation, CXFile *, unsigned *line, unsigned *column, unsigned *offset);
CXSourceLocation clang_getRangeStart(CXSourceRange);
CXSourceLocation clang_getRangeEnd(CXSourceRange);

CXTranslationUnit clang_Cursor_getTranslationUnit(CXCursor);
CXCursor clang_getTranslationUnitCursor(CXTranslationUnit);
unsigned clang_visitChildren(CXCursor, CXCursorVisitor, void *);
unsigned clang_equalCursors(CXCursor, CXCursor);
int clang_Cursor_isNull(CXCursor);
unsigned clang_isInvalid(int kind);
unsigned clang_isDeclaration(int kind);
unsigned clang_isAttribute(int kind);
CXString clang_getCursorKindSpelling(int kind);
CXSourceLocation clang_getCursorLocation(CXCursor);
CXSourceRange clang_getCursorExtent(CXCursor);
CXCursor clang_getCursorReferenced(CXCursor);
CXCursor clang_getCursorDefinition(CXCursor);
CXCursor clang_getCanonicalCursor(CXCursor);
CXCursor clang_getCursorSemanticParent(CXCursor);
CXCursor clang_getCursorLexicalParent(CXCursor);
CXCursor clang_getSpecializedCursorTemplate(CXCursor);
int clang_getTemplateCursorKind(CXCursor);
unsigned clang_isCursorDefinition(CXCursor);
CXString clang_getCursorSpelling(CXCursor);
CXString clang_getCursorDisplayName(CXCursor);
CXString clang_getCursorUSR(CXCursor);
int clang_getCursorLinkage(CXCursor);
unsigned clang_CXXMethod_isVirtual(CXCursor);
unsigned clang_CXXMethod_isPureVirtual(CXCursor);
unsigned clang_CXXMethod_isStatic(CXCursor);
unsigned clang_CXXMethod_isDefaulted(CXCursor);
unsigned clang_CXXMethod_isDeleted(CXCursor);
int clang_Cursor_isDynamicCall(CXCursor);
int clang_Cursor_getNumArguments(CXCursor);
CXCursor clang_Cursor_getArgument(CXCursor, unsigned);
unsigned clang_Cursor_isMacroBuiltin(CXCursor);
unsigned clang_Cursor_isMacroFunctionLike(CXCursor);
unsigned clang_Cursor_isAnonymous(CXCursor);
unsigned clang_Cursor_isBitField(CXCursor);
unsigned clang_getNumOverloadedDecls(CXCursor);
CXCursor clang_getOverloadedDecl(CXCursor, unsigned);
void clang_getOverriddenCursors(CXCursor, CXCursor **, unsigned *);
void clang_disposeOverriddenCursors(CXCursor *);
int clang_getCursorBinaryOperatorKind(CXCursor);
int clang_getCursorUnaryOperatorKind(CXCursor);
CXString clang_getBinaryOperatorKindSpelling(int);
CXString clang_getUnaryOperatorKindSpelling(int);
CXType clang_getCursorType(CXCursor);
CXType clang_getCanonicalType(CXType);
CXCursor clang_getTypeDeclaration(CXType);
CXString clang_getTypeSpelling(CXType);
CXType clang_getArrayElementType(CXType); // of kind 0 if it is none
long long clang_getArraySize(CXType);     // -1 if it is none, or not known
enum CXVisitorResult { CXVisit_Break, CXVisit_Continue };
typedef CXVisitorResult (*CXFieldVisitor)(CXCursor, void *client_data);
unsigned clang_Type_visitFields(CXType, CXFieldVisitor, void *);
unsigned clang_visitCXXBaseClasses(CXType, CXFieldVisitor, void *);
}

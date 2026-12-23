/* What the C/C++ scanner knows by name: keywords, and macros that declare something. */
#include "lang/cpp_internal.h"
#include "lang/cpp_tokens.h"

#include <string.h>
#include <windows.h>

/* ---- keywords ---- */

enum { KW_MAX_LEN = 16, KW_SLOTS = 512 };

typedef struct {
    char text[KW_MAX_LEN + 1];
    uint8_t kw;
    bool cpp_only; /* an ordinary name in a .c file */
} keyword_t;

static const keyword_t keywords[] = {
    {"void", KW_TYPE, false},
    {"bool", KW_TYPE, false},
    {"_Bool", KW_TYPE, false},
    {"char", KW_TYPE, false},
    {"int", KW_TYPE, false},
    {"short", KW_TYPE, false},
    {"long", KW_TYPE, false},
    {"signed", KW_TYPE, false},
    {"unsigned", KW_TYPE, false},
    {"float", KW_TYPE, false},
    {"double", KW_TYPE, false},
    {"auto", KW_TYPE, false},
    {"wchar_t", KW_TYPE, true},
    {"char8_t", KW_TYPE, true},
    {"char16_t", KW_TYPE, true},
    {"char32_t", KW_TYPE, true},
    {"__int8", KW_TYPE, false},
    {"__int16", KW_TYPE, false},
    {"__int32", KW_TYPE, false},
    {"__int64", KW_TYPE, false},
    {"__int128", KW_TYPE, false},
    {"__m128", KW_TYPE, false},
    {"decltype", KW_TYPE_PAREN, true},
    {"typeof", KW_TYPE_PAREN, false},
    {"__typeof__", KW_TYPE_PAREN, false},
    {"__typeof", KW_TYPE_PAREN, false},
    {"_Atomic", KW_TYPE_PAREN, false},
    {"const", KW_CV, false},
    {"volatile", KW_CV, false},
    {"restrict", KW_CV, false},
    {"__const", KW_CV, false},
    {"__volatile__", KW_CV, false},
    {"__restrict", KW_CV, false},
    {"__restrict__", KW_CV, false},
    {"__unaligned", KW_CV, false},
    {"__ptr64", KW_CV, false},
    {"__ptr32", KW_CV, false},
    {"inline", KW_SPEC, false},
    {"__inline", KW_SPEC, false},
    {"__inline__", KW_SPEC, false},
    {"__forceinline", KW_SPEC, false},
    {"__extension__", KW_SPEC, false},
    {"__cdecl", KW_SPEC, false},
    {"__stdcall", KW_SPEC, false},
    {"__fastcall", KW_SPEC, false},
    {"__vectorcall", KW_SPEC, false},
    {"__thiscall", KW_SPEC, false},
    {"__clrcall", KW_SPEC, false},
    {"_Noreturn", KW_SPEC, false},
    {"_Thread_local", KW_SPEC, false},
    {"__thread", KW_SPEC, false},
    {"thread_local", KW_SPEC, true},
    {"register", KW_SPEC, false},
    {"constexpr", KW_SPEC, true},
    {"consteval", KW_SPEC, true},
    {"constinit", KW_SPEC, true},
    {"mutable", KW_SPEC, true},
    {"typename", KW_SPEC, true},
    {"alignas", KW_ATTR_PAREN, true},
    {"_Alignas", KW_ATTR_PAREN, false},
    {"__declspec", KW_ATTR_PAREN, false},
    {"_declspec", KW_ATTR_PAREN, false},
    {"__attribute__", KW_ATTR_PAREN, false},
    {"__attribute", KW_ATTR_PAREN, false},
    {"__pragma", KW_ATTR_PAREN, false},
    {"_Pragma", KW_ATTR_PAREN, false},
    {"__asm__", KW_ATTR_PAREN, false},
    {"noexcept", KW_ATTR_PAREN, true},
    {"throw", KW_ATTR_PAREN, true},
    {"static", KW_STATIC, false},
    {"extern", KW_EXTERN, false},
    {"virtual", KW_VIRTUAL, true},
    {"friend", KW_FRIEND, true},
    {"explicit", KW_EXPLICIT, true},
    {"typedef", KW_TYPEDEF, false},
    {"using", KW_USING, true},
    {"namespace", KW_NAMESPACE, true},
    {"template", KW_TEMPLATE, true},
    {"class", KW_CLASS, true},
    {"struct", KW_STRUCT, false},
    {"union", KW_UNION, false},
    {"__interface", KW_INTERFACE, true},
    {"enum", KW_ENUM, false},
    {"operator", KW_OPERATOR, true},
    {"public", KW_ACCESS, true},
    {"private", KW_ACCESS, true},
    {"protected", KW_ACCESS, true},
    {"override", KW_TRAIL, true},
    {"final", KW_TRAIL, true},
    {"requires", KW_REQUIRES, true},
    {"concept", KW_CONCEPT, true},
    {"export", KW_EXPORT, true},
    {"default", KW_DEFAULT, false},
    {"delete", KW_DEFAULT, true},
    {"try", KW_TRY, true},
    {"this", KW_VALUE, true},
    {"nullptr", KW_VALUE, true},
    {"true", KW_VALUE, true},
    {"false", KW_VALUE, true},
    {"sizeof", KW_VALUE, false},
    {"new", KW_VALUE, true},
    {"static_cast", KW_VALUE, true},
    {"const_cast", KW_VALUE, true},
    {"dynamic_cast", KW_VALUE, true},
    {"reinterpret_cast", KW_VALUE, true},
    {"alignof", KW_VALUE, true},
    {"static_assert", KW_STMT, false},
    {"_Static_assert", KW_STMT, false},
    {"asm", KW_STMT, false},
    {"__asm", KW_STMT, false},
    {"return", KW_STMT, false},
    {"if", KW_STMT, false},
    {"else", KW_STMT, false},
    {"for", KW_STMT, false},
    {"while", KW_STMT, false},
    {"do", KW_STMT, false},
    {"switch", KW_STMT, false},
    {"case", KW_STMT, false},
    {"goto", KW_STMT, false},
    {"break", KW_STMT, false},
    {"continue", KW_STMT, false},
    {"catch", KW_STMT, true},
    {"co_return", KW_STMT, true},
    {"co_await", KW_STMT, true},
    {"co_yield", KW_STMT, true},
};

static uint8_t keyword_slots[KW_SLOTS]; /* index + 1 into keywords[], linear probing */

static uint32_t keyword_hash(const char *text, uint32_t len) {
    uint32_t h = len * 0x9E3779B1u;
    h ^= ((uint32_t)(uint8_t)text[0] << 16) | ((uint32_t)(uint8_t)text[1] << 8) | (uint8_t)text[len - 1];
    h ^= (uint32_t)(uint8_t)text[len / 2] << 24;
    return (h * 0x85EBCA6Bu) >> 23;
}

cpp_kw_t cpp_keyword(const char *text, uint32_t len, bool plain_c) {
    if (len < 2 || len > KW_MAX_LEN) {
        return KW_NONE;
    }
    for (uint32_t i = keyword_hash(text, len);; i = (i + 1) % KW_SLOTS) {
        if (!keyword_slots[i]) {
            return KW_NONE;
        }
        const keyword_t *k = &keywords[keyword_slots[i] - 1];
        if (k->text[len] == 0 && memcmp(k->text, text, len) == 0) {
            return plain_c && k->cpp_only ? KW_NONE : (cpp_kw_t)k->kw;
        }
    }
}

/* ---- macros ---- */

#define REFLECTED CBM_SYMF_REFLECTED
#define DEPRECATED CBM_SYMF_DEPRECATED
#define DEFINED CBM_SYMF_DEFINITION
#define ATTR(pattern, flags) {pattern, NULL, MA_ATTR, 0, 0, ARG_NONE, flags}
#define NAME(pattern, kind, arg, flags) {pattern, NULL, MA_NAME, CBM_SYM_##kind, arg, ARG_NONE, flags}
#define MADE(pattern, kind, format, arg, flags) {pattern, format, MA_NAME, CBM_SYM_##kind, arg, ARG_NONE, flags}
#define SCOPED(pattern, kind, qual, arg, flags) {pattern, NULL, MA_NAME, CBM_SYM_##kind, arg, qual, flags}
#define PAIRS(pattern, kind, first, flags) {pattern, NULL, MA_NAME, CBM_SYM_##kind, ARG_PAIRS, first, flags}
#define BLOCK(pattern, action, kind, arg) {pattern, NULL, MA_##action, CBM_SYM_##kind, arg, ARG_NONE, DEFINED}

static const cpp_macro_t macros[] = {
    /* --- Unreal: annotations --- */
    ATTR("UCLASS", REFLECTED),
    ATTR("USTRUCT", REFLECTED),
    ATTR("UENUM", REFLECTED),
    ATTR("UINTERFACE", REFLECTED),
    ATTR("UPROPERTY", REFLECTED),
    ATTR("UFUNCTION", REFLECTED),
    ATTR("UDELEGATE", REFLECTED),
    ATTR("UPARTIAL", REFLECTED),
    ATTR("RIGVM_METHOD", REFLECTED),
    ATTR("UMETA", 0),
    ATTR("UPARAM", 0),
    ATTR("UE_DEPRECATED", DEPRECATED),
    ATTR("UE_DEPRECATED_*", DEPRECATED),
    ATTR("UE_STRING_DEPRECATED", DEPRECATED),
    ATTR("DEPRECATED", DEPRECATED),
    ATTR("DEPRECATED_FORGAME", DEPRECATED),
    ATTR("UE_EXPERIMENTAL", 0),
    ATTR("GENERATED_*BODY", 0),
    ATTR("GENERATED_*BODY_LEGACY", 0),
    ATTR("UE_NODISCARD*", 0),
    ATTR("UE_LIFETIMEBOUND*", 0),
    ATTR("UE_REQUIRES", 0),

    BLOCK("PURE_VIRTUAL", TERMINATES, METHOD, 0),
    BLOCK("PURE_VIRTUAL_*", TERMINATES, METHOD, 0),

    /* --- Unreal: delegates --- */
    NAME("DECLARE_DERIVED_EVENT", DELEGATE, 2, DEFINED),
    NAME("DECLARE_EVENT", DELEGATE, 1, DEFINED),
    NAME("DECLARE_EVENT_*Param*", DELEGATE, 1, DEFINED),
    NAME("DECLARE_*DELEGATE_RetVal*", DELEGATE, 1, DEFINED),
    NAME("DECLARE_*DELEGATE", DELEGATE, 0, DEFINED),
    NAME("DECLARE_*DELEGATE_*Param*", DELEGATE, 0, DEFINED),
    NAME("DEFINE_ONLINE_*DELEGATE*", DELEGATE, 0, DEFINED),

    /* --- Unreal: log, statistics, tracing, tags --- */
    NAME("DECLARE_LOG_CATEGORY_EXTERN*", VARIABLE, 0, 0),
    NAME("DECLARE_LOG_CATEGORY_CLASS", VARIABLE, 0, 0),
    SCOPED("DEFINE_LOG_CATEGORY_CLASS", VARIABLE, 0, 1, DEFINED),
    NAME("DEFINE_LOG_CATEGORY*", VARIABLE, 0, DEFINED),
    NAME("DECLARE_STATS_GROUP*", VARIABLE, 1, DEFINED),
    NAME("DECLARE_GPU_*STAT*_EXTERN", VARIABLE, 0, 0),
    NAME("DECLARE_GPU_*STAT*", VARIABLE, 0, DEFINED),
    NAME("DEFINE_GPU_*STAT*", VARIABLE, 0, DEFINED),
    NAME("DECLARE_*_STAT*_EXTERN", VARIABLE, 1, 0),
    NAME("DECLARE_*_STAT", VARIABLE, 1, DEFINED),
    NAME("DECLARE_*_STAT_*", VARIABLE, 1, DEFINED),
    NAME("DEFINE_STAT", VARIABLE, 0, DEFINED),
    NAME("CSV_DECLARE_CATEGORY_MODULE_EXTERN", VARIABLE, 1, 0),
    NAME("CSV_DECLARE_CATEGORY_EXTERN", VARIABLE, 0, 0),
    NAME("CSV_DEFINE_CATEGORY_MODULE", VARIABLE, 1, DEFINED),
    NAME("CSV_DEFINE_CATEGORY", VARIABLE, 0, DEFINED),
    NAME("CSV_DECLARE_STAT_EXTERN", VARIABLE, 1, 0),
    NAME("CSV_DEFINE_STAT_GLOBAL", VARIABLE, 0, DEFINED),
    NAME("CSV_DEFINE_STAT", VARIABLE, 1, DEFINED),
    NAME("LLM_DECLARE_*TAG*", VARIABLE, 0, 0),
    NAME("LLM_DEFINE_*TAG*", VARIABLE, 0, DEFINED),
    NAME("TRACE_DECLARE_COUNTER", VARIABLE, 1, DEFINED),
    NAME("TRACE_DECLARE_*_COUNTER_EXTERN", VARIABLE, 0, 0),
    NAME("TRACE_DECLARE_*_COUNTER", VARIABLE, 0, DEFINED),
    NAME("UE_TRACE_*CHANNEL*_EXTERN", VARIABLE, 0, 0),
    NAME("UE_TRACE_*CHANNEL", VARIABLE, 0, DEFINED),
    NAME("UE_TRACE_*CHANNEL_*", VARIABLE, 0, DEFINED),
    NAME("UE_DECLARE_GAMEPLAY_TAG_EXTERN", VARIABLE, 0, 0),
    NAME("UE_DEFINE_GAMEPLAY_TAG*", VARIABLE, 0, DEFINED),
    NAME("METASOUND_PARAM*", VARIABLE, 0, DEFINED),
    NAME("DEFINE_*METASOUND_PARAM*", VARIABLE, 0, DEFINED),
    NAME("DECLARE_METASOUND_PARAM", VARIABLE, 1, 0),
    NAME("DECLARE_METASOUND_PARAM*", VARIABLE, 0, 0),
    NAME("DECLARE_METASOUND_ENUM", ALIAS, 3, DEFINED),
    NAME("DECLARE_METASOUND_ENUM", ALIAS, 4, DEFINED),
    NAME("DECLARE_METASOUND_ENUM", ALIAS, 5, DEFINED),
    NAME("DECLARE_METASOUND_ENUM", ALIAS, 6, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_TYPES", ALIAS, 2, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_TYPES", ALIAS, 3, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_TYPES", ALIAS, 4, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_ALIAS_TYPES", ALIAS, 1, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_ALIAS_TYPES", ALIAS, 2, DEFINED),
    NAME("DECLARE_METASOUND_DATA_REFERENCE_ALIAS_TYPES", ALIAS, 3, DEFINED),
    SCOPED("UE_DECLARE_ERROR", VARIABLE, 1, 3, DEFINED),
    NAME("UE_DECLARE_ERROR", FIELD, ARG_TUPLES, DEFINED),
    {"UE_DECLARE_ERROR_CONTEXT", "F$2", MA_NAME, CBM_SYM_STRUCT, 2, 1, DEFINED},
    NAME("UE_DECLARE_ERROR_CONTEXT", FIELD, ARG_TUPLES, DEFINED),
    SCOPED("UE_DEFINE_ERROR", VARIABLE, 0, 1, DEFINED),
    NAME("UE_CHAOS_DECLARE_*PROPERTYCOLLECTION_NAME", VARIABLE, 0, DEFINED),
    NAME("UE_VERSE_FIELD*", FIELD, 1, DEFINED),
    BLOCK("UE_DECLARE_CAMERA_DEBUG_BLOCK_START", OPEN, CLASS, 1),
    NAME("UE_DECLARE_CAMERA_DEBUG_BLOCK_FIELD", FIELD, 1, DEFINED),
    BLOCK("UE_DECLARE_CAMERA_DEBUG_BLOCK_END", CLOSE, CLASS, 0),
    NAME("DECLARE_RENDER_COMMAND_PIPE", VARIABLE, 0, 0),
    NAME("DEFINE_RENDER_COMMAND_PIPE", VARIABLE, 0, DEFINED),
    BLOCK("UE_TRACE_*EVENT_BEGIN*", OPEN, STRUCT, 1),
    NAME("UE_TRACE_*EVENT_FIELD", FIELD, 1, DEFINED),
    NAME("UE_TRACE_*EVENT_REFERENCE_FIELD", FIELD, 2, DEFINED),
    BLOCK("UE_TRACE_*EVENT_END", CLOSE, STRUCT, 0),

    /* --- Unreal: shader parameters, memory layouts, serialisation --- */
    BLOCK("BEGIN_*SHADER_PARAMETER_STRUCT*", OPEN, STRUCT, 0),
    BLOCK("BEGIN_UNIFORM_BUFFER_STRUCT*", OPEN, STRUCT, 0),
    BLOCK("BEGIN_SHADER_PARAMETERS*", OPEN, STRUCT, 0),
    BLOCK("END_*SHADER_PARAMETER_STRUCT*", CLOSE, STRUCT, 0),
    BLOCK("END_UNIFORM_BUFFER_STRUCT*", CLOSE, STRUCT, 0),
    BLOCK("END_SHADER_PARAMETERS*", CLOSE, STRUCT, 0),
    NAME("SHADER_PARAMETER*", FIELD, 1, DEFINED),
    NAME("RDG_BUFFER_ACCESS*", FIELD, 0, DEFINED),
    NAME("RDG_TEXTURE_ACCESS*", FIELD, 0, DEFINED),
    NAME("DECLARE_SCENE_UB_STRUCT", VARIABLE, 1, 0),
    NAME("IMPLEMENT_SCENE_UB_STRUCT*", VARIABLE, 1, DEFINED),
    NAME("LAYOUT_*FIELD*", FIELD, 1, DEFINED),
    NAME("LAYOUT_ARRAY*", FIELD, 1, DEFINED),
    NAME("UE_NET_DECLARE_SERIALIZER", STRUCT, 0, DEFINED),
    NAME("SQLITE_PREPARED_STATEMENT*", CLASS, 0, DEFINED),
    NAME("DECLARE_TOOL_ACTION_COMMANDS", CLASS, 0, DEFINED),
    NAME("DECLARE_*TYPEBITSET_EXPORTED*", ALIAS, 1, DEFINED),
    NAME("DECLARE_*TYPEBITSET*", ALIAS, 0, DEFINED),
    NAME("DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND_WITH_RETRIES*", CLASS, 1, DEFINED | CBM_SYMF_EXPORTED),
    PAIRS("DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND_WITH_RETRIES*", FIELD, 5, DEFINED),
    NAME("DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND*", CLASS, 1, DEFINED | CBM_SYMF_EXPORTED),
    PAIRS("DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND*", FIELD, 3, DEFINED),
    NAME("DEFINE_*LATENT_AUTOMATION_COMMAND*", CLASS, 0, DEFINED),
    PAIRS("DEFINE_*LATENT_AUTOMATION_COMMAND*", FIELD, 2, DEFINED),
    MADE("UE_DECLARE_LWC_TYPE", ALIAS, "F$0!2", 0, DEFINED),
    MADE("UE_DECLARE_LWC_TYPE", ALIAS, "F$0$1f", 0, DEFINED),
    MADE("UE_DECLARE_LWC_TYPE", ALIAS, "F$0$1d", 0, DEFINED),
    MADE("UE_DECLARE_LWC_TYPE", ALIAS, "$2", 2, DEFINED),
    NAME("DEFINE_*_WRAPPER_STRUCT", STRUCT, 0, DEFINED),
    NAME("DEFINE_TEXT_EXPRESSION_OPERATOR_NODE", STRUCT, 0, DEFINED),
    MADE("REGISTER_NAME", ENUM_MEMBER, "NAME_$1", 1, DEFINED),

    BLOCK("FRHICOMMAND_MACRO*", CLASS_BRACE, STRUCT, 0),

    /* --- Unreal: lists that a class or an enumeration includes, and macros that make single members --- */
    NAME("FORTNITE_*_VERSION", ENUM_MEMBER, 0, DEFINED),
    NAME("UE5_*_VERSION", ENUM_MEMBER, 0, DEFINED),
    NAME("REGISTER_UNICODE_BLOCK_RANGE", ENUM_MEMBER, 2, DEFINED),
    NAME("HTTP_RESPONSE_CODE", ENUM_MEMBER, 0, DEFINED),
    MADE("SHADER_COMPILER_FLAGS_ENTRY*", ENUM_MEMBER, "CFLAG_$0", 0, DEFINED),
    NAME("PRESHADER2_*OP*", ENUM_MEMBER, 0, DEFINED),
    NAME("DECL_TILE*", ENUM_MEMBER, 0, DEFINED),
    NAME("CHAOS_PROPERTY", ENUM_MEMBER, 0, DEFINED),
    NAME("CHAOS_INNER_JOINT_PROPERTY", FIELD, 1, DEFINED),
    NAME("SHOWFLAG_ALWAYS_ACCESSIBLE", FIELD, 0, DEFINED),
    NAME("SHOWFLAG_FIXED_IN_SHIPPING", FIELD, 1, DEFINED),
    NAME("UE_DEFINE_INPUT_KEY", VARIABLE, 0, DEFINED),
    MADE("FASTVRAM_CVAR", VARIABLE, "CVarFastVRam_$0", 0, DEFINED),
    NAME("NETSIM_DEVCVAR*", VARIABLE, 0, DEFINED),
    MADE("PV_DEFINE_*ATTRIBUTE", ALIAS, "F$0Attribute", 0, DEFINED),
    MADE("DEFINE_CONTROL_CHANNEL_MESSAGE*", ENUM_MEMBER, "NMT_$0", 0, DEFINED),
    MADE("DECLARE_EVENT_PROCESSING_FUNC", METHOD, "Process$0", 0, 0),
    MADE("PROPERTY_BINDING_IMPLEMENTATION", METHOD, "K2_Gate_$1", 1, DEFINED),
    MADE("GAME_SAFE_BINDING_IMPLEMENTATION", METHOD, "K2_Gate_$1", 1, DEFINED),
    MADE("DECLARE_GEOMETRYFLOW_DATA_TYPE_IDENTIFIER", FIELD, "DataTypeIdentifier", 0, DEFINED | CBM_SYMF_STATIC),
    NAME("PRIMITIVE_UNIFORM_BUILDER_*METHOD", METHOD, 1, DEFINED),
    NAME("STEAM_CALLBACK", METHOD, 1, 0),
    NAME("STEAM_CALLBACK_MANUAL", METHOD, 1, 0),
    NAME("UE_DECLARE_MASS_SUBSYSTEM_WRAPPER", STRUCT, 1, DEFINED),
    NAME("DEFINE_EXPRESSION_OPERATOR_NODE", STRUCT, 1, DEFINED),
    NAME("DEFINE_EDIT_CONDITION_NODE", STRUCT, 0, DEFINED),
    MADE("ColorConstant", FUNCTION, "$03f", 0, DEFINED),
    MADE("ColorConstant", FUNCTION, "$03b", 0, DEFINED),

    /* --- Unreal: Slate --- */
    {"SLATE_BEGIN_ARGS", "FArguments", MA_OPEN_ARGS, CBM_SYM_STRUCT, 0, ARG_NONE, DEFINED},
    {"SLATE_USER_ARGS", "FArguments", MA_OPEN_ARGS, CBM_SYM_STRUCT, 0, ARG_NONE, DEFINED},
    {"SLATE_SLOT_BEGIN_ARGS*", "FSlotArguments", MA_OPEN_ARGS, CBM_SYM_STRUCT, 0, ARG_NONE, DEFINED},
    BLOCK("SLATE_END_ARGS", CLOSE, STRUCT, 0),
    BLOCK("SLATE_SLOT_END_ARGS", CLOSE, STRUCT, 0),
    NAME("SLATE_ARGUMENT*", FIELD, 1, DEFINED),
    NAME("SLATE_ATTRIBUTE*", FIELD, 1, DEFINED),
    NAME("SLATE_EVENT_DEPRECATED", FIELD, 3, DEFINED | DEPRECATED),
    NAME("SLATE_EVENT*", FIELD, 1, DEFINED),
    NAME("SLATE_STYLE_ARGUMENT*", FIELD, 1, DEFINED),
    NAME("SLATE_SLOT_ARGUMENT*", FIELD, 1, DEFINED),
    NAME("SLATE_ITEMS_SOURCE_ARGUMENT", FIELD, 1, DEFINED),
    NAME("SLATE_NAMED_SLOT", FIELD, 1, DEFINED),
    NAME("SLATE_DEFAULT_SLOT", FIELD, 1, DEFINED),
    NAME("SLATE_PRIVATE_*_FUNCTION", METHOD, 1, DEFINED),
    NAME("SLATE_PRIVATE_*_VARIABLE", FIELD, 1, DEFINED),

    /* --- Unreal: functions, modules --- */
    NAME("DECLARE_FUNCTION", METHOD, 0, CBM_SYMF_STATIC),
    NAME("DEFINE_FUNCTION", METHOD, 0, DEFINED | CBM_SYMF_STATIC),
    MADE("INT32_MAIN_*", FUNCTION, "main", 0, DEFINED),
    NAME("IMPLEMENT_*MODULE", NAMESPACE, 1, DEFINED),
    NAME("IMPLEMENT_APPLICATION", NAMESPACE, 0, DEFINED),
    NAME("IMPLEMENT_TARGETED_APPLICATION", NAMESPACE, 0, DEFINED),

    /* --- tests --- */
    BLOCK("*BEGIN_DEFINE_*SPEC*", OPEN, TEST, 0),
    BLOCK("*END_DEFINE_*SPEC*", CLOSE, TEST, 0),
    NAME("DEFINE_SPEC*", TEST, 0, DEFINED),
    BLOCK("*TEST_CLASS*", CLASS_BRACE, TEST, 0),
    NAME("TEST_METHOD*", TEST, 0, DEFINED),
    SCOPED("IMPLEMENT_*TEST_WITH_FIXTURE", TEST, 0, ARG_STRING, DEFINED), /* the body is a method of the fixture */
    SCOPED("*TEST_CASE_METHOD*", TEST, 0, ARG_STRING, DEFINED),
    SCOPED("*TEST_CASE_FIXTURE*", TEST, 0, ARG_STRING, DEFINED),
    NAME("IMPLEMENT_*TEST*", TEST, 0, DEFINED),
    NAME("IMPLEMENT_*TEST*", TEST, ARG_STRING, DEFINED),
    NAME("TEST_CASE_NAMED", TEST, 0, DEFINED),
    NAME("TEST_CASE_NAMED", TEST, ARG_STRING, DEFINED),
    NAME("*TEST_CASE*", TEST, ARG_STRING, DEFINED),
    NAME("SCENARIO*", TEST, ARG_STRING, DEFINED),
    NAME("TEST_XML*", TEST, 0, DEFINED),
    NAME("MOCK_METHOD", METHOD, 1, 0),
    NAME("MOCK_*METHOD*", METHOD, 0, 0),
    SCOPED("TEST", TEST, 0, 1, DEFINED),
    SCOPED("TEST_F", TEST, 0, 1, DEFINED),
    SCOPED("TEST_P", TEST, 0, 1, DEFINED),
    SCOPED("TYPED_TEST*", TEST, 0, 1, DEFINED),
    SCOPED("GTEST_TEST", TEST, 0, 1, DEFINED),
    SCOPED("UE_NET_TEST*", TEST, 0, 1, DEFINED),
    {"*_TEST", NULL, MA_BODY, CBM_SYM_TEST, 1, 0, DEFINED},
    {"*_TEST_F", NULL, MA_BODY, CBM_SYM_TEST, 1, 0, DEFINED},
    {"*_TEST_P", NULL, MA_BODY, CBM_SYM_TEST, 1, 0, DEFINED},
    {"*_TEST_WITH_*", NULL, MA_BODY, CBM_SYM_TEST, 1, 0, DEFINED},
    {"*_TEST_IF", NULL, MA_BODY, CBM_SYM_TEST, 1, 0, DEFINED},

    /* --- Windows, COM, Apple --- */
    BLOCK("DECLARE_INTERFACE*", CLASS_BRACE, INTERFACE, 0),
    ATTR("_Field_*", 0), /* annotations of the Windows headers */
    ATTR("_Struct_size_*", 0),
    ATTR("_In_*", 0),
    ATTR("_Out_*", 0),
    ATTR("_Inout_*", 0),
    ATTR("_Ret_*", 0),
    ATTR("_Pre_*", 0),
    ATTR("_Post_*", 0),
    ATTR("_Success_", 0),
    ATTR("_When_", 0),
    ATTR("_At_", 0),
    ATTR("_Acquires_*", 0),
    ATTR("_Releases_*", 0),
    ATTR("_Requires_*", 0),
    ATTR("_Guarded_by_", 0),
    ATTR("_IRQL_*", 0),
    NAME("TRACELOGGING_DECLARE_PROVIDER", VARIABLE, 0, 0),
    NAME("TRACELOGGING_DEFINE_PROVIDER*", VARIABLE, 0, DEFINED),
    NAME("*_DECLARE_HANDLE", ALIAS, 0, DEFINED),
    NAME("DECLARE_HANDLE", ALIAS, 0, DEFINED),
    NAME("DEFINE_GUID", VARIABLE, 0, DEFINED),
    NAME("DEFINE_PROPERTYKEY", VARIABLE, 0, DEFINED),
    BLOCK("NS_ENUM", ENUM_BRACE, ENUM, 1),
    BLOCK("NS_OPTIONS", ENUM_BRACE, ENUM, 1),
    BLOCK("CF_ENUM", ENUM_BRACE, ENUM, 1),
    BLOCK("_*_ENUM", ENUM_BRACE, ENUM, 1),
    BLOCK("_*_OPTIONS", ENUM_BRACE, ENUM, 1),

    /* --- third-party libraries inside the engine --- */
    NAME("VK_DEFINE_*HANDLE", ALIAS, 0, DEFINED),
    NAME("XR_DEFINE_*HANDLE", ALIAS, 0, DEFINED),
    NAME("EOS_DECLARE_CALLBACK_RETVALUE", ALIAS, 1, DEFINED),
    NAME("EOS_DECLARE_CALLBACK", ALIAS, 0, DEFINED),
    BLOCK("EOS_STRUCT", CLASS_ARGS, STRUCT, 0),
    BLOCK("EOS_ENUM", ENUM_ARGS, ENUM, 0),
    NAME("GFSDK_AFTERMATH_DECLARE_BOOLEAN_MEMBER", FIELD, 0, DEFINED),
    NAME("GFSDK_AFTERMATH_DECLARE_POINTER_MEMBER", FIELD, 1, DEFINED),
    NAME("PNG_EXPORT", FUNCTION, 2, 0),
    NAME("PNG_EXPORTA", FUNCTION, 2, 0),
    NAME("PNG_INTERNAL_FUNCTION", FUNCTION, 1, 0),
    NAME("STATISTIC", VARIABLE, 0, DEFINED),
    MADE("NET_ERROR", ENUM_MEMBER, "ERR_$0", 0, DEFINED),
    MADE("EOS_UI_KEY_ENTRY", ENUM_MEMBER, "$0$1", 0, DEFINED),
    NAME("EOS_RESULT_VALUE*", ENUM_MEMBER, 0, DEFINED),
    NAME("CURLOPT*", ENUM_MEMBER, 0, DEFINED),
    NAME("JMESSAGE", ENUM_MEMBER, 0, DEFINED),
    NAME("ORT_API2_STATUS", FIELD, 0, DEFINED),
    NAME("TF_DEBUG_CODES", ENUM_MEMBER, ARG_EACH, DEFINED),
    NAME("PNG_FUNCTION", FUNCTION, 1, DEFINED),
    BLOCK("FT_DEFINE_SERVICE", CLASS_BRACE, STRUCT, 0),
    NAME("STEAM_DEFINE_*INTERFACE_ACCESSOR", FUNCTION, 1, DEFINED),
    NAME("U_DEFINE_LOCAL_OPEN_POINTER", ALIAS, 0, DEFINED),
    BLOCK("STEAM_CALLBACK_BEGIN", OPEN, STRUCT, 0),
    BLOCK("STEAM_CALLBACK_END", CLOSE, STRUCT, 0),
    NAME("STEAM_CALLBACK_MEMBER*", FIELD, 2, DEFINED),
    NAME("DECLARE_ALIGNED", VARIABLE, 2, DEFINED),
    NAME("*_STATIC_CONSTANT", FIELD, 1, DEFINED | CBM_SYMF_STATIC),
    BLOCK("*_STRUCT", CLASS_BRACE, STRUCT, 0),
    BLOCK("*_DECLARE_ENUM", ENUM_BRACE, ENUM, 0),
    BLOCK("*_DEFINE_ENUM", ENUM_BRACE, ENUM, 0),
    BLOCK("*_NAMESPACE_BEGIN", OPEN, NAMESPACE, 0),
    BLOCK("*_NAMESPACE_END", CLOSE, NAMESPACE, 0),
    BLOCK("*NAMESPACE*", NAMESPACE, NAMESPACE, 0),
};

const char cpp_compiled_macro[] = "CPP"; /* Unreal Header Tool */

enum { MACRO_COUNT = sizeof macros / sizeof macros[0], MACRO_SLOTS = 512, NO_ROW = 0xFFFF };

/* Rows without '*' by hash, patterns by the order of the table. */
static uint16_t macro_slots[MACRO_SLOTS];
static struct {
    char first, last; /* of the pattern: most names are turned down by these two */
    uint16_t row;
} macro_patterns[MACRO_COUNT];
static uint32_t macro_pattern_count;

static uint32_t macro_hash(const char *text, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ (uint8_t)text[i]) * 16777619u;
    }
    return (h ^ (h >> 16)) % MACRO_SLOTS;
}

static bool same_text(const char *pattern, const char *text, uint32_t len) {
    return strncmp(pattern, text, len) == 0 && pattern[len] == 0;
}

const char *cpp_include_format(const char *text, uint32_t len) {
    static const struct {
        const char *name, *format;
    } known[] = {
        {"COMPILED_PLATFORM_HEADER", "Windows/Windows$0"},
        {"COMPILED_PLATFORM_HEADER_WITH_PREFIX", "$0/Windows/Windows$1"},
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        if (same_text(known[i].name, text, len)) {
            return known[i].format;
        }
    }
    return NULL;
}

bool cpp_macro_uses_names(const char *text, uint32_t len) {
    static const char *const words[] = {"ASSERT",   "BIND",     "CHECK",    "DECLARE", "ENABLE",   "EXPORT", "FORWARD",
                                        "FRIEND",   "IMPL",     "IMPORT",   "INIT",    "INSTANTI", "INVOKE", "MOCK",
                                        "OPERATOR", "REGISTER", "SPECIALI", "STUB",    "TEST",     "TRAIT",  "TRAVERSE",
                                        "UNDEF",    "USE_",     "VERIFY",   "VISIT",   "WARN"};
    for (uint32_t i = 0; i < len; i++) {
        for (uint32_t w = 0; (!i || text[i - 1] == '_') && w < sizeof words / sizeof words[0]; w++) {
            size_t n = strlen(words[w]);
            if (i + n <= len && _strnicmp(text + i, words[w], n) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* The few macros of the table that look like functions: ColorConstant(Red, 1, 0, 0) */
enum { MAX_MIXED = 8 };
static const char *mixed_case[MAX_MIXED];
static uint32_t mixed_case_count;

bool cpp_macro_is_mixed_case(const char *text, uint32_t len) {
    for (uint32_t i = 0; i < mixed_case_count; i++) {
        if (*text == *mixed_case[i] && same_text(mixed_case[i], text, len)) {
            return true;
        }
    }
    return false;
}

/* '*' matches any run of characters. Greedy with one restart point: linear for the short names of macros. */
static bool pattern_matches(const char *pattern, const char *text, uint32_t len) {
    const char *star = NULL;
    uint32_t i = 0;
    uint32_t restart = 0;
    while (i < len) {
        if (*pattern == '*') {
            star = ++pattern;
            restart = i;
        } else if (*pattern && *pattern == text[i]) {
            pattern++;
            i++;
        } else if (star) {
            pattern = star;
            i = ++restart;
        } else {
            return false;
        }
    }
    while (*pattern == '*') {
        pattern++;
    }
    return *pattern == 0;
}

static const cpp_macro_t *with_row_count(uint32_t row, int *rows) {
    uint32_t end = row + 1;
    while (end < MACRO_COUNT && strcmp(macros[end].pattern, macros[row].pattern) == 0) {
        end++;
    }
    *rows = (int)(end - row);
    return &macros[row];
}

const cpp_macro_t *cpp_macro_find(const char *text, uint32_t len, int *rows) {
    enum { LONGEST = 128 };
    if (len > LONGEST) {
        return NULL;
    }
    for (uint32_t i = macro_hash(text, len); macro_slots[i] != NO_ROW; i = (i + 1) % MACRO_SLOTS) {
        if (same_text(macros[macro_slots[i]].pattern, text, len)) {
            return with_row_count(macro_slots[i], rows);
        }
    }
    for (uint32_t i = 0; i < macro_pattern_count; i++) {
        char first = macro_patterns[i].first;
        char last = macro_patterns[i].last;
        if ((first == *text || first == '*') && (last == '*' || last == text[len - 1]) &&
            pattern_matches(macros[macro_patterns[i].row].pattern, text, len)) {
            return with_row_count(macro_patterns[i].row, rows);
        }
    }
    return NULL;
}

/* ---- keywords as tokens ---- */

typedef struct {
    const char *text;
    uint16_t token;
    bool cpp_only;
} token_word_t;

static const token_word_t token_words[] = {
    {"void", K_VOID, false}, {"bool", K_BOOL, false}, {"char", K_CHAR, false}, {"short", K_SHORT, false},
    {"int", K_INT, false}, {"long", K_LONG, false}, {"float", K_FLOAT, false}, {"double", K_DOUBLE, false},
    {"signed", K_SIGNED, false}, {"unsigned", K_UNSIGNED, false}, {"wchar_t", K_WCHAR, false},
    {"__int64", K_LONG, false}, {"char8_t", K_CHAR8, true}, {"char16_t", K_CHAR16, true},
    {"char32_t", K_CHAR32, true}, {"auto", K_AUTO, false}, {"decltype", K_DECLTYPE, true}, {"const", K_CONST, false},
    {"volatile", K_VOLATILE, false}, {"mutable", K_MUTABLE, true}, {"static", K_STATIC, false},
    {"extern", K_EXTERN, false}, {"inline", K_INLINE, false}, {"constexpr", K_CONSTEXPR, true},
    {"constinit", K_CONSTINIT, true}, {"consteval", K_CONSTEVAL, true}, {"thread_local", K_THREAD_LOCAL, true},
    {"register", K_REGISTER, false}, {"virtual", K_VIRTUAL, true}, {"explicit", K_EXPLICIT, true},
    {"friend", K_FRIEND, true}, {"typedef", K_TYPEDEF, false}, {"using", K_USING, true},
    {"namespace", K_NAMESPACE, true}, {"template", K_TEMPLATE, true}, {"typename", K_TYPENAME, true},
    {"class", K_CLASS, true}, {"struct", K_STRUCT, false}, {"union", K_UNION, false}, {"enum", K_ENUM, false},
    {"operator", K_OPERATOR, true}, {"public", K_PUBLIC, true}, {"private", K_PRIVATE, true},
    {"protected", K_PROTECTED, true}, {"override", K_OVERRIDE, true}, {"final", K_FINAL, true},
    {"requires", K_REQUIRES, true}, {"concept", K_CONCEPT, true}, {"this", K_THIS, true},
    {"nullptr", K_NULLPTR, true}, {"true", K_TRUE, true}, {"false", K_FALSE, true}, {"new", K_NEW, true},
    {"delete", K_DELETE, true}, {"return", K_RETURN, false}, {"if", K_IF, false}, {"else", K_ELSE, false},
    {"for", K_FOR, false}, {"while", K_WHILE, false}, {"do", K_DO, false}, {"switch", K_SWITCH, false},
    {"case", K_CASE, false}, {"default", K_DEFAULT, false}, {"break", K_BREAK, false},
    {"continue", K_CONTINUE, false}, {"goto", K_GOTO, false}, {"try", K_TRY, true}, {"catch", K_CATCH, true},
    {"throw", K_THROW, true}, {"sizeof", K_SIZEOF, false}, {"alignof", K_ALIGNOF, true}, {"alignas", K_ALIGNAS, true},
    {"noexcept", K_NOEXCEPT, true}, {"static_assert", K_STATIC_ASSERT, true}, {"dynamic_cast", K_DYNAMIC_CAST, true},
    {"static_cast", K_STATIC_CAST, true}, {"reinterpret_cast", K_REINTERPRET_CAST, true},
    {"const_cast", K_CONST_CAST, true}, {"typeid", K_TYPEID, true}, {"co_await", K_CO_AWAIT, true},
    {"co_return", K_CO_RETURN, true}, {"co_yield", K_CO_YIELD, true}, {"__forceinline", K_FORCEINLINE, false},
    {"FORCEINLINE", K_FORCEINLINE, false}, {"FORCENOINLINE", K_FORCEINLINE, false},
    {"UE_FORCEINLINE_HINT", K_FORCEINLINE, false}, {"FORCEINLINE_DEBUGGABLE", K_FORCEINLINE, false}};

cpp_token_slot_t cpp_token_slots[CPP_TOKEN_SLOTS];

static void build_token_table(void) {
    for (size_t i = 0; i < sizeof token_words / sizeof token_words[0]; i++) {
        const token_word_t *word = &token_words[i];
        uint64_t hash = cbm_name_hash(word->text, strlen(word->text), false);
        uint32_t slot = cpp_token_slot(hash);
        while (cpp_token_slots[slot].hash) {
            slot = (slot + 1) % CPP_TOKEN_SLOTS;
        }
        cpp_token_slots[slot] = (cpp_token_slot_t){hash, word->token, word->cpp_only};
    }
}

/* ---- set-up ---- */

static BOOL CALLBACK build_tables(PINIT_ONCE once, PVOID param, PVOID *context) {
    for (uint32_t k = 0; k < sizeof keywords / sizeof keywords[0]; k++) {
        uint32_t i = keyword_hash(keywords[k].text, (uint32_t)strlen(keywords[k].text));
        while (keyword_slots[i]) {
            i = (i + 1) % KW_SLOTS;
        }
        keyword_slots[i] = (uint8_t)(k + 1);
    }
    memset(macro_slots, 0xFF, sizeof macro_slots);
    for (uint32_t m = 0; m < MACRO_COUNT; m++) {
        if (m && strcmp(macros[m].pattern, macros[m - 1].pattern) == 0) {
            continue;
        }
        if (macros[m].pattern[1] >= 'a' && mixed_case_count < MAX_MIXED) {
            mixed_case[mixed_case_count++] = macros[m].pattern;
        }
        if (strchr(macros[m].pattern, '*')) {
            macro_patterns[macro_pattern_count].first = macros[m].pattern[0];
            macro_patterns[macro_pattern_count].last = macros[m].pattern[strlen(macros[m].pattern) - 1];
            macro_patterns[macro_pattern_count++].row = (uint16_t)m;
            continue;
        }
        uint32_t i = macro_hash(macros[m].pattern, (uint32_t)strlen(macros[m].pattern));
        while (macro_slots[i] != NO_ROW) {
            i = (i + 1) % MACRO_SLOTS;
        }
        macro_slots[i] = (uint16_t)m;
    }
    build_token_table();
    return TRUE;
}

void cpp_tables_init(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, build_tables, NULL, NULL);
}

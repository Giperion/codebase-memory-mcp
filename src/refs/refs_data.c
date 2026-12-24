#include "refs/refs_data.h"

#include <stddef.h>

const char *const cbm_refs_open_folders[] = {"/Public/", "/Classes/", "/Internal/", NULL};
const char *const cbm_refs_root_folders[] = {"/Public/", "/Classes/", "/Internal/", "/Private/", NULL};
const char *const cbm_refs_aside_folders[] = {"/Programs/", "/Extras/", NULL};
const char *const cbm_refs_platform_folders[] = {"/Mac/",        "/Linux/",    "/Android/",  "/IOS/",
                                                 "/Apple/",      "/Unix/",     "/TVOS/",     "/Posix/",
                                                 "/LinuxArm64/", "/VisionOS/", "/IntelICX/", NULL};
const char *const cbm_refs_source_tails[] = {".c", ".cpp", ".cc", ".cxx", ".m", ".mm", ".ispc", ".c++", NULL};
const char *const cbm_refs_unforced_tails[] = {".c", ".m", ".mm", ".ispc", ".isph", NULL};
const char *const cbm_refs_dialect_tails[] = {".ispc", ".isph", NULL};
const char cbm_refs_core_folder[] = "Engine/Source/Runtime/Core/Public/";
const char cbm_refs_generated_tail[] = ".generated.h";
const char cbm_refs_generated_includes[] = "Engine/Source/Runtime/CoreUObject/Public/UObject/ObjectMacros.h "
                                           "Engine/Source/Runtime/CoreUObject/Public/UObject/ReflectedTypeAccessors.h "
                                           "Engine/Source/Runtime/CoreUObject/Public/UObject/ScriptMacros.h";

const char cbm_refs_defined_1[] =
    "WITH_EDITOR WITH_EDITORONLY_DATA WITH_ENGINE WITH_COREUOBJECT WITH_UNREAL_DEVELOPER_TOOLS "
    "WITH_DEV_AUTOMATION_TESTS WITH_AUTOMATION_TESTS WITH_PERF_AUTOMATION_TESTS WITH_SLATE_DEBUGGING "
    "WITH_APPLICATION_CORE WITH_SERVER_CODE WITH_VERSE_VM_OFF WITH_LOW_LEVEL_TESTS_OFF PLATFORM_WINDOWS "
    "PLATFORM_DESKTOP PLATFORM_64BITS PLATFORM_MICROSOFT PLATFORM_CPU_X86_FAMILY PLATFORM_LITTLE_ENDIAN "
    "UE_BUILD_DEVELOPMENT UE_EDITOR DO_CHECK DO_ENSURE DO_GUARD_SLOW STATS ENABLE_DRAW_DEBUG UE_ENABLE_DEBUG_DRAWING "
    "CPP _WIN32 _WIN64 WIN32 _MSC_VER _M_X64 _M_AMD64 __clang__ __cplusplus";
const char cbm_refs_defined_0[] =
    "UE_BUILD_SHIPPING UE_BUILD_TEST UE_BUILD_DEBUG UE_BUILD_MINIMAL UE_GAME UE_SERVER IS_PROGRAM IS_MONOLITHIC "
    "PLATFORM_MAC PLATFORM_IOS PLATFORM_LINUX PLATFORM_ANDROID PLATFORM_APPLE PLATFORM_UNIX PLATFORM_TVOS "
    "PLATFORM_VISIONOS PLATFORM_CPU_ARM_FAMILY USE_UTF8_TCHARS UE_USE_COMPACT_SET_AS_DEFAULT "
    "COMPILE_WITHOUT_UNREAL_SUPPORT "
    "WITH_VERSE_VM NO_CVARS NO_LOGGING __UNREAL__ HLSL __HLSL_VERSION __INTELLISENSE__ __APPLE__ __linux__ "
    "__ANDROID__ __GNUC__ __MINGW32__ __EMSCRIPTEN__ __cplusplus_cli __ORBIS__ __CYGWIN__ __INTEL_LLVM_COMPILER "
    "__arm__ __aarch64__ _M_ARM _M_ARM64 _M_ARM64EC _M_IX86 __i386__ __ppc64__ __LP64__ _MANAGED _M_CEE";
const char cbm_refs_predefined[] =
    "__FUNCTION__ __FUNCDNAME__ __FUNCSIG__ __PRETTY_FUNCTION__ __func__ __FILE__ __LINE__ __DATE__ __TIME__ "
    "__COUNTER__ __cplusplus __STDC__ __STDC_VERSION__ __has_include __has_attribute __has_cpp_attribute "
    "__has_builtin __has_feature __has_extension __has_warning __declspec __attribute__";
const char cbm_refs_api_tail[] = "_API";
const char cbm_refs_text_macros[] = "TEXT TEXTVIEW";
const char cbm_refs_same_macros[] = "ensure LIKELY UNLIKELY";

const char cbm_refs_specifier_macros[] =
    "UCLASS USTRUCT UENUM UINTERFACE UPROPERTY UFUNCTION UDELEGATE UMETA UPARAM RIGVM_METHOD";
const char cbm_refs_function_specifiers[] = "ReplicatedUsing BlueprintGetter BlueprintSetter Getter Setter";

const char cbm_refs_signs[] = "<=> <<= >> << == != <= >= += -= *= /= %= &= |= ^= ++ -- && || -> [] () "
                              "+ - * / % & | ^ ~ ! < > =";

const cbm_refs_transform_t cbm_refs_transforms[] = {
    {"TRemoveReference TRemoveConst TRemoveVolatile TRemoveCV TRemoveCV_T TDecay TDecay_T TIdentity TIdentity_T "
     "TAddConst TCallTraits TCopyQualifiersAndRefsFromTo TTypeCompatibleBytes TRemoveObjectPointer TUnwrapType "
     "TNonNullable TIsTriviallyRelocatable_T "
     "remove_reference remove_reference_t remove_cv remove_cv_t remove_cvref remove_cvref_t remove_const "
     "remove_const_t decay decay_t add_const add_const_t add_lvalue_reference add_lvalue_reference_t "
     "add_rvalue_reference_t type_identity type_identity_t underlying_type_t",
     0, 0, false},
    {"TRemovePointer remove_pointer remove_pointer_t", 0, -1, false},
    {"TAddPointer add_pointer_t", 0, 1, false},
    {"TCopyQualifiersFromTo TCopyQualifiersFromTo_T TEnableIf TChooseClass TLosesQualifiersFromTo enable_if "
     "enable_if_t",
     1, 0, false},
    {"TConditional conditional conditional_t", 1, 0, true},
    {NULL, 0, 0, false},
};

const cbm_refs_number_t cbm_refs_numbers[] = {
    {"int8_t", 1, true},
    {"uint8_t", 1, false},
    {"int16_t", 2, true},
    {"uint16_t", 2, false},
    {"int32_t", 4, true},
    {"uint32_t", 4, false},
    {"int64_t intptr_t ptrdiff_t ssize_t intmax_t", 8, true},
    {"uint64_t uintptr_t size_t uintmax_t", 8, false},
    {NULL, 0, false},
};
const char cbm_refs_standard_scope[] = "std";

const char cbm_refs_pointer_classes[] =
    "TSharedPtr TSharedRef TUniquePtr TObjectPtr TWeakObjectPtr TStrongObjectPtr TRefCountPtr TNonNullPtr "
    "TWeakInterfacePtr TScriptInterface TPimplPtr TLazyObjectPtr TSoftObjectPtr TOptional TValueOrError "
    "TNonNullSubclassOf TRDGBufferAccess TComPtr ComPtr TAutoPtr TPropertyValueIterator TActorIterator "
    "TObjectIterator TFieldIterator unique_ptr shared_ptr optional";
const char cbm_refs_array_classes[] =
    "TArray TArrayView TConstArrayView TSet TStaticArray TSparseArray TChunkedArray TIndirectArray "
    "TInlineComponentArray TArrayView64 TConstArrayView64 TArray64 TRingBuffer TDeque TBitArrayRange TSortedSet "
    "TRDGArray TSparseSet TMultiMapValues TStridedView TConstStridedView TResourceArray TPagedArray TInlineArray "
    "TFixedArray TNonNullArray TStaticSpan TCompactSet vector initializer_list span array list deque set "
    "unordered_set multiset queue stack";
const char cbm_refs_map_classes[] =
    "TMap TMultiMap TSortedMap TCompactMap TSparseMap TRobinHoodHashMap TStaticMap map unordered_map "
    "multimap unordered_multimap";
const char cbm_refs_fixed_classes[] = "TStaticArray TFixedArray array";
const char cbm_refs_adders[] = "push_back push_front push insert Add Push Insert";
const char cbm_refs_pair_classes[] = "TPair TTuple";
const char cbm_refs_standard_pairs[] = "pair tuple";
const char cbm_refs_pair_first[] = "Key";
const char cbm_refs_pair_second[] = "Value";

const cbm_refs_maker_t cbm_refs_makers[] = {
    {"MakeShared MakeUnique MakeRefCount MakePimpl Emplace InitializeAs make_shared make_unique emplace "
     "make_optional make_any",
     CBM_REFS_FIRST},
    {"NewObject CreateDefaultSubobject CreateOptionalDefaultSubobject CreateEditorOnlyDefaultSubobject "
     "CreateAbstractDefaultSubobject SpawnActor SpawnActorDeferred SpawnActorAbsolute CreateWidget",
     CBM_REFS_OBJECT},
    {"TInPlaceType in_place_type in_place_type_t", CBM_REFS_TAG},
    {NULL, CBM_REFS_FIRST},
};
const char cbm_refs_object_argument[] = "FObjectInitializer";

const cbm_refs_delegate_t cbm_refs_delegates[4] = {
    {"TDelegate TDelegateRegistration TDelegateBase", "TDelegate", false, false},
    {"TMulticastDelegate TMulticastDelegateBase", "TMulticastDelegate", false, true},
    {"TDynamicDelegate TScriptDelegate", "TDynamicDelegate", true, false},
    {"TDynamicMulticastDelegate TMulticastScriptDelegate", "TDynamicMulticastDelegate", true, true},
};
const char cbm_refs_dynamic_words[] = "DYNAMIC";
const char cbm_refs_several_words[] = "MULTICAST EVENT";

const cbm_refs_names_t cbm_refs_names = {
    .super = "Super",
    .this_class = "ThisClass",
    .static_class = "StaticClass",
    .class_of = "UClass",
    .static_struct = "StaticStruct",
    .struct_of = "UScriptStruct",
    .generated_start = "Execute_",
    .outer_start = "GetOuter",
    .created = "TSharedRef",
};

const cbm_refs_creator_t cbm_refs_creators[] = {
    {"SNew", 0, "Construct", -1},
    {"SAssignNew", 1, "Construct", 0},
    {"SArgumentNew", 1, "Construct", -1},
    {NULL, 0, NULL, -1},
};

const cbm_refs_method_t cbm_refs_method = {"_Execute", "ExecuteContext", "FRigVMExecuteContext", "ExecuteContext"};

const char cbm_refs_body_tails[] = "_Implementation _Validate";

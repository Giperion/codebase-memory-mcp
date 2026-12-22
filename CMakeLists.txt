# Windows only. Compiler: the clang that ships with Visual Studio (see CMakePresets.json).
cmake_minimum_required(VERSION 3.25)
project(codebase_memory C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
if(NOT WIN32)
  message(FATAL_ERROR "Only Windows is supported.")
endif()

# mimalloc serves tree-sitter, SQLite and ordinary malloc of the whole process.
add_compile_definitions(CBM_BIND_TS_ALLOCATOR=1 CBM_MEM_GLOBAL_OVERRIDE=1)
add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)

set(X internal/cbm)

# --- third-party code, built without warnings -------------------------------
# An object library: its malloc/free must reach the linker before the static CRT is searched.
add_library(mimalloc OBJECT vendored/mimalloc/src/static.c)
target_include_directories(mimalloc PRIVATE vendored/mimalloc/include vendored/mimalloc/src)
target_compile_definitions(mimalloc PRIVATE MI_MALLOC_OVERRIDE=1 MI_DEBUG=0 MI_PROFILE=0)
target_compile_options(mimalloc PRIVATE -w)

add_library(vendored STATIC
  vendored/yyjson/yyjson.c vendored/sqlite3/sqlite3.c vendored/tre/tre_all.c
  ${X}/ts_runtime.c ${X}/grammar_c.c ${X}/grammar_cpp.c ${X}/grammar_c_sharp.c ${X}/grammar_rust.c)
target_include_directories(vendored
  PUBLIC vendored vendored/sqlite3 vendored/mimalloc/include ${X}/vendored/ts_runtime/include
  PRIVATE ${X} ${X}/vendored/ts_runtime/src)
target_compile_options(vendored PRIVATE -w)
set_source_files_properties(vendored/sqlite3/sqlite3.c PROPERTIES COMPILE_DEFINITIONS
  "SQLITE_DQS=0;SQLITE_THREADSAFE=1;SQLITE_ENABLE_FTS5;SQLITE_OMIT_LOAD_EXTENSION")

# --- our code ----------------------------------------------------------------
file(GLOB CORE CONFIGURE_DEPENDS src/cli/*.c src/discover/*.c src/foundation/*.c src/git/*.c src/graph_buffer/*.c
  src/mcp/*.c src/pipeline/*.c src/store/*.c src/watcher/*.c ${X}/*.c)
list(FILTER CORE EXCLUDE REGEX "/(ts_runtime|grammar_[a-z_]+)\\.c$")
add_library(core STATIC ${CORE} ${X}/preprocessor.cpp)
target_include_directories(core PUBLIC src ${X} ${X}/vendored ${X}/vendored/ts_runtime/src)
target_link_libraries(core PUBLIC vendored ws2_32 psapi shell32 advapi32 bcrypt)
target_compile_options(core PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)

add_executable(codebase-memory-mcp src/main.c)
target_link_libraries(codebase-memory-mcp PRIVATE mimalloc core)
target_link_options(codebase-memory-mcp PRIVATE LINKER:/STACK:8388608)

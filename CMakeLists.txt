# Windows only. Compiler: the clang that ships with Visual Studio (see CMakePresets.json).
cmake_minimum_required(VERSION 3.25)
project(codebase_memory C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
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
  src/lang/*.c src/mcp/*.c src/names/*.c src/pipeline/*.c src/refs/*.c src/refs/*.cpp src/store/*.c src/watcher/*.c ${X}/*.c)
list(FILTER CORE EXCLUDE REGEX "/(ts_runtime|grammar_[a-z_]+)\\.c$")
list(APPEND CORE ${X}/preprocessor.cpp)

function(add_core NAME)
  add_library(${NAME} STATIC ${ARGN} ${CORE})
  target_include_directories(${NAME} PUBLIC src ${X} ${X}/vendored ${X}/vendored/ts_runtime/src)
  target_link_libraries(${NAME} PUBLIC vendored ws2_32 psapi shell32 advapi32 bcrypt)
  target_compile_options(${NAME} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)
endfunction()
add_core(core)

add_executable(codebase-memory-mcp src/main.c)
target_link_libraries(codebase-memory-mcp PRIVATE mimalloc core)
target_link_options(codebase-memory-mcp PRIVATE LINKER:/STACK:8388608 LINKER:/PDBALTPATH:%_PDB%) # no path of this machine in the exe

# --- tests: "build.bat test" ---------------------------------------------------
# They need a second copy of our code, compiled with the test hooks.
add_core(core_tests EXCLUDE_FROM_ALL)
target_compile_definitions(core_tests PUBLIC CBM_ENABLE_TEST_SEAMS=1 CBM_INCREMENTAL_TEST_API=1
  CBM_CALL_REFERENCE_LOOKUP_TEST_API=1 CBM_MEM_TEST_API=1)

file(GLOB TESTS CONFIGURE_DEPENDS tests/*.c tests/repro/*.c)
add_executable(tests EXCLUDE_FROM_ALL ${TESTS})
target_include_directories(tests PRIVATE tests tests/repro)
target_link_libraries(tests PRIVATE mimalloc core_tests)
target_compile_options(tests PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)
target_link_options(tests PRIVATE LINKER:/STACK:8388608)
add_dependencies(tests codebase-memory-mcp) # test_exe.c runs it

# --- the oracle: symbols from clangd and calls from libclang, to judge our scanner and resolver -------------------
# "cmake --build --preset release --target oracle", see tests/oracle/main.cpp.
file(GLOB ORACLE CONFIGURE_DEPENDS tests/oracle/*.cpp tests/oracle/calls/*.cpp)
file(GLOB ORACLE_LANG CONFIGURE_DEPENDS src/lang/*.c)
add_executable(oracle EXCLUDE_FROM_ALL ${ORACLE} ${ORACLE_LANG} vendored/yyjson/yyjson.c vendored/sqlite3/sqlite3.c)
target_include_directories(oracle PRIVATE src vendored)
get_filename_component(LLVM_BIN ${CMAKE_CXX_COMPILER} DIRECTORY)
target_link_libraries(oracle PRIVATE psapi delayimp ${LLVM_BIN}/../lib/libclang.lib)
# libclang.dll is not copied: it is loaded from the folder of clang.exe at the first call. Syntax trees are deep.
target_link_options(oracle PRIVATE LINKER:/DELAYLOAD:libclang.dll LINKER:/STACK:268435456)
set_source_files_properties(${ORACLE} PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

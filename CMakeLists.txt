cmake_minimum_required(VERSION 3.20)

project(octopus
    VERSION 0.1.0
    DESCRIPTION "The Octopus Systems Programming Language Compiler"
    LANGUAGES C
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OC_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

# Shared strict warning flags
add_library(oc_warnings INTERFACE)
if(MSVC)
    target_compile_options(oc_warnings INTERFACE /W4)
    if(OC_WARNINGS_AS_ERRORS)
        target_compile_options(oc_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(oc_warnings INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wstrict-prototypes
        -Wmissing-prototypes
        -Wundef
    )
    if(OC_WARNINGS_AS_ERRORS)
        target_compile_options(oc_warnings INTERFACE -Werror)
    endif()
endif()

# Runtime memory / undefined-behavior checking for the compiler itself.
#   Linux / macOS (GCC, Clang): AddressSanitizer + UndefinedBehaviorSanitizer
#   MinGW (no sanitizer runtimes shipped): UBSan in trap mode (no runtime needed)
#   MSVC: AddressSanitizer
option(OC_SANITIZE "Build with AddressSanitizer / UndefinedBehaviorSanitizer" OFF)
if(OC_SANITIZE)
    if(MSVC)
        add_compile_options(/fsanitize=address /Zi)
        message(STATUS "OC_SANITIZE: AddressSanitizer (MSVC)")
    elseif(MINGW)
        add_compile_options(-fsanitize=undefined -fsanitize-trap=undefined -fno-omit-frame-pointer)
        message(STATUS "OC_SANITIZE: UBSan (trap mode); AddressSanitizer is unavailable on MinGW")
    else()
        add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
        message(STATUS "OC_SANITIZE: AddressSanitizer + UndefinedBehaviorSanitizer")
    endif()
endif()

# Core compiler library (reused by both the `oc` CLI and unit tests)
find_package(Threads REQUIRED)

add_library(oc_core STATIC
    src/common/arena.c
    src/common/str.c
    src/common/fs.c
    src/common/diag.c
    src/common/thread.c
    src/frontend/token.c
    src/frontend/lexer.c
    src/frontend/ast.c
    src/frontend/parser.c
    src/frontend/loader.c
    src/sema/type.c
    src/sema/symtab.c
    src/sema/sema.c
    src/sema/sema_expr.c
    src/sema/sema_stmt.c
    src/sema/comptime.c
    src/ir/ir.c
    src/ir/ir_verify.c
    src/ir/ir_lower.c
    src/ir/ir_opt.c
    src/backend/target.c
    src/backend/regalloc.c
    src/backend/peephole.c
    src/backend/x64_codegen.c
    src/backend/x64_obj.c
    src/backend/driver.c
    src/tools/test_runner.c
)

target_include_directories(oc_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(oc_core PRIVATE oc_warnings PUBLIC Threads::Threads)

target_compile_definitions(oc_core PUBLIC
    OC_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    OC_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    OC_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    OC_VERSION_STRING="${PROJECT_VERSION}"
)

# Compiler CLI executable (`oc`)
add_executable(oc
    src/main.c
)

target_link_libraries(oc PRIVATE oc_core oc_warnings)

# Unit tests via CTest
include(CTest)
if(BUILD_TESTING)
    add_executable(oc_tests
        tests/test_main.c
        tests/test_common.c
        tests/test_lexer.c
        tests/test_parser.c
        tests/test_sema.c
        tests/test_ir.c
        tests/test_backend.c
        tests/test_modules.c
        tests/test_opt_tooling.c
    )
    target_link_libraries(oc_tests PRIVATE oc_core oc_warnings)
    target_include_directories(oc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_definitions(oc_tests PRIVATE OC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME oc_unit_tests COMMAND oc_tests)
endif()

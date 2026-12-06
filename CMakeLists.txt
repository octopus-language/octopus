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

# The checker and the IR lowerer recurse over the syntax tree, so deeply nested expressions and
# generic instantiation chains need stack. Windows reserves only 1 MB for the main thread
# (unoptimized MSVC builds, and ASan builds, use several times the stack per call of an optimized
# build), so reserve 8 MB there, the usual default on Linux.
function(oc_reserve_stack target)
    if(MSVC)
        target_link_options(${target} PRIVATE /STACK:8388608)
    elseif(WIN32)
        target_link_options(${target} PRIVATE -Wl,--stack,8388608)
    endif()
endfunction()

# Core compiler library (reused by both the `oc` CLI and unit tests)
find_package(Threads REQUIRED)

add_library(oc_core STATIC
    src/common/arena.c
    src/common/map.c
    src/common/str.c
    src/common/fs.c
    src/common/diag.c
    src/common/thread.c
    src/frontend/token.c
    src/frontend/lexer.c
    src/frontend/ast.c
    src/frontend/ast_eq.c
    src/frontend/parser.c
    src/frontend/loader.c
    src/sema/type.c
    src/sema/symtab.c
    src/sema/sema.c
    src/sema/sema_diag.c
    src/sema/sema_types.c
    src/sema/sema_borrow.c
    src/sema/sema_narrow.c
    src/sema/sema_safety.c
    src/sema/sema_builtin.c
    src/sema/sema_dump.c
    src/sema/sema_const.c
    src/sema/sema_call.c
    src/sema/sema_expr.c
    src/sema/sema_stmt.c
    src/sema/comptime.c
    src/sema/generics.c
    src/sema/interfaces.c
    src/ir/ir.c
    src/ir/ir_verify.c
    src/ir/ir_lower.c
    src/ir/ir_opt.c
    src/ir/ir_static.c
    src/backend/target.c
    src/backend/regalloc.c
    src/backend/x64_mach.c
    src/backend/peephole.c
    src/backend/x64_codegen.c
    src/backend/x64_obj.c
    src/backend/driver.c
    src/tools/test_runner.c
    src/tools/fmt.c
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
oc_reserve_stack(oc)

# Unit tests via CTest
include(CTest)
if(BUILD_TESTING)
    add_executable(oc_tests
        tests/test_main.c
        tests/corpus.c
        tests/test_common.c
        tests/test_lexer.c
        tests/test_parser.c
        tests/test_sema.c
        tests/test_ir.c
        tests/test_backend.c
        tests/test_modules.c
        tests/test_opt_tooling.c
        tests/test_generics.c
        tests/test_ownership.c
        tests/test_interfaces.c
        tests/test_systems.c
        tests/test_std.c
        tests/test_fmt.c
        tests/test_selfhost.c
    )
    target_link_libraries(oc_tests PRIVATE oc_core oc_warnings)
    oc_reserve_stack(oc_tests)
    target_include_directories(oc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_definitions(oc_tests PRIVATE OC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

    # MSVC AddressSanitizer: the executables need the ASan runtime DLL beside them
    if(OC_SANITIZE AND MSVC)
        get_filename_component(OC_MSVC_BIN_DIR "${CMAKE_C_COMPILER}" DIRECTORY)
        set(OC_ASAN_DLL "${OC_MSVC_BIN_DIR}/clang_rt.asan_dynamic-x86_64.dll")
        if(EXISTS "${OC_ASAN_DLL}")
            foreach(oc_target IN ITEMS oc oc_tests)
                add_custom_command(TARGET ${oc_target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${OC_ASAN_DLL}" "$<TARGET_FILE_DIR:${oc_target}>"
                    VERBATIM)
            endforeach()
        endif()
    endif()

    # One CTest test per unit test, discovered from `oc_tests --list` after each build
    set(OC_TEST_INCLUDE_FILE "${CMAKE_CURRENT_BINARY_DIR}/oc_tests_discovered.cmake")
    add_custom_command(TARGET oc_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -D "TEST_EXE=$<TARGET_FILE:oc_tests>"
            -D "OUT_FILE=${OC_TEST_INCLUDE_FILE}"
            -D "WORK_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test_work"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/OcDiscoverTests.cmake"
        VERBATIM)
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${OC_TEST_INCLUDE_FILE}")

    # The compiler written in Octopus (compiler/) must always build with this `oc`: every
    # module gets a `selfhost.check.<module>` test. Its unit tests live in compiler/tests/,
    # mirroring the source tree (compiler/tests/common/source_test.oct tests
    # compiler/common/source.oct), and run with `oc test` as `selfhost.unit.<module>`.
    set(OC_SELF_WORK "${CMAKE_CURRENT_BINARY_DIR}/test_work/selfhost")
    file(MAKE_DIRECTORY "${OC_SELF_WORK}")
    file(GLOB_RECURSE OC_SELF_MODULES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/compiler/*.oct")
    foreach(oc_self_file IN LISTS OC_SELF_MODULES)
        file(RELATIVE_PATH oc_self_rel "${CMAKE_CURRENT_SOURCE_DIR}/compiler" "${oc_self_file}")
        if(oc_self_rel MATCHES "^tests/")
            if(oc_self_rel MATCHES "_test\\.oct$")
                string(REGEX REPLACE "^tests/(.*)_test\\.oct$" "\\1" oc_self_name "${oc_self_rel}")
                string(REPLACE "/" "." oc_self_name "${oc_self_name}")
                set(oc_self_unit_dir "${OC_SELF_WORK}/unit_${oc_self_name}")
                file(MAKE_DIRECTORY "${oc_self_unit_dir}")
                add_test(NAME selfhost.unit.${oc_self_name}
                    COMMAND oc test -I "${CMAKE_CURRENT_SOURCE_DIR}" "${oc_self_file}"
                    WORKING_DIRECTORY "${oc_self_unit_dir}")
            endif()
        else()
            string(REGEX REPLACE "\\.oct$" "" oc_self_name "${oc_self_rel}")
            string(REPLACE "/" "." oc_self_name "${oc_self_name}")
            add_test(NAME selfhost.check.${oc_self_name}
                COMMAND oc --check -I "${CMAKE_CURRENT_SOURCE_DIR}" "${oc_self_file}"
                WORKING_DIRECTORY "${OC_SELF_WORK}")
        endif()
    endforeach()

    # Build oc-self, then check it answers command lines exactly as `oc` does
    find_package(Python3 COMPONENTS Interpreter)
    add_test(NAME selfhost.build
        COMMAND ${CMAKE_COMMAND} --build "${CMAKE_CURRENT_BINARY_DIR}" --target oc_self)
    set_tests_properties(selfhost.build PROPERTIES FIXTURES_SETUP oc_self_built)
    add_test(NAME selfhost.rebuild
        COMMAND ${CMAKE_COMMAND} --build "${CMAKE_CURRENT_BINARY_DIR}" --target oc_rebuilt)
    set_tests_properties(selfhost.rebuild PROPERTIES
        FIXTURES_REQUIRED oc_self_built
        FIXTURES_SETUP oc_rebuilt_built)
    set(OC_COMPARE_TIMEOUT 120)
    if(OC_SANITIZE)
        set(OC_COMPARE_TIMEOUT 300)
    endif()
    if(Python3_Interpreter_FOUND)
        add_test(NAME selfhost.cli
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode cli "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/cli_cases.txt")
        set_tests_properties(selfhost.cli PROPERTIES FIXTURES_REQUIRED oc_self_built)
        # Frontend dumps of the repository's own sources (the full corpus is tests/selfhost/)
        add_test(NAME selfhost.tokens
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode tokens "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.tokens PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.ast
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode ast "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.ast PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.modules
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode modules "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.modules PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.types
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode types "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.types PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.ir.o0
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode ir -O0 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.ir.o0 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.ir.o1
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode ir -O1 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.ir.o1 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.asm.o0
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode asm -O0 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.asm.o0 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.asm.o1
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --timeout ${OC_COMPARE_TIMEOUT}
                --mode asm -O1 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.asm.o1 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.obj.o0
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode obj -O0 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.obj.o0 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.obj.o1
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --timeout ${OC_COMPARE_TIMEOUT}
                --mode obj -O1 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.obj.o1 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.run.o0
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode run -O0 "${CMAKE_CURRENT_SOURCE_DIR}/examples" "${CMAKE_CURRENT_SOURCE_DIR}/bench")
        set_tests_properties(selfhost.run.o0 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.run.o1
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "$<TARGET_FILE:oc>" --new "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --mode run -O1 "${CMAKE_CURRENT_SOURCE_DIR}/examples" "${CMAKE_CURRENT_SOURCE_DIR}/bench")
        set_tests_properties(selfhost.run.o1 PROPERTIES FIXTURES_REQUIRED oc_self_built)
        add_test(NAME selfhost.fixed_point.obj.o0
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --new "${CMAKE_CURRENT_BINARY_DIR}/oc-rebuilt${CMAKE_EXECUTABLE_SUFFIX}"
                --mode obj -O0 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.fixed_point.obj.o0 PROPERTIES FIXTURES_REQUIRED oc_rebuilt_built)
        add_test(NAME selfhost.fixed_point.obj.o1
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/selfhost/compare.py"
                --ref "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}"
                --new "${CMAKE_CURRENT_BINARY_DIR}/oc-rebuilt${CMAKE_EXECUTABLE_SUFFIX}"
                --mode obj -O1 "${CMAKE_CURRENT_SOURCE_DIR}/std" "${CMAKE_CURRENT_SOURCE_DIR}/examples"
                "${CMAKE_CURRENT_SOURCE_DIR}/bench" "${CMAKE_CURRENT_SOURCE_DIR}/compiler")
        set_tests_properties(selfhost.fixed_point.obj.o1 PROPERTIES FIXTURES_REQUIRED oc_rebuilt_built)
    endif()
endif()

# `oc-self`: the compiler written in Octopus, built by the `oc` above (not part of `all`;
# build it with `cmake --build <dir> --target oc_self`). Its version must match the project's.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/compiler/version.oct" OC_SELF_VERSION_LINE
    REGEX "^pub const VERSION: str = \"[^\"]*\"$")
string(REGEX REPLACE "^.*\"([^\"]*)\"$" "\\1" OC_SELF_VERSION "${OC_SELF_VERSION_LINE}")
if(NOT OC_SELF_VERSION STREQUAL PROJECT_VERSION)
    message(FATAL_ERROR "compiler/version.oct says '${OC_SELF_VERSION}' but the project version is "
        "'${PROJECT_VERSION}': update compiler/version.oct")
endif()
file(GLOB_RECURSE OC_SELF_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/compiler/*.oct" "${CMAKE_CURRENT_SOURCE_DIR}/std/*.oct")
set(OC_SELF_EXE "${CMAKE_CURRENT_BINARY_DIR}/oc-self${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(OUTPUT "${OC_SELF_EXE}"
    COMMAND oc -O1 -I "${CMAKE_CURRENT_SOURCE_DIR}" -o "${OC_SELF_EXE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/compiler/main.oct"
    DEPENDS oc ${OC_SELF_SOURCES}
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    COMMENT "Building oc-self from compiler/"
    VERBATIM)
add_custom_target(oc_self DEPENDS "${OC_SELF_EXE}")

# `oc-rebuilt`: the compiler built by the self-built compiler (`oc-self`), for fixed-point checks.
set(OC_REBUILT_EXE "${CMAKE_CURRENT_BINARY_DIR}/oc-rebuilt${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(OUTPUT "${OC_REBUILT_EXE}"
    COMMAND "${OC_SELF_EXE}" -O1 -I "${CMAKE_CURRENT_SOURCE_DIR}" -o "${OC_REBUILT_EXE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/compiler/main.oct"
    DEPENDS oc_self ${OC_SELF_SOURCES}
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    COMMENT "Building oc-rebuilt from compiler/ using oc-self"
    VERBATIM)
add_custom_target(oc_rebuilt DEPENDS "${OC_REBUILT_EXE}")

cmake_minimum_required(VERSION 3.20)
project(lukestackwalker VERSION 2.0.0 LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "Build type (Debug, Release, RelWithDebInfo, MinSizeRel)" FORCE)
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LUKESW_BUILD_TESTS "Build unit and integration tests" ON)

# The GUI is built on Linux; Windows builds the core, its sampler and the command line.
if(NOT WIN32)
# Configure libnativegui submodule (lean desktop GUI + FreeType/HarfBuzz)
set(NATIVEGUI_FREETYPE ON CACHE BOOL "" FORCE)
set(NATIVEGUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(NATIVEGUI_BUILD_INPUT OFF CACHE BOOL "" FORCE)
set(NATIVEGUI_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(NATIVEGUI_BUILD_TUI OFF CACHE BOOL "" FORCE)
set(NATIVEGUI_RENDERER OFF CACHE BOOL "" FORCE)
set(NATIVEGUI_GW_COMPAT OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/libnativegui)
# The options above are forced by name: one libnativegui renames or drops is
# ignored in silence. What they are for is checked instead.
if(NOT TARGET nativegui)
    message(FATAL_ERROR "libnativegui defines no target nativegui any more: update CMakeLists.txt")
endif()
foreach(module nui_input nui_cli nui_tui nui_rhi)
    if(TARGET ${module})
        message(FATAL_ERROR "libnativegui built ${module}, which an option NATIVEGUI_* above turns off: "
                            "it was renamed or dropped, update CMakeLists.txt")
    endif()
endforeach()
get_target_property(nativegui_links nativegui INTERFACE_LINK_LIBRARIES)
if(NOT nativegui_links MATCHES "Freetype")
    message(FATAL_ERROR "libnativegui does not draw text with FreeType: NATIVEGUI_FREETYPE was ignored, update CMakeLists.txt")
endif()
get_target_property(nativegui_definitions nativegui INTERFACE_COMPILE_DEFINITIONS)
if(nativegui_definitions MATCHES "NATIVEGUI_GW_COMPAT")
    message(FATAL_ERROR "libnativegui exports the old GW_* symbols: NATIVEGUI_GW_COMPAT was ignored, update CMakeLists.txt")
endif()
endif()

find_package(Threads REQUIRED)
if(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ELFUTILS REQUIRED IMPORTED_TARGET libdw libelf libdebuginfod)
    pkg_check_modules(GRAPHVIZ REQUIRED IMPORTED_TARGET libgvc libcgraph)
endif()
if(MSVC)
    add_compile_options(/utf-8 /permissive-)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()

# Zydis disassembler (bundled MIT-licensed C amalgamation)
add_library(zydis STATIC Zydis/Zydis.c)
target_include_directories(zydis PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Zydis)
target_compile_definitions(zydis PUBLIC ZYDIS_STATIC_BUILD ZYCORE_STATIC_BUILD)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(zydis PRIVATE -w)
endif()

# Core portable library (UTF-8 data model, .lsp/.lsd I/O, Zydis wrapper, Graphviz layout, XDG config)
add_library(lukesw_core STATIC
    src/core/base64.cpp
    src/core/profiler_settings.cpp
    src/core/sample_data.cpp
    src/core/disassembler.cpp
    src/core/app_config.cpp
    src/platform/sampler_backend.cpp
)
target_include_directories(lukesw_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lukesw_core PUBLIC zydis)
if(TARGET PkgConfig::GRAPHVIZ)
    target_sources(lukesw_core PRIVATE src/core/callgraph_layout.cpp)
    target_link_libraries(lukesw_core PUBLIC PkgConfig::GRAPHVIZ)
    target_compile_definitions(lukesw_core PUBLIC LUKESW_HAS_GRAPHVIZ)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lukesw_core PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
    target_compile_options(lukesw_core PRIVATE /W4)
endif()

# Windows profiling backend (SuspendThread + dbghelp)
if(WIN32)
    add_library(lukesw_windows STATIC
        src/platform/windows/suspend_sampler.cpp
        src/platform/windows/win32_util.cpp
    )
    target_link_libraries(lukesw_windows PUBLIC lukesw_core Threads::Threads dbghelp winmm)
    if(MSVC)
        target_compile_options(lukesw_windows PRIVATE /W4)
    endif()

    add_executable(lukesw-profiler src/cli/main_cli.cpp src/platform/windows/utf8.manifest)
    target_link_libraries(lukesw-profiler PRIVATE lukesw_windows)
    install(TARGETS lukesw-profiler RUNTIME DESTINATION bin)
endif()

# Linux profiling backend (perf_event_open + ptrace + libdwfl + libdebuginfod)
if(UNIX AND NOT APPLE)
    add_library(lukesw_linux STATIC
        src/platform/linux/procfs.cpp
        src/platform/linux/symbol_resolver.cpp
        src/platform/linux/perf_sampler.cpp
        src/platform/linux/ptrace_sampler.cpp
    )
    target_include_directories(lukesw_linux PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(lukesw_linux PUBLIC lukesw_core PkgConfig::ELFUTILS Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(lukesw_linux PRIVATE -Wall -Wextra)
    endif()

    add_executable(lukesw-profiler src/cli/main_cli.cpp)
    target_link_libraries(lukesw-profiler PRIVATE lukesw_linux)
    install(TARGETS lukesw-profiler RUNTIME DESTINATION bin)

    add_executable(lukesw-gui
        src/ui/main_gui.cpp
        src/ui/syntax_lexer.cpp
        src/ui/results_table.cpp
        src/ui/code_panel.cpp
        src/ui/callgraph_view.cpp
        src/ui/dialogs.cpp
    )
    target_link_libraries(lukesw-gui PRIVATE lukesw_linux nativegui)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(lukesw-gui PRIVATE -Wall -Wextra)
    endif()
    install(TARGETS lukesw-gui RUNTIME DESTINATION bin)
endif()

if(LUKESW_BUILD_TESTS)
    enable_testing()
    add_executable(test_core_io tests/test_core_io.cpp)
    target_link_libraries(test_core_io PRIVATE lukesw_core)
    add_test(NAME test_core_io COMMAND test_core_io)

    if(TARGET lukesw_windows)
        # Optimised as a program that ships is, with its .pdb.
        add_executable(test_sampler_target_win tests/test_sampler_target_win.cpp)
        target_link_libraries(test_sampler_target_win PRIVATE Threads::Threads)
        if(MSVC)
            target_compile_options(test_sampler_target_win PRIVATE /O2 /Ob0 /Zi)
            target_link_options(test_sampler_target_win PRIVATE /DEBUG /INCREMENTAL:NO)
        endif()
        # A 64-bit configuration compiles no 32-bit program: one configured with
        # -A Win32 (or the x86 tools) says here where it left its target.
        set(LUKESW_TEST_TARGET32 "" CACHE FILEPATH "test_sampler_target_win.exe of a 32-bit build, sampled by the 64-bit tests")
        add_executable(test_windows_sampler tests/test_windows_sampler.cpp src/platform/windows/utf8.manifest)
        target_link_libraries(test_windows_sampler PRIVATE lukesw_windows)
        target_compile_definitions(test_windows_sampler PRIVATE
            TEST_TARGET_BIN="$<TARGET_FILE:test_sampler_target_win>"
            TEST_TARGET32_BIN="${LUKESW_TEST_TARGET32}"
        )
        add_dependencies(test_windows_sampler test_sampler_target_win)
        add_test(NAME test_windows_sampler COMMAND test_windows_sampler)
    endif()

    if(TARGET lukesw_linux)
        add_executable(test_sampler_target tests/test_sampler_target.cpp)
        target_compile_options(test_sampler_target PRIVATE -g -O2 -fno-inline)
        target_link_libraries(test_sampler_target PRIVATE Threads::Threads)

        add_executable(test_linux_samplers tests/test_linux_samplers.cpp)
        target_link_libraries(test_linux_samplers PRIVATE lukesw_linux)
        target_compile_definitions(test_linux_samplers PRIVATE
            TEST_TARGET_BIN="$<TARGET_FILE:test_sampler_target>"
        )
        # An i386 target, when the C compiler builds one: -m32 without a C
        # library, so no 32-bit libraries are needed. Without it the test says
        # so and samples only the 64-bit target.
        set(target32 ${CMAKE_CURRENT_BINARY_DIR}/test_sampler_target32)
        set(target32_source ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sampler_target32.c)
        set(target32_flags -m32 -nostdlib -static -no-pie -fno-pie -ffreestanding -fno-stack-protector
                           -fasynchronous-unwind-tables -g -O1)
        execute_process(COMMAND ${CMAKE_C_COMPILER} ${target32_flags} -o ${CMAKE_CURRENT_BINARY_DIR}/m32-probe ${target32_source}
                        RESULT_VARIABLE m32_failed OUTPUT_QUIET ERROR_QUIET)
        if(m32_failed)
            message(STATUS "The C compiler builds no i386 program (-m32): the samplers are tested on 64-bit targets only")
            set(target32 "")
        else()
            add_custom_command(OUTPUT ${target32}
                               COMMAND ${CMAKE_C_COMPILER} ${target32_flags} -o ${target32} ${target32_source}
                               DEPENDS ${target32_source} VERBATIM)
            add_custom_target(build_test_sampler_target32 ALL DEPENDS ${target32})
            add_dependencies(test_linux_samplers build_test_sampler_target32)
        endif()
        target_compile_definitions(test_linux_samplers PRIVATE TEST_TARGET32_BIN="${target32}")
        add_test(NAME test_linux_samplers COMMAND test_linux_samplers)
        # Without perf or ptrace permissions (a clean chroot) the test says why and skips.
        set_tests_properties(test_linux_samplers PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()

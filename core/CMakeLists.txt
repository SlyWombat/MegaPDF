# The shared engine core as a standalone native library, for the platforms that
# consume it through P/Invoke: Windows (megapdf_core.dll) and macOS
# (libmegapdf_core.dylib), both behind MegaPDF.Core's IPdfEngine adapter (#38,
# ADR-003). Android and iOS do not use this file — they compile the same sources
# straight into their own binaries (see android/engine/src/main/cpp/CMakeLists.txt
# and ios/project.yml).
#
# Invoked by tools/build-core.ps1 (Windows) and tools/build-core.sh (macOS), which
# MegaPDF.Core.csproj runs when the artifact is missing or older than the sources.
cmake_minimum_required(VERSION 3.22)
# Must precede project(): the architectures are read when the toolchain is set up.
# Universal, like the pdfium prebuilt it links, so an x86_64 Mac build is not
# silently arm64-only.
if(CMAKE_HOST_APPLE)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "" FORCE)
endif()
project(megapdf_core CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Where PDFium comes from on Linux: the committed prebuilt, or another build's staging
# directory — a local tools/pdfium/build-pdfium.sh run, to test a patch before it is
# released (#120). Declared before the library so its headers can be used as well as its
# library.
# The directory is the host's architecture's (#871): tools/fetch-pdfium-linux.sh puts
# linux-x64 or linux-arm64 there by `uname -m`, and the core is built natively.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(MEGAPDF_LINUX_ARCH "linux-arm64")
else()
    set(MEGAPDF_LINUX_ARCH "linux-x64")
endif()
set(MEGAPDF_PDFIUM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../libs/pdfium/${MEGAPDF_LINUX_ARCH}" CACHE PATH
    "PDFium to link on Linux (include/, lib/, VERSION)")

option(MEGAPDF_CORE_TESTS "Build and register the core test target (#104)" OFF)
option(MEGAPDF_ASAN "AddressSanitizer for the core and its tests (GCC/Clang only)" OFF)
option(MEGAPDF_SHRINK_SURVEY "Build tools/shrink-survey (#6); needs libjpeg-turbo" OFF)

add_library(megapdf_core SHARED megapdf_core.cpp megapdf_structure.cpp megapdf_write_text.cpp megapdf_select.cpp megapdf_core.h
    megapdf_core_internal.h
    megapdf_letters.h megapdf_font_names.h)
# One header set for every platform: the prebuilts are all the same pdfium-binaries
# release (libs/pdfium/*/VERSION), and only the Android tree vendors the headers.
#
# Except when testing a patch before it is released (#120, #173): MEGAPDF_PDFIUM_DIR then
# points at a local build's staging directory, whose headers declare what the patch adds
# and the committed ones do not. Its include/ comes first so the build matches the library
# it links, and the committed headers stay as the fallback.
set(MEGAPDF_PDFIUM_INCLUDE "")
if(DEFINED MEGAPDF_PDFIUM_DIR AND EXISTS "${MEGAPDF_PDFIUM_DIR}/include/fpdfview.h")
    set(MEGAPDF_PDFIUM_INCLUDE ${MEGAPDF_PDFIUM_DIR}/include)
    message(STATUS "pdfium headers: ${MEGAPDF_PDFIUM_INCLUDE} (a local build, not the committed set)")
endif()
set(MEGAPDF_PDFIUM_HEADERS ${MEGAPDF_PDFIUM_INCLUDE} ${REPO}/libs/pdfium/android/include)
target_include_directories(megapdf_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${MEGAPDF_PDFIUM_HEADERS})

if(WIN32)
    # libs/pdfium/win-<arch> vendors only pdfium.dll: no import library. It is
    # generated here from the DLL's export table with the MSVC tools that live
    # next to the linker CMake found.
    #
    # The architecture is the compiler's, not the host's (#288): `-A ARM64` on an x64
    # machine cross-compiles, and must link, and ship beside, the ARM64 pdfium.dll.
    # Until #288 this always took win-x64, so the Store's ARM64 package carried two
    # x64 DLLs its ARM64 process could not load.
    if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "^(ARM64|arm64)$")
        set(MEGAPDF_WIN_ARCH arm64)
        set(MEGAPDF_LIB_MACHINE ARM64)
    elseif(CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "^(x64|X64|AMD64)$")
        set(MEGAPDF_WIN_ARCH x64)
        set(MEGAPDF_LIB_MACHINE X64)
    else()
        message(FATAL_ERROR "no pdfium.dll for the compiler architecture '${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}'")
    endif()
    set(PDFIUM_DLL ${REPO}/libs/pdfium/win-${MEGAPDF_WIN_ARCH}/pdfium.dll)
    if(NOT EXISTS ${PDFIUM_DLL})
        message(FATAL_ERROR "${PDFIUM_DLL} is missing (tools/pdfium/install-release.sh installs it)")
    endif()
    get_filename_component(MSVC_BIN "${CMAKE_LINKER}" DIRECTORY)
    find_program(DUMPBIN_EXE dumpbin HINTS ${MSVC_BIN} REQUIRED)
    find_program(LIB_EXE lib HINTS ${MSVC_BIN} REQUIRED)

    set(PDFIUM_DEF ${CMAKE_BINARY_DIR}/pdfium.def)
    set(PDFIUM_LIB ${CMAKE_BINARY_DIR}/pdfium.lib)
    if(NOT EXISTS ${PDFIUM_LIB} OR ${PDFIUM_DLL} IS_NEWER_THAN ${PDFIUM_LIB})
        execute_process(
            COMMAND ${DUMPBIN_EXE} /NOLOGO /EXPORTS ${PDFIUM_DLL}
            OUTPUT_VARIABLE exports RESULT_VARIABLE rc)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "dumpbin failed on ${PDFIUM_DLL}")
        endif()
        # Export-table rows look like: "   ordinal  hint  RVA  name"
        string(REGEX MATCHALL "\n +[0-9]+ +[0-9A-Fa-f]+ +[0-9A-Fa-f]+ +[A-Za-z_][A-Za-z0-9_]*" rows "${exports}")
        set(names "")
        foreach(row IN LISTS rows)
            string(REGEX REPLACE ".* ([A-Za-z_][A-Za-z0-9_]*)$" "\\1" name "${row}")
            list(APPEND names ${name})
        endforeach()
        list(LENGTH names count)
        if(count LESS 100)
            message(FATAL_ERROR "only ${count} exports parsed from pdfium.dll; the dumpbin format may have changed")
        endif()
        string(REPLACE ";" "\n  " body "${names}")
        file(WRITE ${PDFIUM_DEF} "LIBRARY pdfium\nEXPORTS\n  ${body}\n")
        execute_process(
            COMMAND ${LIB_EXE} /NOLOGO /DEF:${PDFIUM_DEF} /MACHINE:${MEGAPDF_LIB_MACHINE} /OUT:${PDFIUM_LIB}
            RESULT_VARIABLE rc OUTPUT_QUIET)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "lib.exe could not build the pdfium import library")
        endif()
        message(STATUS "pdfium import library (${MEGAPDF_LIB_MACHINE}): ${count} exports")
    endif()

    target_compile_definitions(megapdf_core PRIVATE MEGAPDF_CORE_BUILD)
    set(PDFIUM_LINK ${PDFIUM_LIB})
    set(PDFIUM_RUNTIME ${PDFIUM_DLL})
elseif(APPLE)
    # tools/fetch-pdfium-mac.sh puts the universal prebuilt here (gitignored).
    set(PDFIUM_MAC ${REPO}/libs/pdfium/mac-univ)
    if(NOT EXISTS ${PDFIUM_MAC}/lib/libpdfium.dylib)
        message(FATAL_ERROR "libs/pdfium/mac-univ is missing; run tools/fetch-pdfium-mac.sh first")
    endif()
    set(PDFIUM_LINK ${PDFIUM_MAC}/lib/libpdfium.dylib)
    set(PDFIUM_RUNTIME ${PDFIUM_LINK})
    # Both dylibs ship side by side in Contents/MacOS. Since chromium/8195 (#875) the
    # prebuilt's install name is "@rpath/libpdfium.dylib", which INSTALL_RPATH
    # "@loader_path" resolves to the copy beside us. Before it, the name was
    # "./libpdfium.dylib", which dyld would resolve against the working directory;
    # the -change below rewrites that older name and does nothing to the new one.
    set_target_properties(megapdf_core PROPERTIES
        INSTALL_RPATH "@loader_path"
        BUILD_WITH_INSTALL_RPATH TRUE
        MACOSX_RPATH TRUE)
    add_custom_command(TARGET megapdf_core POST_BUILD
        COMMAND install_name_tool -change ./libpdfium.dylib @loader_path/libpdfium.dylib $<TARGET_FILE:megapdf_core>
        COMMENT "pointing libmegapdf_core at the libpdfium.dylib beside it")
else()
    # Linux is the core test target's home (#104); no app ships from here.
    # MEGAPDF_PDFIUM_DIR points at another build's staging directory, such as a local
    # tools/pdfium/build-pdfium.sh run, to test a PDFium patch before it is released (#120).
    set(PDFIUM_LINUX ${MEGAPDF_PDFIUM_DIR})
    if(NOT EXISTS ${PDFIUM_LINUX}/lib/libpdfium.so)
        message(FATAL_ERROR "${MEGAPDF_PDFIUM_DIR} is missing (tools/fetch-pdfium-linux.sh fetches the pinned ${MEGAPDF_LINUX_ARCH} build)")
    endif()
    set(PDFIUM_LINK ${PDFIUM_LINUX}/lib/libpdfium.so)
    set(PDFIUM_RUNTIME ${PDFIUM_LINK})
    # BUILD_WITH_INSTALL_RPATH, as the macOS branch above does, and for the same reason:
    # without it CMake appends the directory of every absolute library it links to the
    # build rpath by itself, so what shipped was
    # "$ORIGIN:/wherever/this/was/built/libs/pdfium/linux-x64/lib" — the builder's own
    # filesystem layout, embedded in the binary every Linux package carries (found by
    # lintian, #158). Harmless where that path does not exist, which is every machine but
    # the one that built it; on a machine where it did exist it would load that libpdfium
    # ahead of the patched one beside the app, which is the single thing this runpath is
    # here to prevent. Nothing loads the core from the build tree without pdfium beside
    # it: the test binaries get their own copy (megapdf_pdfium_runtime, below) and every
    # consumer copies the two together.
    set_target_properties(megapdf_core PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH TRUE)
endif()

target_link_libraries(megapdf_core PRIVATE ${PDFIUM_LINK})

# How many MegaPDF patches the linked PDFium carries (tools/pdfium/patches, #119). The
# core tests expect a page rewrite to keep what each patch fixes, and nothing more.
get_filename_component(PDFIUM_LIB_DIR ${PDFIUM_RUNTIME} DIRECTORY)
if(WIN32)
    # pdfium.dll sits beside VERSION; the import library is generated in the build tree.
    set(PDFIUM_VERSION_FILE ${PDFIUM_LIB_DIR}/VERSION)
else()
    set(PDFIUM_VERSION_FILE ${PDFIUM_LIB_DIR}/../VERSION)
endif()
set(MEGAPDF_PDFIUM_PATCHES 0)
if(EXISTS ${PDFIUM_VERSION_FILE})
    file(STRINGS ${PDFIUM_VERSION_FILE} patch_line REGEX "^MEGAPDF_PATCHES=")
    if(patch_line)
        string(REGEX REPLACE "^MEGAPDF_PATCHES=" "" MEGAPDF_PDFIUM_PATCHES "${patch_line}")
    endif()
endif()
message(STATUS "pdfium: ${PDFIUM_LINK} (MegaPDF patches: ${MEGAPDF_PDFIUM_PATCHES})")
# The core itself reads this, not only its tests (#452): megapdf_pages_import/extract's
# field-hierarchy behaviour is only correct paired with the PDFium build that carries the
# patch fixing it, and the core is compiled fresh against whatever PDFium sits beside it at
# build time (never a vendored binary of its own, ADR-003), so the count belongs on
# megapdf_core proper wherever this file builds it -- the same value megapdf_core_tests
# already gets, below.
target_compile_definitions(megapdf_core PRIVATE MEGAPDF_PDFIUM_PATCHES=${MEGAPDF_PDFIUM_PATCHES})

if(MEGAPDF_ASAN AND NOT MSVC)
    target_compile_options(megapdf_core PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
    target_link_options(megapdf_core PRIVATE -fsanitize=address)
endif()

# ---------------------------------------------------------------------------
# megapdf-cli (#142, #355): a standalone native binary built with the core proper, not gated
# behind MEGAPDF_CORE_TESTS the way the test-only tools below are -- a fresh checkout with no
# test fixtures can still `cmake --build core/build/<rid> --target megapdf_cli`. Same
# $ORIGIN/@loader_path handling as megapdf_leakcheck/megapdf_structure_check below, but it links
# only megapdf_core: it calls no FPDF_* function directly, only megapdf_* entry points and
# PDFium's FPDF_ERR_* constants (header macros, not link symbols), so it needs no direct pdfium
# link -- only pdfium and megapdf_core beside it at runtime, exactly as every consumer of this
# library needs.
# ---------------------------------------------------------------------------
add_executable(megapdf_cli cli/megapdf_cli.cpp)
target_include_directories(megapdf_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${MEGAPDF_PDFIUM_HEADERS})
target_link_libraries(megapdf_cli PRIVATE megapdf_core)
set_target_properties(megapdf_cli PROPERTIES OUTPUT_NAME megapdf-cli)
if(MEGAPDF_ASAN AND NOT MSVC)
    target_compile_options(megapdf_cli PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
    target_link_options(megapdf_cli PRIVATE -fsanitize=address)
endif()

# pdfium beside megapdf-cli. One shared custom target for every binary that needs it (below,
# the test tools add themselves as dependents too) rather than a POST_BUILD per consumer: two
# POST_BUILD copies to the same destination raced on the macOS runner the one time this was
# tried that way (see the make_directory-first comment this target's original copy carried,
# kept below where the test tools now just depend on this one).
add_custom_target(megapdf_pdfium_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:megapdf_cli>
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFIUM_RUNTIME} $<TARGET_FILE_DIR:megapdf_cli>
    COMMENT "pdfium beside megapdf-cli")
add_dependencies(megapdf_cli megapdf_pdfium_runtime)
# BUILD_WITH_INSTALL_RPATH, for the reason megapdf_core sets it above: without it CMake
# appends the build tree's own library directories to the runpath alongside $ORIGIN
# (or @loader_path), which is exactly the builder's-own-filesystem-path bug #158's
# lintian pass caught on libmegapdf_core.so. megapdf_cli links megapdf_core as a CMake
# target, not a plain file, so it is just as exposed to that default behaviour.
if(APPLE)
    set_target_properties(megapdf_cli PROPERTIES
        BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path" BUILD_WITH_INSTALL_RPATH TRUE)
elseif(UNIX)
    set_target_properties(megapdf_cli PROPERTIES
        BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN" BUILD_WITH_INSTALL_RPATH TRUE)
endif()

# ---------------------------------------------------------------------------
# Test target (#104): the assertions the platform suites make, run against the
# implementation itself on every CI OS. Needs the generated fixtures and the
# #98 schematic; see .github/workflows/core-tests.yml for the invocation.
# ---------------------------------------------------------------------------
if(MEGAPDF_CORE_TESTS)
    enable_testing()
    set(MEGAPDF_FIXTURES_DIR "" CACHE PATH "Output directory of tools/gen_test_fixtures.py")
    set(MEGAPDF_SCHEMATIC "${REPO}/tests/MegaPDF.Core.Tests/Fixtures/microbit-v2-schematic.pdf"
        CACHE FILEPATH "The #98 search canary")
    if(MEGAPDF_FIXTURES_DIR STREQUAL "")
        message(FATAL_ERROR "MEGAPDF_CORE_TESTS needs -DMEGAPDF_FIXTURES_DIR=<dir written by tools/gen_test_fixtures.py>")
    endif()

    set(MEGAPDF_TEXT_EXPECTED "${CMAKE_CURRENT_SOURCE_DIR}/tests/expected/text_runs.txt" CACHE FILEPATH
        "The desktop engine's text runs and lines for every fixture, captured before #106 moved them into the core")
    set(MEGAPDF_STRUCTURE_EXPECTED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/expected/structure" CACHE PATH
        "Golden megapdf_structure_* block dumps, one per fixture (#353)")
    add_executable(megapdf_core_tests tests/core_tests.cpp)
    target_include_directories(megapdf_core_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${REPO}/tools/leakcheck
        ${MEGAPDF_PDFIUM_HEADERS})
    target_compile_definitions(megapdf_core_tests PRIVATE MEGAPDF_PDFIUM_PATCHES=${MEGAPDF_PDFIUM_PATCHES}
        # Committed encrypted fixtures (#131, tools/gen_security_fixtures.sh).
        "MEGAPDF_SECURITY_FIXTURES=\"${REPO}/tests/MegaPDF.Core.Tests/Fixtures/security\""
        # Committed real-font fixtures, e.g. the embedded subset font of #130.
        "MEGAPDF_REPO_FIXTURES=\"${REPO}/tests/MegaPDF.Core.Tests/Fixtures\"")
    target_link_libraries(megapdf_core_tests PRIVATE megapdf_core ${PDFIUM_LINK})
    if(MEGAPDF_ASAN AND NOT MSVC)
        target_compile_options(megapdf_core_tests PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
        target_link_options(megapdf_core_tests PRIVATE -fsanitize=address)
    endif()

    # The #173 leak checker: the same searches the core tests run, as a tool the corpus
    # battery drives (tools/leakcheck). Built with the tests so a change to one is a change
    # to both.
    add_executable(megapdf_leakcheck ${REPO}/tools/leakcheck/leakcheck.cpp)
    target_include_directories(megapdf_leakcheck PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${REPO}/tools/leakcheck
        ${MEGAPDF_PDFIUM_HEADERS})
    target_link_libraries(megapdf_leakcheck PRIVATE megapdf_core ${PDFIUM_LINK})
    if(APPLE)
        set_target_properties(megapdf_leakcheck PROPERTIES BUILD_RPATH "@loader_path")
        add_custom_command(TARGET megapdf_leakcheck POST_BUILD
            COMMAND install_name_tool -change ./libpdfium.dylib @loader_path/libpdfium.dylib $<TARGET_FILE:megapdf_leakcheck>)
    elseif(UNIX)
        set_target_properties(megapdf_leakcheck PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()

    # The #354 corpus structure-battery tool: contract 9 (#353) driven the same way
    # megapdf_leakcheck drives the redaction contract, so the checks the core tests make on
    # the structure fixtures are the checks the battery makes on the corpus. Built with the
    # tests for the same reason leakcheck is: a change to one is a change to both.
    add_executable(megapdf_structure_check ${REPO}/tools/structure-check/structure_check.cpp)
    target_include_directories(megapdf_structure_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${MEGAPDF_PDFIUM_HEADERS})
    target_link_libraries(megapdf_structure_check PRIVATE megapdf_core ${PDFIUM_LINK})
    if(APPLE)
        set_target_properties(megapdf_structure_check PROPERTIES BUILD_RPATH "@loader_path")
        add_custom_command(TARGET megapdf_structure_check POST_BUILD
            COMMAND install_name_tool -change ./libpdfium.dylib @loader_path/libpdfium.dylib $<TARGET_FILE:megapdf_structure_check>)
    elseif(UNIX)
        set_target_properties(megapdf_structure_check PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()

    # pdfium beside the binaries, and each binary looking beside itself. megapdf_pdfium_runtime
    # (defined above, beside the megapdf_cli target: every binary here builds to the same
    # directory, so one copy serves all of them) is its own target rather than a POST_BUILD on
    # each consumer because two POST_BUILD copies to the same destination raced on the macOS
    # runner once, and one failed with "No such file or directory" against a file that was
    # plainly there. That target's own make_directory-first comment (#220) explains why the
    # directory has to be created before the copy on a multi-config generator.
    add_dependencies(megapdf_core_tests megapdf_pdfium_runtime)
    add_dependencies(megapdf_leakcheck megapdf_pdfium_runtime)
    add_dependencies(megapdf_structure_check megapdf_pdfium_runtime)
    if(APPLE)
        set_target_properties(megapdf_core_tests PROPERTIES BUILD_RPATH "@loader_path")
        add_custom_command(TARGET megapdf_core_tests POST_BUILD
            COMMAND install_name_tool -change ./libpdfium.dylib @loader_path/libpdfium.dylib $<TARGET_FILE:megapdf_core_tests>)
    elseif(UNIX)
        set_target_properties(megapdf_core_tests PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()

    add_dependencies(megapdf_core_tests megapdf_cli)
    add_test(NAME core
        COMMAND megapdf_core_tests ${MEGAPDF_FIXTURES_DIR} ${MEGAPDF_SCHEMATIC} ${MEGAPDF_TEXT_EXPECTED}
            ${MEGAPDF_STRUCTURE_EXPECTED_DIR} $<TARGET_FILE:megapdf_cli>
        WORKING_DIRECTORY $<TARGET_FILE_DIR:megapdf_core_tests>)
endif()

# The #6 shrink-for-email measurement tool: what shrink does to real documents and what the
# candidate bilevel / grey / transparency rules would do instead. A measuring tool only; built on
# request because it needs libjpeg-turbo, which nothing else in the core does.
if(MEGAPDF_SHRINK_SURVEY)
    find_package(JPEG REQUIRED)
    add_executable(megapdf_shrink_survey ${REPO}/tools/shrink-survey/shrink_survey.cpp)
    target_include_directories(megapdf_shrink_survey PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${MEGAPDF_PDFIUM_HEADERS})
    target_link_libraries(megapdf_shrink_survey PRIVATE megapdf_core ${PDFIUM_LINK} JPEG::JPEG)
    add_dependencies(megapdf_shrink_survey megapdf_pdfium_runtime)
    if(APPLE)
        set_target_properties(megapdf_shrink_survey PROPERTIES BUILD_RPATH "@loader_path")
        add_custom_command(TARGET megapdf_shrink_survey POST_BUILD
            COMMAND install_name_tool -change ./libpdfium.dylib @loader_path/libpdfium.dylib $<TARGET_FILE:megapdf_shrink_survey>)
    elseif(UNIX)
        set_target_properties(megapdf_shrink_survey PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
endif()

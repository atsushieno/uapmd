cmake_minimum_required(VERSION 3.28)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
get_filename_component(_UAPMD_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}" REALPATH)
get_filename_component(UAPMD_REPO_ROOT "${_UAPMD_SOURCE_DIR}" DIRECTORY)
set(UAPMD_FLATPAK_DIR "${UAPMD_REPO_ROOT}/flatpak")
set(UAPMD_EXTERNAL_DIR "${UAPMD_REPO_ROOT}/external")
set(UAPMD_RESOURCES_DIR "${UAPMD_REPO_ROOT}/resources")
set(UAPMD_CMAKE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

#### Build options ####

option(UAPMD_ENABLE_WINMIDI "Enable Windows MIDI Services backend integration (Windows only)" ${WIN32})
option(UAPMD_CPPTRACE_DWARF_DEFAULT "Enable Windows MIDI Services backend integration (Windows only)" OFF)
option(UAPMD_TARGET_WASM "Build the WebAssembly variant of uapmd-app (requires emcmake/emscripten)" OFF)
option(UAPMD_ENABLE_ASAN "Enable AddressSanitizer (MSVC: /fsanitize=address, GCC/Clang: -fsanitize=address)" OFF)
option(UAPMD_DEMUCS_USE_OPENBLAS "Build Demucs (demucs.cpp) against OpenBLAS via CPM (requires UAPMD_ENABLE_DEMUCS_CPP)" OFF)
# Declared here rather than next to add_subdirectory(tests): uapmd-mir reads it and
# is added well before that point.
option(UAPMD_BUILD_TESTS "Build uapmd tests" ON)
option(UAPMD_ENABLE_AUGENE2 "Build the Augene2 MML integration addin (requires Java at build time)" OFF)

# librosa.cpp is ISC, but fetches Eigen (MPL-2.0) as a submodule, so it is opt-in for the
# same reason as UAPMD_ENABLE_DEMUCS_CPP. It stands on its own rather than following
# UAPMD_ENABLE_MIR: the analysis addins require librosa.cpp, but librosa.cpp is usable
# without them.
option(UAPMD_ENABLE_LIBROSA_CPP "Build against librosa.cpp (ISC, fetches MPL-2.0 Eigen)" OFF)

# The MIR analysis results are not trustworthy yet (see docs/uapmd-mir/MIR_FEATURES.md),
# so those addins are opt-in. They run on librosa.cpp and therefore require
# UAPMD_ENABLE_LIBROSA_CPP; UAPMD_ENABLE_LIBSONARE selects the second backend within them
# and has no effect on its own. The uapmd-mir addin library is always built regardless: it
# also carries the pitch transcription addin, which needs neither librosa.cpp nor
# libsonare. The BS-Roformer stem separation addin in the same directory is always built
# too, so uapmd-mir is added unconditionally and gates the analysis half internally.
option(UAPMD_ENABLE_MIR "Build the music-analysis addins in uapmd-mir (tempo, meter, chords)" OFF)
option(UAPMD_ENABLE_AUDIOCPP "Build the desktop Beat This! addin (external audio.cpp CLI, downloads MIT model)" OFF)
if(UAPMD_ENABLE_AUDIOCPP AND (EMSCRIPTEN OR ANDROID OR IOS OR UAPMD_TARGET_WASM))
    message(FATAL_ERROR "UAPMD_ENABLE_AUDIOCPP requires a desktop host with child process support")
endif()
option(UAPMD_ENABLE_LIBSONARE "Build the libsonare MIR backend (requires UAPMD_ENABLE_MIR)" ON)

# ysfx is Apache-2.0, so it belongs with the other Apache-2.0 opt-ins rather than in a
# default build: with this off nothing fetches ysfx and no JSFX code is built at all.
# The EEL2 and WDL sources it carries are zlib-licensed.
#
# iOS and the web run EEL2's interpreter rather than its JIT (see UAPMD_JSFX_PORTABLE in
# the module); Android and desktop use the JIT.
option(UAPMD_ENABLE_JSFX "Build the JSFX plugin format (Apache-2.0 ysfx, zlib-licensed WDL/EEL2)" OFF)

# demucs.cpp is MIT, but it vendors Eigen, which is MPL-2.0 -- a third licence category
# beside the MIT/ISC default build and the Apache-2.0 opt-ins, so a default build carries
# neither. BS-Roformer runs on GGML (MIT) and stays unconditional, so stem separation is
# still available with this option off.
option(UAPMD_ENABLE_DEMUCS_CPP "Build the Demucs stem separation addin (demucs.cpp, vendors MPL-2.0 Eigen)" OFF)

# Basic Pitch is Apache-2.0, including its model weights, so it follows the same opt-out
# shape as libsonare and ARA rather than being unconditional -- except that it defaults OFF,
# because a build that enables it downloads the model at configure time and embeds it in the
# binary, which is a redistribution decision rather than just a build one. Nothing
# Apache-licensed is committed to this repository.
option(UAPMD_ENABLE_BASIC_PITCH "Build the Basic Pitch polyphonic transcription addin (Apache-2.0, downloads model weights)" OFF)

# DrumScript is Apache-2.0 like Basic Pitch, but nothing is downloaded or embedded: its
# classifier is tuned thresholds rather than model weights, so enabling it is a build
# decision only. It needs librosa.cpp for the spectral features.
option(UAPMD_ENABLE_DRUMSCRIPT "Build the DrumScript drum transcription addin (Apache-2.0, requires UAPMD_ENABLE_LIBROSA_CPP)" OFF)

# Keep the slow DSP-heavy paths usable in Debug builds by default, but allow source builders
# to opt back into full Debug codegen when they need to inspect those features specifically.
option(UAPMD_ENABLE_HEAVY_AUDIO_FEATURE_DEBUG
        "Build Demucs and Signalsmith-Stretch code with debug settings in Debug configs"
        OFF)

if((UAPMD_TARGET_WASM OR EMSCRIPTEN) AND UAPMD_DEMUCS_USE_OPENBLAS)
    message(WARNING "UAPMD_DEMUCS_USE_OPENBLAS is not supported for WASM builds; disabling.")
    set(UAPMD_DEMUCS_USE_OPENBLAS OFF CACHE BOOL "Build Demucs (demucs.cpp) against OpenBLAS via CPM (requires UAPMD_ENABLE_DEMUCS_CPP)" FORCE)
endif()

#### end of section ####

set(UAPMD_VERSION "0.7.0" CACHE STRING "UAPMD version for packaging")

if (UNIX) # N/A on Windows
set(_UAPMD_CPPTRACE_DWARF_DEFAULT ${UAPMD_CPPTRACE_DWARF_DEFAULT})
endif()
if(ANDROID OR IOS)
    set(_UAPMD_CPPTRACE_DWARF_DEFAULT OFF)
endif()
option(UAPMD_ENABLE_CPPTRACE_DWARF_SUPPORT "Enable cpptrace stack traces resolved via libdwarf" ${_UAPMD_CPPTRACE_DWARF_DEFAULT})
if(UAPMD_TARGET_WASM AND NOT EMSCRIPTEN)
    message(FATAL_ERROR "UAPMD_TARGET_WASM=ON requires configuring with the Emscripten toolchain (use emcmake cmake).")
endif()

# Derived here (rather than only inside tools/uapmd-app) so that subdirectories processed
# before uapmd-app, such as uapmd-app-model, can also branch on it correctly.
set(UAPMD_BUILDING_WASM OFF)
if(UAPMD_TARGET_WASM)
    set(UAPMD_BUILDING_WASM ON)
endif()
if(EMSCRIPTEN)
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
endif()
set(UAPMD_WINMIDI_HEADERS_ARCHIVE "${UAPMD_EXTERNAL_DIR}/Microsoft.Windows.Devices.Midi2.1.0.14-rc.1.209.nupkg"
        CACHE FILEPATH "Path to the Windows MIDI Services header package used by libremidi")

# wow, that's stupid... https://stackoverflow.com/questions/5004858/why-is-stdmin-failing-when-windows-h-is-included
if (MSVC OR WIN32)
add_compile_definitions(NOMINMAX)
endif()

include(FetchContent)
include(cmake/CPM.cmake)
include(cmake/UapmdHeavyAudioFeature.cmake)

include(GNUInstallDirs)
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME uapmd)

set(LIBREMIDI_HEADER_ONLY ON CACHE BOOL "Build libremidi as header-only" FORCE)
if(EMSCRIPTEN)
    add_compile_definitions(EMSCRIPTEN)
    add_compile_definitions(LIBLOCATE_DISABLE_DLOPEN)
    set(WITH_RUNTIME_CPU_DETECTION OFF CACHE BOOL "Disable zlib-ng SIMD dispatch for Emscripten" FORCE)
    # Required for SharedArrayBuffer / pthreads / AudioWorklet.
    # -pthread must be a compile-time flag so every TU gets atomics + bulk-memory
    # codegen AND the linker selects the *-mt.a sysroot library variants.
    add_compile_options(-pthread)
endif()

set(UAPMD_ENABLE_CPPTRACE ON)
if(EMSCRIPTEN OR IOS)
    set(UAPMD_ENABLE_CPPTRACE OFF)
endif()
if(UAPMD_ENABLE_CPPTRACE)
    add_compile_definitions(UAPMD_HAS_CPPTRACE=1)
else()
    add_compile_definitions(UAPMD_HAS_CPPTRACE=0)
endif()
if(MSVC)
    # MSVC debug flags: /Zi for debug info, /Od for no optimization
    # Note: /Zi is required (not /ZI) when ASAN is enabled. /RTC1 must be absent (it conflicts with ASAN).
    set(CMAKE_CXX_FLAGS_DEBUG "/Zi /Od" CACHE STRING "" FORCE)
    set(CMAKE_C_FLAGS_DEBUG "/Zi /Od" CACHE STRING "" FORCE)
    # Set the MSVC runtime library consistently for all targets (including dependencies).
    # Without this, cmake leaves <RuntimeLibrary> empty in vcxproj files which causes CRT
    # mismatches: zlib-ng is compiled with /MDd but midicci/umppi default to /MT, making
    # the linker unable to resolve __imp__wassert from static CRT libraries.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "" FORCE)
else()
    # we do not mess platforms that works totally well
endif()

if(UAPMD_ENABLE_ASAN)
    if(MSVC)
        add_compile_options(/fsanitize=address)
        # MSVC auto-links the ASAN runtime; no separate add_link_options needed.
        # The ASAN DLL (clang_rt.asan_dynamic-x86_64.dll / clang_rt.asan_dbg_dynamic-x86_64.dll)
        # must be on PATH or copied next to the executable at runtime.
        # Find it under: %VSINSTALLDIR%\VC\Tools\MSVC\<ver>\bin\Hostx64\x64\
    else()
        add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address)
    endif()
    message(STATUS "AddressSanitizer enabled")
endif()
set(CMAKE_COMPILE_WARNING_AS_ERROR OFF) # I don't approve GoogleTest warnaserror

# Dependencies must use EXCLUDE_FROM_ALL YES in CPMAddPackage so their install
# rules (including nested dependencies) stay out of the uapmd installation.
# CPM expects an explicit value; a bare EXCLUDE_FROM_ALL does not enable it.

if(UAPMD_ENABLE_CPPTRACE)
    set(_UAPMD_CPPTRACE_OPTIONS)
    if(UAPMD_ENABLE_CPPTRACE_DWARF_SUPPORT)
        message("WARNING: enabling DWARF support somehow results in bringing in extraneous installation files")
        list(APPEND _UAPMD_CPPTRACE_OPTIONS
                "CPPTRACE_GET_SYMBOLS_WITH_LIBDWARF ON"
                "CPPTRACE_DEMANGLE_WITH_CXXABI ON")
    endif()
    if(EMSCRIPTEN)
        list(APPEND _UAPMD_CPPTRACE_OPTIONS
                "CPPTRACE_UNWIND_WITH_NOTHING ON"
                "CPPTRACE_DISABLE_SIGNAL_HANDLERS ON")
    endif()
    CPMAddPackage(
            NAME           cpptrace
            GIT_TAG        v1.0.4
            GIT_REPOSITORY https://github.com/jeremy-rifkin/cpptrace.git
            EXCLUDE_FROM_ALL YES
            OPTIONS        ${_UAPMD_CPPTRACE_OPTIONS}
    )
    if(EMSCRIPTEN)
        set_property(TARGET cpptrace-lib PROPERTY CXX_SCAN_FOR_MODULES OFF)
    endif()

    # Force a static build of cpptrace regardless of parent defaults
    set(BUILD_SHARED_LIBS OFF)
endif()

CPMAddPackage(
        NAME           readerwriterqueue
        GIT_TAG        v1.0.7
        GIT_REPOSITORY https://github.com/cameron314/readerwriterqueue
        EXCLUDE_FROM_ALL YES
)

CPMAddPackage(
        NAME            choc
        GIT_TAG         1857a38
        GIT_REPOSITORY  https://github.com/Tracktion/choc
        DOWNLOAD_ONLY YES
)

set(UAPMD_ENABLE_CPPLOCATE ON)
if(ANDROID OR EMSCRIPTEN OR IOS)
    set(UAPMD_ENABLE_CPPLOCATE OFF)
endif()
set(cpplocate_LIBRARIES "")

if (UAPMD_ENABLE_CPPLOCATE)
    CPMAddPackage(cpplocate
            NAME           cpplocate
            GIT_TAG        b796990d8df747758dbd6217b6315b7bdbb0c27e
            GIT_REPOSITORY https://github.com/cginternals/cpplocate
            EXCLUDE_FROM_ALL YES
    )
    set (cpplocate_LIBRARIES cpplocate::cpplocate)
endif ()

if(UAPMD_ENABLE_CPPLOCATE)
    # Force static build for cpplocate
    set(_UAPMD_OLD_BUILD_SHARED_LIBS_CPPL "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF)
    # Restore previous BUILD_SHARED_LIBS setting
    if(DEFINED _UAPMD_OLD_BUILD_SHARED_LIBS_CPPL AND NOT "${_UAPMD_OLD_BUILD_SHARED_LIBS_CPPL}" STREQUAL "")
        set(BUILD_SHARED_LIBS "${_UAPMD_OLD_BUILD_SHARED_LIBS_CPPL}")
    else()
        unset(BUILD_SHARED_LIBS)
    endif()
endif()

# Ensure we use a static build of midicci regardless of parent defaults
set(_UAPMD_OLD_BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
CPMAddPackage(midicci
        NAME            midicci
        GIT_TAG         0.4.0
        GIT_REPOSITORY  https://github.com/atsushieno/midicci
        OPTIONS         "MIDICCI_SKIP_TOOLS ON" "BUILD_TESTS OFF" "BUILD_EXAMPLES OFF"
        EXCLUDE_FROM_ALL YES
)

# Restore previous BUILD_SHARED_LIBS setting
if(DEFINED _UAPMD_OLD_BUILD_SHARED_LIBS AND NOT "${_UAPMD_OLD_BUILD_SHARED_LIBS}" STREQUAL "")
    set(BUILD_SHARED_LIBS "${_UAPMD_OLD_BUILD_SHARED_LIBS}")
else()
    unset(BUILD_SHARED_LIBS)
endif()
if(MSVC)
    # midicci's CMakeLists.txt overrides CMAKE_CXX_FLAGS_DEBUG in its own scope,
    # stripping /MDd from the compile flags. This causes umppi.dll and midicci.dll
    # to link the static CRT (/MT), conflicting with zlib-ng which was compiled
    # with the dynamic debug CRT (/MDd). Explicitly set MSVC_RUNTIME_LIBRARY on
    # the midicci and umppi targets to ensure they use the same CRT as zlib-ng.
    foreach(_midicci_target midicci midicci_static umppi umppi_static)
        if(TARGET ${_midicci_target})
            set_target_properties(${_midicci_target} PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        endif()
    endforeach()
endif()
if(EMSCRIPTEN)
    if(TARGET umppi_static)
        set_target_properties(umppi_static PROPERTIES OUTPUT_NAME umppi_static)
    endif()
    if(TARGET midicci_static)
        set_target_properties(midicci_static PROPERTIES OUTPUT_NAME midicci_static)
    endif()
endif()

CPMAddPackage(
        NAME portable-file-dialogs
        GIT_TAG c12ea8c
        GIT_REPOSITORY https://github.com/samhocevar/portable-file-dialogs
        DOWNLOAD_ONLY YES
)

if(ANDROID)
    CPMAddPackage(
            NAME jmi
            GIT_TAG 7ef486e71ef2f34467775a5e3d05a7b5767c0547
            GIT_REPOSITORY https://github.com/wang-bin/JMI
            DOWNLOAD_ONLY YES
    )
endif()

CPMAddPackage(
        NAME           concurrentqueue
        GIT_TAG        2f09da73d22a47dc8a89cdd4fc4c3bfae07f4284
        GIT_REPOSITORY https://github.com/cameron314/concurrentqueue.git
        DOWNLOAD_ONLY YES
)

CPMAddPackage(
        NAME           miniaudio
        GIT_TAG        0.11.25
        GIT_REPOSITORY https://github.com/mackron/miniaudio
        DOWNLOAD_ONLY YES
)

#add_compile_options("-fsanitize=address")
#link_libraries("-fsanitize=address")
#add_link_options(-fPIC)

# The ARA SDK is Apache-2.0, so it is opt-in like every other Apache-2.0 dependency here.
# The guards below exclude WebAssembly regardless of this option: ARA_API rejects wasm32,
# having no ABI packing/alignment definition for that architecture.
option(UAPMD_ENABLE_ARA "Build the optional ARA host integration (Apache-2.0)" OFF)
if(UAPMD_ENABLE_ARA AND NOT UAPMD_BUILDING_WASM AND NOT EMSCRIPTEN)
    CPMAddPackage(
            NAME           ARA_SDK
            GIT_REPOSITORY https://github.com/Celemony/ARA_SDK.git
            GIT_TAG        releases/2.3.0
            DOWNLOAD_ONLY  YES
    )

    add_library(uapmd-ara-api INTERFACE)
    add_library(uapmd::ara-api ALIAS uapmd-ara-api)
    target_compile_definitions(uapmd-ara-api INTERFACE UAPMD_HAS_ARA=1)
    target_include_directories(uapmd-ara-api INTERFACE
            "${CMAKE_CURRENT_SOURCE_DIR}/uapmd-ara/include"
            "${ARA_SDK_SOURCE_DIR}"
            "${ARA_SDK_SOURCE_DIR}/ARA_API"
    )
endif()

add_subdirectory(remidy)
add_subdirectory(remidy-gui)
add_subdirectory(uapmd-addin-core)
add_subdirectory(uapmd-plugin-hosting)
if(UAPMD_ENABLE_JSFX)
    add_subdirectory(uapmd-format-jsfx)
endif()
add_subdirectory(uapmd-midi-service)
add_subdirectory(uapmd-graph)
add_subdirectory(uapmd-file)
add_subdirectory(uapmd-data)
add_subdirectory(uapmd-engine)
add_subdirectory(uapmd-mir)
if(UAPMD_ENABLE_ARA AND NOT UAPMD_BUILDING_WASM AND NOT EMSCRIPTEN)
    add_subdirectory(uapmd-ara)
endif()
if(EMSCRIPTEN AND TARGET liblocate)
    target_compile_definitions(liblocate PRIVATE LIBLOCATE_DISABLE_DLOPEN)
endif()

add_subdirectory(tools)

# Tests
if (NOT ANDROID)
if(UAPMD_BUILD_TESTS)
    add_subdirectory(tests)
endif()
endif()


# INSTALL AND UNINSTALL targets
if (NOT ANDROID)

# Provide an 'uninstall' target using the install manifest
if(NOT TARGET uninstall)
    configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmake_uninstall.cmake.in
            ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake
            IMMEDIATE @ONLY)
    add_custom_target(uninstall
            COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake
            COMMENT "Uninstalling files from install manifest")
endif()

# Install public headers and in-tree libraries only
set(_UAPMD_PUBLIC_INCLUDE_SUBDIRS
        remidy
        remidy-gui
        uapmd-addin-core
        uapmd-plugin-hosting
        uapmd-midi-service
        uapmd-graph
        uapmd-data
        uapmd-engine
        uapmd-file)

foreach(_subdir IN LISTS _UAPMD_PUBLIC_INCLUDE_SUBDIRS)
    set(_include_dir "${CMAKE_CURRENT_SOURCE_DIR}/${_subdir}/include")
    if(EXISTS "${_include_dir}")
        set(_install_patterns)
        if(_subdir STREQUAL "remidy-gui")
            list(APPEND _install_patterns
                    PATTERN "remidy-gui/outdated" EXCLUDE
                    PATTERN "remidy-gui/outdated/*" EXCLUDE)
        endif()
        install(DIRECTORY "${_include_dir}/"
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
                COMPONENT uapmd
                ${_install_patterns})
    else()
        message(WARNING "Skipping install of '${_include_dir}' because it does not exist")
    endif()
endforeach()

install(TARGETS
        remidy
        uapmd-addin-core
        uapmd-plugin-hosting
        remidy-gui
        uapmd-midi-service
        uapmd-engine
        uapmd-data
        uapmd-file
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        COMPONENT uapmd)

# Install desktop file, icon, and AppStream metadata (Linux only)
if(UNIX AND NOT APPLE)
    install(FILES "${UAPMD_FLATPAK_DIR}/dev.atsushieno.uapmd.desktop"
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications
            COMPONENT uapmd)
    install(FILES "${UAPMD_FLATPAK_DIR}/dev.atsushieno.uapmd.metainfo.xml"
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/metainfo
            COMPONENT uapmd)
    install(FILES "${UAPMD_FLATPAK_DIR}/dev.atsushieno.uapmd.svg"
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps
            COMPONENT uapmd)
endif()

# -----------------
# CPack
# -----------------
set(CPACK_PACKAGE_NAME "uapmd")
set(CPACK_PACKAGE_VENDOR "uapmd")
set(CPACK_PACKAGE_CONTACT "uapmd maintainers")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Ubiquitous Audio Plugin MIDI Device tools and libraries")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/atsushieno/uapmd")

# Install under /usr in packages regardless of CMAKE_INSTALL_PREFIX on Linux
if(UNIX AND NOT APPLE)
    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
endif()

# Generators per platform
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
    find_program(UAPMD_MAKENSIS_EXECUTABLE NAMES makensis)
    if(UAPMD_MAKENSIS_EXECUTABLE)
        # Produce a Windows installer when NSIS is available
        set(CPACK_GENERATOR "${CPACK_GENERATOR};NSIS")
        set(CPACK_NSIS_DISPLAY_NAME "Ubiquitous Audio Plugin MIDI Device")
        set(CPACK_NSIS_PACKAGE_NAME "${CPACK_PACKAGE_NAME}")
        set(CPACK_NSIS_CONTACT "${CPACK_PACKAGE_CONTACT}")
        set(CPACK_NSIS_HELP_LINK "${CPACK_PACKAGE_HOMEPAGE_URL}")
        set(CPACK_NSIS_URL_INFO_ABOUT "${CPACK_PACKAGE_HOMEPAGE_URL}")
        set(CPACK_NSIS_MODIFY_PATH OFF)
    endif()
elseif(APPLE)
    set(CPACK_GENERATOR "DragNDrop")
    set(CPACK_DMG_VOLUME_NAME "UAPMD_${CPACK_PACKAGE_VERSION}")
    set(CPACK_DMG_SLA_USE_RESOURCE_FILE OFF)
    set(CPACK_DMG_DISABLE_APPLICATIONS_SYMLINK OFF)
    # GitHub's macOS 15 runners can no longer build HFS+ DMGs reliably, so switch to APFS.
    set(CPACK_DMG_FILESYSTEM "APFS")
else()
    # Linux still gets our usual native managers plus a tarball
    set(CPACK_GENERATOR "DEB;RPM;TXZ")
endif()

# Debian-specific
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
set(CPACK_DEBIAN_PACKAGE_SECTION "sound")
set(CPACK_DEBIAN_FILE_NAME "DEB-DEFAULT")

# RPM-specific
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_GROUP "Applications/Multimedia")
set(CPACK_RPM_FILE_NAME "RPM-DEFAULT")

# Common metadata
set(CPACK_PACKAGE_VERSION "${UAPMD_VERSION}")

# Package components per-platform; DMG should only contain the app bundle
if(APPLE)
    set(CPACK_COMPONENTS_ALL uapmd_app)
    set(CPACK_COMPONENT_UAPMD_APP_DISPLAY_NAME "uapmd app bundle")
    set(CPACK_COMPONENT_UAPMD_APP_DESCRIPTION "UAPMD macOS desktop application bundle")
else()
    set(CPACK_COMPONENTS_ALL uapmd)
    set(CPACK_COMPONENT_UAPMD_DISPLAY_NAME "uapmd")
    set(CPACK_COMPONENT_UAPMD_DESCRIPTION "UAPMD tools, libraries, and headers")
endif()

include(CPack)

# -----------------
# Arch Linux helper
# -----------------
set(PACKAGING_ARCH_DIR "${CMAKE_BINARY_DIR}/packaging/arch")
file(MAKE_DIRECTORY "${PACKAGING_ARCH_DIR}")
configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/PKGBUILD.in
        ${PACKAGING_ARCH_DIR}/PKGBUILD
        @ONLY)
add_custom_target(package-arch-uapmd
        COMMAND ${CMAKE_COMMAND} -E echo "PKGBUILD generated at: ${PACKAGING_ARCH_DIR}/PKGBUILD"
        WORKING_DIRECTORY ${PACKAGING_ARCH_DIR}
        COMMENT "Generate Arch Linux PKGBUILD (use makepkg to build)")

endif (NOT ANDROID)

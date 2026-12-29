cmake_minimum_required(VERSION 3.22)

if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(POLICY CMP0184)
    cmake_policy(SET CMP0184 NEW)
endif()

# Keep all MSVC targets, including fetched subprojects like Jolt, on the DLL CRT (/MD, /MDd)
# so they match the rest of the editor build and imported Windows dependencies.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# Static libs linked into PhasmaEditorModule need PIC on ELF targets.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
project(PhasmaEngine C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
message(STATUS "PhasmaEngine = ${CMAKE_CURRENT_SOURCE_DIR}")

if(MSVC)
    # /MP enables multi-threaded compilation *within* each cl.exe invocation.
    # The build system (Ninja/MSBuild) already launches parallel jobs, so keep
    # /MP low to avoid N_jobs × N_threads memory explosion with large PCHs.
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /MP4")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /MP4")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /Oi /permissive-")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /Oi /permissive-")
    # Add /bigobj to avoid MSVC "number of sections exceeded" (C1128) for large translation units
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /bigobj")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /bigobj")
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/Debug")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/Release")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/MinSizeRel")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/RelWithDebInfo")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/Debug")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/Release")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/MinSizeRel")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/RelWithDebInfo")

set(PE_LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/Libs")
set(PE_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/third_party")
set(PE_SHARED_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/third_party")
set(PE_EDITOR_THIRD_PARTY_DIR "${PE_SHARED_THIRD_PARTY_DIR}")
set(PE_RUNTIME_ASSETS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/RuntimeAssets")
set(PE_EDITOR_ASSETS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/EditorAssets")
# Default project used to pin a fresh dev build (PhasmaProjects/ is a sibling repo). Only seeds
# the build-tree phasma_settings.json when none exists; user content is never copied into the build.
get_filename_component(PE_SAMPLE_PROJECT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../PhasmaProjects/Sample" ABSOLUTE)

# Bundled super-minimal default project, copied into the build tree so the launcher always
# has a valid, launchable project to open even when the sibling PhasmaProjects/ repo is absent.
set(PE_DEFAULT_PROJECT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/DefaultProject")

set(PE_DESKTOP_TARGETS_DEFAULT ON)
set(PE_RUNTIME_SHADER_COMPILER_DEFAULT ON)
set(PE_ASSIMP_DEFAULT ON)
set(PE_TLS_DEFAULT ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(PE_DESKTOP_TARGETS_DEFAULT OFF)
    set(PE_RUNTIME_SHADER_COMPILER_DEFAULT OFF)
    set(PE_ASSIMP_DEFAULT OFF)
endif()

# Browser build: WebGPU RHI backend, single-threaded, SDL2 and WebGPU from Emscripten ports
# (docs/wiki/superpowers/specs/2026-11-06-webgpu-rhi-backend-design.md).
set(PE_WEB OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(PE_WEB ON)
    set(PE_DESKTOP_TARGETS_DEFAULT OFF)
    set(PE_RUNTIME_SHADER_COMPILER_DEFAULT OFF)
    set(PE_ASSIMP_DEFAULT OFF)
    set(PE_TLS_DEFAULT OFF)
    # Every object must agree on the exception model; the player host catches on its startup and frame paths.
    add_compile_options(-fwasm-exceptions -sUSE_SDL=2)
    add_link_options(-fwasm-exceptions -sUSE_SDL=2)
endif()

option(PE_BUILD_EDITOR "Build the editor host and editor module" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_LAUNCHER "Build the desktop launcher" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_MCP "Build the MCP server library" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_PLAYER "Build the standalone player host" ON)
option(PE_BUILD_ANIMATOR "Build PhasmaAnimator, the standalone animation program" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_EXPORTER "Build the desktop game export helper" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_PROFILER "Build the live PhasmaProfiler viewer" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_BUILD_RHI_REFRESHER_LAB "Build the optional C++ RHI fault refresher lab" OFF)
option(PE_LAUNCHER_DEPENDS_ON_CHILD_TARGETS "Make PhasmaLauncher build PhasmaEditor and PhasmaPlayer first" OFF)
option(PE_WEBGPU "Build PhasmaWebGPU WebGPU abstraction layer" ${PE_DESKTOP_TARGETS_DEFAULT})
option(PE_ENABLE_ASSIMP "Enable Assimp-backed runtime model file loading" ${PE_ASSIMP_DEFAULT})
option(PE_ENABLE_RUNTIME_SHADER_COMPILER "Enable runtime shader compilation from source files" ${PE_RUNTIME_SHADER_COMPILER_DEFAULT})
option(PE_ENABLE_RENDERDOC_CAPTURE "Enable RenderDoc capture API integration" OFF)
option(PE_SLANG_VALIDATION "Also compile each runtime HLSL shader DXC compiles with slangc and log binding or layout mismatches (DXC output is still used)" OFF)
include("${CMAKE_CURRENT_SOURCE_DIR}/Phasma/ProjectNative/ProjectNative.cmake")

set(PE_SDL2_INCLUDE_DIR "${PE_THIRD_PARTY_DIR}/SDL2")
if(PE_WEB)
    set(PE_SDL2_INCLUDE_DIR "") # the -sUSE_SDL=2 port supplies the headers
endif()

# SPIRV-Cross core only, built from source for the Android and browser players (desktop links prebuilt ones).
if(CMAKE_SYSTEM_NAME STREQUAL "Android" OR PE_WEB)
    set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_GLSL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_MSL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(PE_ANDROID_SDL2_ROOT "" CACHE PATH "Full SDL2 source tree with Android CMake/Java glue")
    set(PE_ANDROID_SPIRV_CROSS_ROOT "" CACHE PATH "Full SPIRV-Cross source tree with CMake support")
    set(PE_ANDROID_CONFIG_ERRORS)
    if(NOT PE_ANDROID_SDL2_ROOT)
        list(APPEND PE_ANDROID_CONFIG_ERRORS "PE_ANDROID_SDL2_ROOT=<full SDL2 source tree>")
    endif()
    if(NOT PE_ANDROID_SPIRV_CROSS_ROOT)
        list(APPEND PE_ANDROID_CONFIG_ERRORS "PE_ANDROID_SPIRV_CROSS_ROOT=<full SPIRV-Cross source tree>")
    endif()
    if(PE_ANDROID_CONFIG_ERRORS)
        string(REPLACE ";" "\n  - " PE_ANDROID_CONFIG_ERROR_TEXT "${PE_ANDROID_CONFIG_ERRORS}")
        message(FATAL_ERROR "Android builds require:\n  - ${PE_ANDROID_CONFIG_ERROR_TEXT}")
    endif()

    cmake_path(ABSOLUTE_PATH PE_ANDROID_SDL2_ROOT NORMALIZE)
    cmake_path(ABSOLUTE_PATH PE_ANDROID_SPIRV_CROSS_ROOT NORMALIZE)
    if(NOT EXISTS "${PE_ANDROID_SDL2_ROOT}/CMakeLists.txt" OR
       NOT EXISTS "${PE_ANDROID_SDL2_ROOT}/android-project/app/src/main/java/org/libsdl/app/SDLActivity.java")
        message(FATAL_ERROR "PE_ANDROID_SDL2_ROOT must point to a full SDL2 source tree with android-project")
    endif()
    if(NOT EXISTS "${PE_ANDROID_SPIRV_CROSS_ROOT}/CMakeLists.txt")
        message(FATAL_ERROR "PE_ANDROID_SPIRV_CROSS_ROOT must point to a full SPIRV-Cross source tree")
    endif()
    set(PE_SDL2_INCLUDE_DIR "${PE_ANDROID_SDL2_ROOT}/include")
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PE_ANDROID_SDL2_ROOT}" "${CMAKE_BINARY_DIR}/SDL2" EXCLUDE_FROM_ALL)

    add_subdirectory("${PE_ANDROID_SPIRV_CROSS_ROOT}" "${CMAKE_BINARY_DIR}/SPIRV-Cross" EXCLUDE_FROM_ALL)
endif()

if(PE_WEB)
    # The browser reflects the shipped SPIR-V (WebGPU RHI spec decision 7). This tag's headers are the ones in
    # Phasma/Core/third_party/spirv_cross (Vulkan SDK 1.4.335.0), which Core compiles against.
    include(FetchContent)
    FetchContent_Declare(SPIRVCrossWeb
        GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
        GIT_TAG        vulkan-sdk-1.4.335.0
        GIT_SHALLOW    TRUE
        GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(SPIRVCrossWeb)
endif()

include(cmake/PhasmaRuntimeLayout.cmake)
include(cmake/PhasmaWebPage.cmake)
pe_add_root_runtime_dependencies_target()

if(CMAKE_SYSTEM_NAME STREQUAL "Android" OR PE_WEB)
    set(PE_CORE_LINK_DIRS)
else()
    set(PE_CORE_LINK_DIRS
        "${PE_LIBS_DIR}/dx"
        "${PE_LIBS_DIR}/SDL2"
        "${PE_LIBS_DIR}/spirv"
        "${PE_LIBS_DIR}/vulkan"
    )
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(PE_SPIRV_CROSS_CORE_LIB
        $<$<CONFIG:Debug>:spirv-cross-cored>
        $<$<CONFIG:Release>:spirv-cross-core>
        $<$<CONFIG:MinSizeRel>:spirv-cross-core>
        $<$<CONFIG:RelWithDebInfo>:spirv-cross-core>
    )
elseif(NOT PE_WEB)
    set(PE_SPIRV_CROSS_CORE_LIB spirv-cross-core)
endif()

# --- Tracy Profiler ---
option(PE_TRACY "Enable Tracy profiler integration" OFF)
if(PE_TRACY)
    set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
    set(TRACY_ON_DEMAND ON CACHE BOOL "" FORCE)
    add_subdirectory("${PE_THIRD_PARTY_DIR}/tracy")
endif()

# --- Jolt Physics ---
option(PE_PHYSICS "Enable Jolt Physics integration" ON)
if(PE_PHYSICS)
    include(FetchContent)
    set(BUILD_SHARED_LIBS_SAVED "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

    set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
    set(GENERATE_DEBUG_SYMBOLS ON CACHE BOOL "" FORCE)
    set(CROSS_PLATFORM_DETERMINISTIC OFF CACHE BOOL "" FORCE)
    set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
    set(OBJECT_LAYER_BITS 16 CACHE STRING "" FORCE)
    set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_Declare(JoltPhysics
        GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
        GIT_TAG        v5.2.0
        SOURCE_SUBDIR  Build
        GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(JoltPhysics)
    set(BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS_SAVED}" CACHE BOOL "" FORCE)

    if(TARGET Jolt)
        # MSVC: Jolt's own CMakeLists.txt hard-codes /RTC1 in Debug, which is
        # a fatal incompatibility with /O2 (D8016). Skip the optimization on
        # MSVC Debug — /O2 is only applied on non-MSVC toolchains.
        if(NOT MSVC)
            target_compile_options(Jolt PRIVATE $<$<CONFIG:Debug>:-O2>)
        endif()
        # Jolt exports _HAS_EXCEPTIONS=0 PUBLIC. Under MSVC that turns std::exception into stdext::exception in
        # every target linking it, so their catch (const std::exception &) never matches PhasmaCore's PE_ERROR
        # throws (shader hot reload died this way). Jolt keeps the define for itself.
        get_target_property(PE_JOLT_INTERFACE_DEFINES Jolt INTERFACE_COMPILE_DEFINITIONS)
        list(FILTER PE_JOLT_INTERFACE_DEFINES EXCLUDE REGEX "_HAS_EXCEPTIONS")
        set_target_properties(Jolt PROPERTIES INTERFACE_COMPILE_DEFINITIONS "${PE_JOLT_INTERFACE_DEFINES}")
    endif()
endif()

# --- Box2D Physics ---
option(PE_PHYSICS2D "Enable Box2D 2D physics integration" ON)
if(PE_PHYSICS2D)
    include(FetchContent)
    set(BOX2D_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(BOX2D_BUILD_TESTBED OFF CACHE BOOL "" FORCE)
    set(BOX2D_BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
    set(BOX2D_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(Box2D
        GIT_REPOSITORY https://github.com/erincatto/box2d.git
        GIT_TAG        v3.1.1
        GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(Box2D)

    if(TARGET box2d AND MSVC)
        target_compile_options(box2d PRIVATE /W0)
    elseif(TARGET box2d)
        target_compile_options(box2d PRIVATE -w)
    endif()
endif()

# --- MaterialX (OpenPBR shader generation; PhasmaCook only) ---
option(PE_MATERIALX "Build MaterialX shader generation into PhasmaCook" ON)
# MaterialX 1.39.5 needs CMake 3.26; older CMake keeps building the engine, without OpenPBR generation.
if(PE_WEB)
    # OpenPBR generation is a desktop cook step.
elseif(PE_MATERIALX AND NOT ANDROID AND CMAKE_VERSION VERSION_LESS 3.26)
    message(WARNING "PE_MATERIALX needs CMake 3.26 or newer (MaterialX 1.39.5): building without OpenPBR generation")
elseif(PE_MATERIALX AND NOT ANDROID)
    include(FetchContent)

    foreach(mx_off GEN_GLSL GEN_OSL GEN_MDL GEN_MSL RENDER TESTS VIEWER GRAPH_EDITOR PYTHON DOCS OIIO OCIO)
        set(MATERIALX_BUILD_${mx_off} OFF CACHE BOOL "" FORCE)
    endforeach()
    set(MATERIALX_BUILD_GEN_SLANG ON CACHE BOOL "" FORCE)
    set(MATERIALX_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(MaterialX
        GIT_REPOSITORY https://github.com/AcademySoftwareFoundation/MaterialX.git
        GIT_TAG        v1.39.5
        GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(MaterialX)
    set(PE_MATERIALX_LIBRARIES_DIR "${materialx_SOURCE_DIR}/libraries" CACHE INTERNAL "")
endif()

# --- Recast/Detour navigation ---
option(PE_NAV "Enable Recast/Detour navigation meshes" ON)
if(PE_NAV)
    include(FetchContent)
    set(BUILD_SHARED_LIBS_SAVED "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(RECASTNAVIGATION_DEMO OFF CACHE BOOL "" FORCE)
    set(RECASTNAVIGATION_TESTS OFF CACHE BOOL "" FORCE)
    set(RECASTNAVIGATION_EXAMPLES OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(RecastNavigation
        GIT_REPOSITORY https://github.com/recastnavigation/recastnavigation.git
        GIT_TAG        v1.6.0
        GIT_PROGRESS   TRUE
    )
    # v1.6.0 asks for CMake 3.1, which CMake 4 refuses; its build needs nothing newer than 3.5 policies.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    FetchContent_MakeAvailable(RecastNavigation)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    set(BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS_SAVED}" CACHE BOOL "" FORCE)

    foreach(nav_target Recast Detour DetourCrowd)
        if(TARGET ${nav_target} AND MSVC)
            target_compile_options(${nav_target} PRIVATE /W0)
        elseif(TARGET ${nav_target})
            target_compile_options(${nav_target} PRIVATE -w)
        endif()
    endforeach()
endif()

option(PE_AUDIO "Enable miniaudio integration" ON)

# --- mbedTLS (TLS client for the net binding) ---
# Internet play dials out to a relay and pins that relay's public key, so the engine needs a TLS
# client — and only a client: it never terminates TLS itself, and LAN play stays plain TCP.
#
# The packaged release, not the git tag: since 3.6.1 part of the build lives in a `framework`
# submodule that only the release asset carries, and a bare clone fails to configure without it.
option(PE_TLS "Build the net binding with TLS client support (mbedTLS)" ${PE_TLS_DEFAULT})
if(PE_TLS)
    include(FetchContent)
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
    set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_Declare(MbedTLS
        URL      https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.2/mbedtls-3.6.2.tar.bz2
        URL_HASH SHA256=8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca
    )
    # mbedTLS picks its warning flags off CMAKE_C_SIMULATE_ID first, so clang targeting the MSVC
    # ABI is handed /W3 /utf-8 — flags clang's GNU driver rejects outright ("no such file or
    # directory: '/W3'"). Hide the simulate id for the duration and it uses its clang flags,
    # which is what this compiler actually wants. Real cl.exe builds are untouched.
    set(PE_SAVED_SIMULATE_ID "${CMAKE_C_SIMULATE_ID}")
    if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(CMAKE_C_SIMULATE_ID "")
    endif()
    FetchContent_MakeAvailable(MbedTLS)
    set(CMAKE_C_SIMULATE_ID "${PE_SAVED_SIMULATE_ID}")
endif()

# --- MeshOptimizer (built from source with -fPIC) ---
include(FetchContent)
FetchContent_Declare(meshoptimizer
    GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
    GIT_TAG        v1.3
    GIT_PROGRESS   TRUE
)
FetchContent_GetProperties(meshoptimizer)
if(NOT meshoptimizer_POPULATED)
    FetchContent_Populate(meshoptimizer)
    add_subdirectory(${meshoptimizer_SOURCE_DIR} ${meshoptimizer_BINARY_DIR} EXCLUDE_FROM_ALL)
    set_target_properties(meshoptimizer PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(meshoptimizer SYSTEM INTERFACE "$<BUILD_INTERFACE:${meshoptimizer_SOURCE_DIR}/demo>")
endif()

# --- Prebuilt Assimp (shared) ---
if(PE_ENABLE_ASSIMP)
    message(STATUS "[Phasma] Using prebuilt Assimp ...")
    add_library(assimp SHARED IMPORTED GLOBAL)
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        set_target_properties(assimp PROPERTIES
            IMPORTED_IMPLIB "${PE_LIBS_DIR}/assimp/assimp.lib"
            IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/DLLs/assimp-vc143-mt.dll"
        )
    else()
        set_target_properties(assimp PROPERTIES
            IMPORTED_LOCATION "${PE_LIBS_DIR}/assimp/libassimp.so"
        )
    endif()
else()
    message(STATUS "[Phasma] Assimp disabled; runtime model file loading is unavailable")
endif()

# Add PhasmaCore subdirectory
add_subdirectory(Phasma/Core)

if(PE_WEB)
    # LuaJIT's VM is hand-written assembly per CPU with no wasm target, so the browser build runs the vendored
    # PUC Lua 5.4. Compiled as C++ so Lua errors unwind through sol2's C++ frames instead of longjmp-ing past them.
    file(GLOB PE_LUA54_SOURCES "${PE_SHARED_THIRD_PARTY_DIR}/lua/*.c")
    set_source_files_properties(${PE_LUA54_SOURCES} PROPERTIES LANGUAGE CXX)
    add_library(Lua STATIC ${PE_LUA54_SOURCES})
    target_include_directories(Lua PUBLIC "${PE_SHARED_THIRD_PARTY_DIR}/lua")
    target_compile_definitions(Lua PUBLIC SOL_USING_CXX_LUA=1 SOL_SAFE_USERTYPE=1)
else()
# --- LuaJIT 2.1 VM ---
if(CMAKE_CROSSCOMPILING)
    # LuaJIT's build generates its VM via host-run minilua/buildvm; the NDK
    # environment exposes no host compiler, so hand the nested host builds an
    # explicit one. Prefer standalone LLVM clang (self-locates the MSVC
    # toolchain); the NDK's clang looks similar but has no host sysroot.
    find_program(PE_LUAJIT_HOST_CC NAMES clang cl gcc
                 PATHS "C:/Program Files/LLVM/bin" NO_DEFAULT_PATH)
    find_program(PE_LUAJIT_HOST_CC NAMES clang cl gcc)
    if(NOT PE_LUAJIT_HOST_CC)
        message(FATAL_ERROR "LuaJIT cross build needs a host C compiler; install LLVM or pass -DPE_LUAJIT_HOST_CC=<path>")
    endif()
    set(LUAJIT_HOST_CMAKE_ARGS
        -G Ninja
        -DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
        -DCMAKE_C_COMPILER=${PE_LUAJIT_HOST_CC})
endif()
set(LUAJIT_DIR "${PE_SHARED_THIRD_PARTY_DIR}/luajit" CACHE PATH "" FORCE)
set(LUAJIT_DISABLE_BUFFER OFF)
add_subdirectory("${PE_SHARED_THIRD_PARTY_DIR}/luajit-cmake" luajit-cmake)
# luajit-cmake hands buildvm "-DLUAJIT_ENABLE_LUA52COMPAT -DLJ_ARCH_HASFPU=0" as one argument, which cl.exe drops
# (clang and gcc keep it). The VM then built as Lua 5.1 against 5.2 C sources, and a hot pairs() over a table with
# __pairs made the JIT recorder trace a metamethod call the VM never made and crash. Pass only the missing define:
# the HASFPU=0 half comes from a testarch probe that fails under MSVC and would make buildvm soft-float.
# ponytail: cross builds rely on a clang/gcc host compiler keeping it; a cl host needs it in LUAJIT_HOST_CMAKE_ARGS.
if(MSVC AND NOT CMAKE_CROSSCOMPILING AND LUAJIT_ENABLE_LUA52COMPAT)
    target_compile_definitions(buildvm PRIVATE LUAJIT_ENABLE_LUA52COMPAT)
endif()

# Keep the existing link/interface name so nothing downstream changes.
add_library(Lua INTERFACE)
target_link_libraries(Lua INTERFACE luajit::lib luajit::header)
# luajit.h is GENERATED into the subproject binary dir; luajit::header only
# exports the source dir, so sol2's lua.hpp can't see it without this.
target_include_directories(Lua INTERFACE "${CMAKE_BINARY_DIR}/luajit-cmake")
target_compile_definitions(Lua INTERFACE PE_LUAJIT=1)
# sol2 checks 'self' only in debug builds by default; in Release obj.method() (instead of obj:method())
# dereferenced a null self and crashed the editor. Every sol2 user links Lua, so all agree on this.
target_compile_definitions(Lua INTERFACE SOL_SAFE_USERTYPE=1)
endif()

if(PE_BUILD_MCP)
    # Engine-agnostic MCP server library (protocol + transport). Added
    # BEFORE PhasmaRuntime so the runtime can link it for the opt-in player MCP server (PlayerMcp).
    add_subdirectory(Phasma/MCP)
endif()

# Shared project/runtime contract used by editor today and future player hosts.
add_subdirectory(Phasma/Runtime)
pe_project_native_configure_runtime()
pe_project_native_add_library()

if(PE_BUILD_EXPORTER AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    add_subdirectory(Phasma/Export)
endif()

if(PE_BUILD_PLAYER)
    # Standalone player host over PhasmaRuntime.
    add_subdirectory(Phasma/Player)
endif()
if(PE_BUILD_ANIMATOR)
    add_subdirectory(Phasma/Animator)
endif()

if(PE_BUILD_PROFILER AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    add_subdirectory(Phasma/Profiler)
endif()

if(PE_ENABLE_ASSIMP AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    # Desktop mesh-cook tool: imports source models via Assimp and writes ".pemesh". The only
    # target that compiles ModelAssetAssimp / links Assimp; the editor and tools shell out to it.
    add_subdirectory(Phasma/Cook)
endif()

# (Phasma/MCP is added above, before PhasmaRuntime, so the runtime can link it.)

if(PE_WEB)
    add_subdirectory(Phasma/WebGPU/Tests/RhiBufferRules)
    add_subdirectory(Phasma/WebGPU/Tests/RhiSwapchain)
    add_subdirectory(Phasma/WebGPU/Tests/RhiImages)
    add_subdirectory(Phasma/WebGPU/Tests/RhiShaders)
    add_subdirectory(Phasma/WebGPU/Tests/RhiDraw)
endif()

# Add PhasmaWebGPU subdirectory (WebGPU C API layer over PhasmaCore)
if(PE_WEBGPU)
    add_subdirectory(Phasma/WebGPU)
endif()

# === PhasmaEditorModule + host executables ===
if(PE_BUILD_EDITOR)
file(GLOB_RECURSE CODE_SRC_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/Code/*.cpp")
file(GLOB_RECURSE IMGUI_SRC_FILES CONFIGURE_DEPENDS "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/*.cpp")
file(GLOB_RECURSE ASSET_FILES CONFIGURE_DEPENDS "${PE_RUNTIME_ASSETS_SOURCE_DIR}/*")
list(FILTER ASSET_FILES EXCLUDE REGEX "\\.obj$")
file(GLOB_RECURSE EDITOR_ASSET_FILES CONFIGURE_DEPENDS "${PE_EDITOR_ASSETS_SOURCE_DIR}/*")
set(PE_SHARED_IMGUI_BACKEND_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Code/UI/Backends/ImGuiRuntimeUiBackend.cpp"
)
if(PE_WEB)
    list(APPEND PE_SHARED_IMGUI_BACKEND_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Code/UI/Backends/imgui_impl_webgpu.cpp"
    )
else()
    list(APPEND PE_SHARED_IMGUI_BACKEND_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Code/UI/Backends/imgui_impl_vulkan.cpp"
    )
endif()
if(WIN32)
    list(APPEND PE_SHARED_IMGUI_BACKEND_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Code/UI/Backends/imgui_impl_dx12.cpp"
    )
endif()
set_source_files_properties(${ASSET_FILES} PROPERTIES VS_TOOL_OVERRIDE "None")

# PhasmaEditorModule: all editor code, a hot-reloaded DLL on the desktop. The browser cannot load one, so the web host
# links it statically (docs/wiki/superpowers/specs/2026-11-18-web-editor-analysis.md, 1A).
if(PE_WEB)
    set(PE_EDITOR_MODULE_KIND STATIC)
else()
    set(PE_EDITOR_MODULE_KIND SHARED)
endif()
add_library(PhasmaEditorModule ${PE_EDITOR_MODULE_KIND}
    ${CODE_SRC_FILES}
    ${IMGUI_SRC_FILES}
    ${PE_SHARED_IMGUI_BACKEND_SOURCES}
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/Code/App/EditorModule.cpp"
)
set_target_properties(PhasmaEditorModule PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set_target_properties(PhasmaEditorModule PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
endif()

if(MSVC)
    # Optimized Debug builds cannot combine /O1 with MSVC runtime checks.
    set_property(TARGET PhasmaEditorModule PROPERTY MSVC_RUNTIME_CHECKS "")
    target_compile_options(PhasmaEditorModule PRIVATE $<$<CONFIG:Debug>:/O1>)
else()
    target_compile_options(PhasmaEditorModule PRIVATE $<$<CONFIG:Debug>:-O1>)
endif()

target_compile_definitions(PhasmaEditorModule PRIVATE
    PE_EDITOR_MODULE_EXPORTS
    RAPIDJSON_HAS_STDSTRING=1
    RAPIDJSON_NOMEMBERITERATORCLASS
)
if(PE_PHYSICS AND TARGET Jolt)
    target_compile_definitions(PhasmaEditorModule PRIVATE PE_PHYSICS)
endif()
if(PE_PHYSICS2D AND TARGET box2d)
    target_compile_definitions(PhasmaEditorModule PRIVATE PE_PHYSICS2D)
endif()

target_precompile_headers(PhasmaEditorModule PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/pch/PhasmaPch.h")

target_include_directories(PhasmaEditorModule PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor"
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/Code"
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Code/UI/Backends"
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/MCP/third_party"
    "${PE_THIRD_PARTY_DIR}/rapidjson/include"
    "${PE_THIRD_PARTY_DIR}/spirv_cross"
    "${PE_THIRD_PARTY_DIR}/stb"
    "${PE_THIRD_PARTY_DIR}"
    "${PE_THIRD_PARTY_DIR}/vma"
    "${PE_THIRD_PARTY_DIR}/vulkan"
    "${PE_SHARED_THIRD_PARTY_DIR}"
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui"
    "${PE_SHARED_THIRD_PARTY_DIR}/sol2"
)
if(PE_CORE_LINK_DIRS)
    target_link_directories(PhasmaEditorModule PRIVATE ${PE_CORE_LINK_DIRS})
endif()

target_link_libraries(PhasmaEditorModule PRIVATE
    PhasmaCore
    meshoptimizer
    Lua
    ${PE_SPIRV_CROSS_CORE_LIB}
)
if(NOT PE_WEB)
    # The browser build takes SDL2 from Emscripten's -sUSE_SDL=2 port and has no Vulkan.
    target_link_libraries(PhasmaEditorModule PRIVATE SDL2 SDL2main vulkan)
endif()
# $<LINK_LIBRARY:WHOLE_ARCHIVE> needs CMake 3.24; the project minimum is 3.22 (Android
# NDK toolchain), so fall back to the linker-native whole-archive flags on older CMake.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    target_link_libraries(PhasmaEditorModule PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,PhasmaRuntime>")
elseif(MSVC)
    target_link_libraries(PhasmaEditorModule PRIVATE PhasmaRuntime)
    target_link_options(PhasmaEditorModule PRIVATE "/WHOLEARCHIVE:$<TARGET_LINKER_FILE:PhasmaRuntime>")
else()
    target_link_libraries(PhasmaEditorModule PRIVATE -Wl,--whole-archive PhasmaRuntime -Wl,--no-whole-archive)
endif()
pe_link_project_native(PhasmaEditorModule)
if(PE_PHYSICS AND TARGET Jolt)
    target_link_libraries(PhasmaEditorModule PRIVATE Jolt)
endif()
if(PE_PHYSICS2D AND TARGET box2d)
    target_link_libraries(PhasmaEditorModule PRIVATE box2d)
endif()
if(TARGET PhasmaMCP)
    target_link_libraries(PhasmaEditorModule PRIVATE PhasmaMCP)
endif()
# Assimp is no longer linked into the editor: source-model import is delegated to PhasmaCook.exe.
if(WIN32)
    target_link_libraries(PhasmaEditorModule PRIVATE d3d12.lib dxgi.lib dxguid.lib d3dcompiler.lib)
endif()

if(PE_AUDIO)
    target_include_directories(PhasmaEditorModule PRIVATE "${PE_SHARED_THIRD_PARTY_DIR}/miniaudio")
    target_compile_definitions(PhasmaEditorModule PRIVATE PE_AUDIO)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_target_properties(PhasmaEditorModule PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()
pe_depend_on_root_runtime_dependencies(PhasmaEditorModule)

# PhasmaEditor (editor host EXE)
add_executable(PhasmaEditor "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/main.cpp")

target_precompile_headers(PhasmaEditor PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/pch/PhasmaPch.h")

set(PHASMA_EDITOR_HOST_INCLUDES
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor"
    "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Editor/Code"
)

target_include_directories(PhasmaEditor PRIVATE ${PHASMA_EDITOR_HOST_INCLUDES})
if(PE_CORE_LINK_DIRS)
    target_link_directories(PhasmaEditor PRIVATE ${PE_CORE_LINK_DIRS})
endif()
if(PE_WEB)
    target_link_libraries(PhasmaEditor PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,PhasmaEditorModule>" PhasmaCore PhasmaRuntime)
    pe_web_page(PhasmaEditor "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Player/web_shell.html")
    # Icons and fonts, at /EditorAssets where Path looks under the web root.
    target_link_options(PhasmaEditor PRIVATE "SHELL:--preload-file ${PE_EDITOR_ASSETS_SOURCE_DIR}@/EditorAssets")
    set_property(TARGET PhasmaEditor APPEND PROPERTY LINK_DEPENDS ${EDITOR_ASSET_FILES})
else()
    target_link_libraries(PhasmaEditor PRIVATE PhasmaCore PhasmaRuntime SDL2 SDL2main)
endif()
pe_link_project_native(PhasmaEditor)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(PhasmaEditor PRIVATE dl)
    set_target_properties(PhasmaEditor PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()

add_dependencies(PhasmaEditor PhasmaEditorModule)
pe_depend_on_root_runtime_dependencies(PhasmaEditor)
endif()

if(PE_BUILD_LAUNCHER)
# PhasmaLauncher (pre-launch target/sample/backend selector)
add_executable(PhasmaLauncher "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Launcher/main.cpp")

target_precompile_headers(PhasmaLauncher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/pch/PhasmaPch.h")
target_include_directories(PhasmaLauncher PRIVATE
    "${PE_THIRD_PARTY_DIR}/rapidjson/include"
)
if(PE_CORE_LINK_DIRS)
    target_link_directories(PhasmaLauncher PRIVATE ${PE_CORE_LINK_DIRS})
endif()
target_link_libraries(PhasmaLauncher PRIVATE PhasmaCore PhasmaRuntime SDL2 SDL2main)
pe_link_project_native(PhasmaLauncher)
target_sources(PhasmaLauncher PRIVATE
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/imgui.cpp"
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/imgui_draw.cpp"
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/imgui_tables.cpp"
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/imgui_widgets.cpp"
    "${PE_EDITOR_THIRD_PARTY_DIR}/imgui/imgui_impl_sdl2.cpp"
)
target_include_directories(PhasmaLauncher PRIVATE "${PE_EDITOR_THIRD_PARTY_DIR}/imgui")
if(WIN32)
    target_link_libraries(PhasmaLauncher PRIVATE comdlg32.lib shell32.lib ole32.lib)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_target_properties(PhasmaLauncher PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
endif()

if(PE_LAUNCHER_DEPENDS_ON_CHILD_TARGETS)
    if(TARGET PhasmaEditor)
        add_dependencies(PhasmaLauncher PhasmaEditor)
    endif()
    if(TARGET PhasmaPlayer)
        add_dependencies(PhasmaLauncher PhasmaPlayer)
    endif()
endif()
pe_depend_on_root_runtime_dependencies(PhasmaLauncher)
endif()

set(PE_SDL_APPLICATION_TARGETS PhasmaEditor PhasmaAnimator PhasmaCook PhasmaLauncher PhasmaPlayer PhasmaProfiler)
if(WIN32)
    set(PE_SDL_APPLICATION_ICON_RESOURCE "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Resources/Phasma.rc")
    foreach(pe_sdl_application IN LISTS PE_SDL_APPLICATION_TARGETS)
        if(TARGET ${pe_sdl_application})
            target_sources(${pe_sdl_application} PRIVATE "${PE_SDL_APPLICATION_ICON_RESOURCE}")
            set_property(SOURCE "${PE_SDL_APPLICATION_ICON_RESOURCE}" TARGET_DIRECTORY ${pe_sdl_application} APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Resources/Phasma.ico")
        endif()
    endforeach()

    foreach(pe_windows_application IN LISTS PE_SDL_APPLICATION_TARGETS ITEMS PhasmaExport)
        if(TARGET ${pe_windows_application})
            target_sources(${pe_windows_application} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Runtime/Resources/Utf8.manifest")
        endif()
    endforeach()
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    # Copy runtime assets to build directory (re-runs when assets change)
    file(GLOB_RECURSE ASSET_FILES CONFIGURE_DEPENDS "${PE_RUNTIME_ASSETS_SOURCE_DIR}/*")
    set(ASSETS_COPY_STAMP "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/PhasmaRuntimeAssets-$<CONFIG>.stamp")
    add_custom_command(
        OUTPUT "${ASSETS_COPY_STAMP}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles" "${PHASMA_CONFIG_OUTPUT_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${PE_RUNTIME_ASSETS_SOURCE_DIR}" "${PHASMA_CONFIG_OUTPUT_DIR}/RuntimeAssets"
        COMMAND ${CMAKE_COMMAND} -E touch "${ASSETS_COPY_STAMP}"
        DEPENDS ${ASSET_FILES}
        COMMENT "[Phasma] Copying engine runtime assets to build directory"
    )
    add_custom_target(PhasmaRuntimeAssets ALL DEPENDS "${ASSETS_COPY_STAMP}")
    foreach(pe_sdl_application IN LISTS PE_SDL_APPLICATION_TARGETS)
        if(TARGET ${pe_sdl_application})
            add_dependencies(${pe_sdl_application} PhasmaRuntimeAssets)
        endif()
    endforeach()

    # The editor and player compile PhasmaCook's generated default OpenPBR module from RuntimeAssets.
    if(TARGET PeOpenPBRDefaultModule)
        foreach(pe_openpbr_application PhasmaEditor PhasmaPlayer)
            if(TARGET ${pe_openpbr_application})
                add_dependencies(${pe_openpbr_application} PeOpenPBRDefaultModule)
            endif()
        endforeach()
    endif()

    # Copy the bundled super-minimal default project into the build so the launcher always
    # opens to a valid, launchable project (used as the fallback when no user project is set).
    file(GLOB_RECURSE DEFAULT_PROJECT_FILES CONFIGURE_DEPENDS "${PE_DEFAULT_PROJECT_SOURCE_DIR}/*")
    set(DEFAULT_PROJECT_COPY_STAMP "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/PhasmaDefaultProject-$<CONFIG>.stamp")
    add_custom_command(
        OUTPUT "${DEFAULT_PROJECT_COPY_STAMP}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles" "${PHASMA_CONFIG_OUTPUT_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${PE_DEFAULT_PROJECT_SOURCE_DIR}" "${PHASMA_CONFIG_OUTPUT_DIR}/DefaultProject"
        COMMAND ${CMAKE_COMMAND} -E touch "${DEFAULT_PROJECT_COPY_STAMP}"
        DEPENDS ${DEFAULT_PROJECT_FILES}
        COMMENT "[Phasma] Copying bundled default project to build directory"
    )
    add_custom_target(PhasmaDefaultProject ALL DEPENDS "${DEFAULT_PROJECT_COPY_STAMP}")
    if(TARGET PhasmaEditor)
        add_dependencies(PhasmaEditor PhasmaDefaultProject)
    endif()
    if(TARGET PhasmaLauncher)
        add_dependencies(PhasmaLauncher PhasmaDefaultProject)
    endif()
    if(TARGET PhasmaPlayer)
        add_dependencies(PhasmaPlayer PhasmaDefaultProject)
    endif()
    if(TARGET PhasmaAnimator)
        add_dependencies(PhasmaAnimator PhasmaDefaultProject)
    endif()

    # Project Assets are NOT copied into the build. Provide an empty writable Assets/ as the
    # ultimate fallback, then seed a project pin (-> the bundled DefaultProject) only when no
    # phasma_settings.json exists yet, so a user's chosen pin is never clobbered by a rebuild.
    set(PROJECT_SEED_STAMP "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/PhasmaProjectSeed-$<CONFIG>.stamp")
    add_custom_command(
        OUTPUT "${PROJECT_SEED_STAMP}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles" "${PHASMA_CONFIG_OUTPUT_DIR}/Assets"
        COMMAND ${CMAKE_COMMAND}
                -DSETTINGS_FILE=${PHASMA_CONFIG_OUTPUT_DIR}/phasma_settings.json
                -DPROJECT_PATH=${PHASMA_CONFIG_OUTPUT_DIR}/DefaultProject
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SeedProjectSettings.cmake"
        COMMAND ${CMAKE_COMMAND} -E touch "${PROJECT_SEED_STAMP}"
        COMMENT "[Phasma] Ensuring writable project Assets + default project pin"
    )
    add_custom_target(PhasmaProjectSeed ALL DEPENDS "${PROJECT_SEED_STAMP}")
    add_dependencies(PhasmaProjectSeed PhasmaDefaultProject)
    if(TARGET PhasmaEditor)
        add_dependencies(PhasmaEditor PhasmaProjectSeed)
    endif()
    if(TARGET PhasmaLauncher)
        add_dependencies(PhasmaLauncher PhasmaProjectSeed)
    endif()
    if(TARGET PhasmaPlayer)
        add_dependencies(PhasmaPlayer PhasmaProjectSeed)
    endif()
    if(TARGET PhasmaAnimator)
        add_dependencies(PhasmaAnimator PhasmaProjectSeed)
    endif()
endif()

if(PE_BUILD_EDITOR)
# Editor-only assets (Icons, Fonts, SplashScreen-free chrome, Profiler, Temp, Images).
# Copied next to the editor exe; not shipped with the standalone player.
file(GLOB_RECURSE EDITOR_ASSET_FILES CONFIGURE_DEPENDS "${PE_EDITOR_ASSETS_SOURCE_DIR}/*")
set(EDITOR_ASSETS_COPY_STAMP "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/PhasmaEditorAssets-$<CONFIG>.stamp")
add_custom_command(
    OUTPUT "${EDITOR_ASSETS_COPY_STAMP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles" "${PHASMA_CONFIG_OUTPUT_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PE_EDITOR_ASSETS_SOURCE_DIR}" "${PHASMA_CONFIG_OUTPUT_DIR}/EditorAssets"
    COMMAND ${CMAKE_COMMAND} -E touch "${EDITOR_ASSETS_COPY_STAMP}"
    DEPENDS ${EDITOR_ASSET_FILES}
    COMMENT "[Phasma] Copying editor assets to build directory"
)
add_custom_target(PhasmaEditorAssets ALL DEPENDS "${EDITOR_ASSETS_COPY_STAMP}")
if(TARGET PhasmaEditor)
    add_dependencies(PhasmaEditor PhasmaEditorAssets)
endif()
if(TARGET PhasmaAnimator)
    add_dependencies(PhasmaAnimator PhasmaEditorAssets) # the fonts
endif()
endif()

# Bundle SwiftShader (CPU / software Vulkan ICD) next to the runtime executables so the
# "CPU / Software" GPU-adapter preference works without borrowing another app's copy.
# Optional: on a checkout that did not vendor the binary the files are simply absent,
# the build still succeeds, and the CPU adapter falls back to PHASMA_VULKAN_CPU_ICD or a
# system software ICD. The DLL + manifest land in <exe-dir>/swiftshader/, which
# RHI::VulkanSoftwareIcdCandidates already probes.
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(PE_SWIFTSHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Phasma/Core/Libs/swiftshader")
    set(PE_SWIFTSHADER_DLL "${PE_SWIFTSHADER_DIR}/vk_swiftshader.dll")
    set(PE_SWIFTSHADER_ICD "${PE_SWIFTSHADER_DIR}/vk_swiftshader_icd.json")
    if(EXISTS "${PE_SWIFTSHADER_DLL}" AND EXISTS "${PE_SWIFTSHADER_ICD}")
        set(SWIFTSHADER_COPY_STAMP "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/PhasmaSwiftShader-$<CONFIG>.stamp")
        add_custom_command(
            OUTPUT "${SWIFTSHADER_COPY_STAMP}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles" "${PHASMA_CONFIG_OUTPUT_DIR}/swiftshader"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PE_SWIFTSHADER_DLL}" "${PHASMA_CONFIG_OUTPUT_DIR}/swiftshader/vk_swiftshader.dll"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PE_SWIFTSHADER_ICD}" "${PHASMA_CONFIG_OUTPUT_DIR}/swiftshader/vk_swiftshader_icd.json"
            COMMAND ${CMAKE_COMMAND} -E touch "${SWIFTSHADER_COPY_STAMP}"
            DEPENDS "${PE_SWIFTSHADER_DLL}" "${PE_SWIFTSHADER_ICD}"
            COMMENT "[Phasma] Bundling SwiftShader CPU Vulkan ICD"
        )
        add_custom_target(PhasmaSwiftShader ALL DEPENDS "${SWIFTSHADER_COPY_STAMP}")
        foreach(pe_runtime_target PhasmaEditor PhasmaPlayer PhasmaAnimator PhasmaLauncher)
            if(TARGET ${pe_runtime_target})
                add_dependencies(${pe_runtime_target} PhasmaSwiftShader)
            endif()
        endforeach()
    endif()
endif()

if(PE_BUILD_RHI_REFRESHER_LAB AND NOT PE_WEB AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android")
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/docs/rendering-refresher/rhi-fault-lab")
    pe_depend_on_root_runtime_dependencies(PhasmaRhiRefresherLab)
endif()

pe_install_runtime_layout()

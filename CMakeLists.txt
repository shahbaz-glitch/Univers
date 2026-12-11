cmake_minimum_required(VERSION 3.22...3.31)

project(Ultron LANGUAGES C CXX)

if(NOT ANDROID)
    message(FATAL_ERROR "Ultron targets Android only.")
endif()

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 20 CACHE STRING "" FORCE)
set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE BOOL "" FORCE)
set(CMAKE_CXX_EXTENSIONS OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 1. Auto-Discover Core & Action C++20 Modules
# ============================================================

set(CORE_DIR "${CMAKE_CURRENT_LIST_DIR}/core")
set(ACTION_DIR "${CMAKE_CURRENT_LIST_DIR}/action")

set(CORE_SOURCES "")
if(EXISTS "${CORE_DIR}")
    file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS "${CORE_DIR}/*.cpp")
    list(SORT CORE_SOURCES)
endif()
list(LENGTH CORE_SOURCES CORE_COUNT)

set(ACTION_SOURCES "")
if(EXISTS "${ACTION_DIR}")
    file(GLOB_RECURSE ACTION_SOURCES CONFIGURE_DEPENDS "${ACTION_DIR}/*.cpp")
    list(SORT ACTION_SOURCES)
endif()
list(LENGTH ACTION_SOURCES ACTION_COUNT)

# ============================================================
# 2. Prebuilt Filament Target (Android OpenGL ES 3.2)
# ============================================================

set(FILAMENT_DIR "${CMAKE_CURRENT_LIST_DIR}/filament" CACHE PATH "Prebuilt Filament root")
set(FILAMENT_INCLUDE_DIR "${FILAMENT_DIR}/include")
set(FILAMENT_LIB_DIR "${FILAMENT_DIR}/lib/${ANDROID_ABI}")
if(NOT EXISTS "${FILAMENT_LIB_DIR}")
    set(FILAMENT_LIB_DIR "${FILAMENT_DIR}/lib/arm64-v8a")
endif()

if(NOT EXISTS "${FILAMENT_INCLUDE_DIR}/filament/Engine.h")
    message(FATAL_ERROR "Filament headers missing: ${FILAMENT_INCLUDE_DIR}/filament/Engine.h")
endif()

# Core engine + OpenGL ES + Terrain/Ground + Custom Camera
set(FILAMENT_REQUIRED_LIBS
    filament
    backend
    filabridge
    filaflat
    utils
    geometry
)

# GPU HDR Skybox + 3D glTF/GLB Model Loader (unused code stripped via --gc-sections)
set(FILAMENT_OPTIONAL_LIBS
    filament-iblprefilter
    gltfio_core
    dracodec
    uberz
    uberzlib
    uberarchive
    zstd
    stb
    ktxreader
    basis_transcoder
    smol-v
)

set(FILAMENT_RESOLVED_LIBS "")
foreach(lib IN LISTS FILAMENT_REQUIRED_LIBS)
    set(lib_path "${FILAMENT_LIB_DIR}/lib${lib}.a")
    if(NOT EXISTS "${lib_path}")
        message(FATAL_ERROR "Required Filament library missing: ${lib_path}")
    endif()
    list(APPEND FILAMENT_RESOLVED_LIBS "${lib_path}")
endforeach()

foreach(lib IN LISTS FILAMENT_OPTIONAL_LIBS)
    set(lib_path "${FILAMENT_LIB_DIR}/lib${lib}.a")
    if(EXISTS "${lib_path}")
        list(APPEND FILAMENT_RESOLVED_LIBS "${lib_path}")
    endif()
endforeach()

add_library(Filament::Core INTERFACE IMPORTED)
target_include_directories(Filament::Core SYSTEM INTERFACE "${FILAMENT_INCLUDE_DIR}")
target_link_libraries(
    Filament::Core
    INTERFACE
    -Wl,--start-group
    ${FILAMENT_RESOLVED_LIBS}
    -Wl,--end-group
    EGL
    GLESv3
    z
)

# ============================================================
# 3. SDL3 (Shared)
# ============================================================

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/SDL" SDL3 EXCLUDE_FROM_ALL)

# ============================================================
# 4. RmlUi 6.3 + FreeType + LunaSVG (Prebuilt Cache or Source Fallback)
# ============================================================

set(UI_PREBUILT_DIR "" CACHE PATH "Optional prebuilt FreeType + LunaSVG + RmlUi prefix")
set(RMLUI_BACKENDS_DIR "${CMAKE_CURRENT_LIST_DIR}/RmlUi/Backends" CACHE PATH "RmlUi Backends folder")

if(UI_PREBUILT_DIR AND EXISTS "${UI_PREBUILT_DIR}/lib/cmake/RmlUi/RmlUiConfig.cmake")
    set(UI_BUILD_MODE "prebuilt-cache")
    list(APPEND CMAKE_FIND_ROOT_PATH "${UI_PREBUILT_DIR}")
    list(PREPEND CMAKE_PREFIX_PATH "${UI_PREBUILT_DIR}")

    set(plutovg_DIR "${UI_PREBUILT_DIR}/lib/cmake/plutovg" CACHE PATH "" FORCE)
    set(lunasvg_DIR "${UI_PREBUILT_DIR}/lib/cmake/lunasvg" CACHE PATH "" FORCE)
    set(RmlUi_DIR "${UI_PREBUILT_DIR}/lib/cmake/RmlUi" CACHE PATH "" FORCE)

    find_package(Freetype REQUIRED)
    find_package(plutovg CONFIG REQUIRED)
    find_package(lunasvg CONFIG REQUIRED)
    find_package(RmlUi CONFIG REQUIRED)

    if(EXISTS "${UI_PREBUILT_DIR}/Backends/RmlUi_Platform_SDL.cpp")
        set(RMLUI_BACKENDS_DIR "${UI_PREBUILT_DIR}/Backends")
    endif()
else()
    set(UI_BUILD_MODE "source")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

    set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)

    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/freetype" freetype EXCLUDE_FROM_ALL)
    if(NOT TARGET Freetype::Freetype)
        add_library(Freetype::Freetype ALIAS freetype)
    endif()

    set(LUNASVG_BUILD_DIR "${CMAKE_CURRENT_LIST_DIR}/RmlUi/Dependencies/lunasvg/build")
    set(plutovg_DIR "${LUNASVG_BUILD_DIR}/plutovg" CACHE PATH "" FORCE)
    set(lunasvg_DIR "${LUNASVG_BUILD_DIR}" CACHE PATH "" FORCE)

    find_package(plutovg CONFIG REQUIRED)
    find_package(lunasvg CONFIG REQUIRED)

    set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
    set(RMLUI_FONT_ENGINE "freetype" CACHE STRING "" FORCE)
    set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
    set(RMLUI_LUA_BINDINGS OFF CACHE BOOL "" FORCE)
    set(RMLUI_LOTTIE_PLUGIN OFF CACHE BOOL "" FORCE)
    set(RMLUI_TRACY_PROFILING OFF CACHE BOOL "" FORCE)
    set(RMLUI_COMPILER_OPTIONS OFF CACHE BOOL "" FORCE)
    set(RMLUI_SVG_PLUGIN ON CACHE BOOL "" FORCE)

    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/RmlUi" RmlUi EXCLUDE_FROM_ALL)
endif()

if(NOT EXISTS "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp")
    message(FATAL_ERROR "RmlUi SDL backend missing: ${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp")
endif()

# ============================================================
# 5. Unified Native Library (libmain.so)
# ============================================================

add_library(
    main
    SHARED
    main.cpp
    "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp"
    ${CORE_SOURCES}
    ${ACTION_SOURCES}
)

target_include_directories(
    main
    PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
)

target_include_directories(
    main
    SYSTEM PRIVATE
    "${RMLUI_BACKENDS_DIR}"
)

if(EXISTS "${CORE_DIR}")
    target_include_directories(main PRIVATE "${CORE_DIR}")
endif()

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/materials")
    target_include_directories(main PRIVATE "${CMAKE_CURRENT_LIST_DIR}/materials")
endif()

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/third_party")
    target_include_directories(main SYSTEM PRIVATE "${CMAKE_CURRENT_LIST_DIR}/third_party")
endif()

target_compile_definitions(main PRIVATE RMLUI_SDL_VERSION_MAJOR=3)

# Keep build output focused on Ultron code (silence third-party backend file warnings)
set_source_files_properties(
    "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp"
    PROPERTIES COMPILE_OPTIONS "-w"
)

# Production optimization + clean warnings + dead-code & symbol stripping
target_compile_options(
    main
    PRIVATE
    $<$<CONFIG:Release>:-O2>
    -Wall
    -Wextra
    -Wformat-security
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

# Android 15/16+ 16KB ELF page alignment, dead-code GC, and hidden static archive symbols
target_link_options(
    main
    PRIVATE
    "-Wl,-z,max-page-size=16384"
    "-Wl,--gc-sections"
    "-Wl,--exclude-libs,ALL"
)

target_link_libraries(
    main
    PRIVATE
    Filament::Core
    RmlUi::RmlUi
    SDL3::SDL3-shared
    Threads::Threads
    android
    log
    ${CMAKE_DL_LIBS}
)

if(TARGET RmlUi::Debugger)
    target_link_libraries(main PRIVATE RmlUi::Debugger)
endif()

# ============================================================
# 6. Summary
# ============================================================

message(STATUS "========================================")
message(STATUS "Ultron Unified Build | C++20 | ${ANDROID_ABI}")
message(STATUS "Renderer   : Filament OpenGL ES 3.2 (ImGui OFF)")
message(STATUS "UI Stack   : RmlUi 6.3 + FreeType + LunaSVG (${UI_BUILD_MODE})")
message(STATUS "Sources    : ${CORE_COUNT} core, ${ACTION_COUNT} action")
message(STATUS "========================================")

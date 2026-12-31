cmake_minimum_required(VERSION 3.22.1)
project(the_3rd_birthday_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The GitHub Actions runner has 15 GB RAM + 7 GB swap; compile with 4 jobs safely.
set_property(GLOBAL PROPERTY JOB_POOLS compile_pool=4 link_pool=1)
set(CMAKE_JOB_POOL_COMPILE compile_pool)
set(CMAKE_JOB_POOL_LINK link_pool)

# Optimization level for huge psp_recomp-generated C++ units (default -O0 for fast CI build; use -O1/-O2 for tuned release)
set(T3B_GEN_OPT_LEVEL "-O0" CACHE STRING "Optimization flag for generated PSPRecomp code")

# Path passed by GitHub Actions (-DPSPRECOMP_DIR=...) pointing to cloned PSPRecomp repo root
set(PSPRECOMP_DIR "" CACHE PATH "Path to PSPRecomp repository root")

# Generated C++ sources emitted by psp_recomp --auto from the real decrypted EBOOT.BIN
set(PSPRECOMP_HAS_GENERATED_GAME_CODE OFF)
set(PSPRECOMP_GENERATED_SOURCES "")
set(GENERATED_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/generated/generated_sources.cmake")
if(EXISTS "${GENERATED_MANIFEST}")
    include("${GENERATED_MANIFEST}")
    message(STATUS "Loaded generated PSPRecomp manifest: ${GENERATED_MANIFEST}")
else()
    message(WARNING "No generated_sources.cmake found yet. Run scripts/run_psprecomp.sh with a decrypted BOOT.BIN/EBOOT.BIN.")
endif()

# Build portable psprecomp_core for Android ARM64 when PSPRECOMP_DIR is provided
set(PSPRECOMP_CORE_TARGET "")
if(PSPRECOMP_DIR AND EXISTS "${PSPRECOMP_DIR}/CMakeLists.txt")
    set(PSPRECOMP_PROFILE "" CACHE STRING "Disable host game profile during Android core build" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "Disable tests during Android NDK build" FORCE)
    add_subdirectory("${PSPRECOMP_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/psprecomp_core_build" EXCLUDE_FROM_ALL)
    if(TARGET psprecomp_core)
        set(PSPRECOMP_CORE_TARGET psprecomp_core)
        message(STATUS "Using upstream CMake target: psprecomp_core")
    endif()
endif()

# Fallback: if upstream CMake did not expose psprecomp_core target, compile portable src/*.cpp directly
if(NOT PSPRECOMP_CORE_TARGET AND PSPRECOMP_DIR AND EXISTS "${PSPRECOMP_DIR}/src")
    file(GLOB_RECURSE PSPRECOMP_CORE_SRC CONFIGURE_DEPENDS "${PSPRECOMP_DIR}/src/*.cpp")
    if(PSPRECOMP_CORE_SRC)
        add_library(psprecomp_core_android STATIC ${PSPRECOMP_CORE_SRC})
        target_include_directories(psprecomp_core_android PUBLIC "${PSPRECOMP_DIR}/include")
        target_compile_options(psprecomp_core_android PRIVATE -O2 -g0 -fno-strict-aliasing)
        set(PSPRECOMP_CORE_TARGET psprecomp_core_android)
        message(STATUS "Using fallback static lib: psprecomp_core_android")
    endif()
endif()

# Compile generated translation units cleanly in a dedicated static library with ${T3B_GEN_OPT_LEVEL} -g0
# Using -O0 avoids quadratic LLVM optimization stalls on massive goto-heavy PSPRecomp units.
set(GENERATED_LIB_TARGET "")
if(PSPRECOMP_HAS_GENERATED_GAME_CODE AND PSPRECOMP_GENERATED_SOURCES)
    add_library(t3b_generated_code STATIC ${PSPRECOMP_GENERATED_SOURCES})
    target_include_directories(t3b_generated_code PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/generated"
    )
    if(PSPRECOMP_DIR AND EXISTS "${PSPRECOMP_DIR}/include")
        target_include_directories(t3b_generated_code PRIVATE "${PSPRECOMP_DIR}/include")
    endif()
    if(PSPRECOMP_CORE_TARGET)
        target_link_libraries(t3b_generated_code PUBLIC ${PSPRECOMP_CORE_TARGET})
    endif()
    target_compile_options(t3b_generated_code PRIVATE
        ${T3B_GEN_OPT_LEVEL}
        -g0
        -fno-strict-aliasing
        -Wno-shadow
        -Wno-unused-variable
        -Wno-unused-label
        -Wno-unused-parameter
        -Wno-unused-but-set-variable
        -Wno-sign-compare
        -Wno-parentheses
    )
    set(GENERATED_LIB_TARGET t3b_generated_code)
endif()

set(HOST_SOURCES
    iso9660_reader.cpp
    hle_io.cpp
    hle_ctrl.cpp
    hle_system.cpp
    psp_ge.cpp
    psp_sas.cpp
    hle_runtime_bind.cpp
    aaudio_backend.cpp
    gles3_renderer.cpp
    native_bridge.cpp
)

add_library(3rdbirthday SHARED ${HOST_SOURCES})

target_include_directories(3rdbirthday PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

if(PSPRECOMP_HAS_GENERATED_GAME_CODE)
    target_compile_definitions(3rdbirthday PRIVATE PSPRECOMP_HAS_GAME_CODE=1)
    target_include_directories(3rdbirthday PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/generated")
else()
    target_compile_definitions(3rdbirthday PRIVATE PSPRECOMP_HAS_GAME_CODE=0)
endif()

if(PSPRECOMP_DIR AND EXISTS "${PSPRECOMP_DIR}/include")
    target_include_directories(3rdbirthday PRIVATE "${PSPRECOMP_DIR}/include")
    target_compile_definitions(3rdbirthday PRIVATE HAVE_PSPRECOMP_HEADERS=1)
endif()

if(GENERATED_LIB_TARGET)
    target_link_libraries(3rdbirthday PRIVATE
        -Wl,--whole-archive ${GENERATED_LIB_TARGET} -Wl,--no-whole-archive
    )
endif()

if(PSPRECOMP_CORE_TARGET)
    target_link_libraries(3rdbirthday PRIVATE ${PSPRECOMP_CORE_TARGET})
endif()

# Enforce strict OpenGL ES 3.0 ABI (no Adreno/Turnip-specific libraries)
target_link_libraries(3rdbirthday PRIVATE
    GLESv3
    EGL
    aaudio
    android
    log
    z
)

target_compile_options(3rdbirthday PRIVATE
    -O3
    -fno-strict-aliasing
    -fomit-frame-pointer
    -fvisibility=hidden
)

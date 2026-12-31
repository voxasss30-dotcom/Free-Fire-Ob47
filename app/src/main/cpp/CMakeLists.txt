cmake_minimum_required(VERSION 3.22.1)
project(the_3rd_birthday_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Optional path passed by GitHub Actions (-DPSPRECOMP_DIR=...) pointing to cloned PSPRecomp
set(PSPRECOMP_DIR "" CACHE PATH "Path to PSPRecomp repository root")

# Generated C++ sources emitted by psp_recomp from the real decrypted BOOT.BIN/EBOOT.BIN
set(PSPRECOMP_HAS_GENERATED_GAME_CODE OFF)
set(PSPRECOMP_GENERATED_SOURCES "")
set(GENERATED_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/generated/generated_sources.cmake")
if(EXISTS "${GENERATED_MANIFEST}")
    include("${GENERATED_MANIFEST}")
    message(STATUS "Loaded generated PSPRecomp manifest: ${GENERATED_MANIFEST}")
else()
    message(WARNING "No generated_sources.cmake found yet. Run scripts/run_psprecomp.sh with a decrypted BOOT.BIN/EBOOT.BIN.")
endif()

set(HOST_SOURCES
    iso9660_reader.cpp
    hle_io.cpp
    hle_ctrl.cpp
    gles3_renderer.cpp
    native_bridge.cpp
)

add_library(3rdbirthday SHARED
    ${HOST_SOURCES}
    ${PSPRECOMP_GENERATED_SOURCES}
)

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

# Enforce strict OpenGL ES 3.0 ABI (no Adreno/Turnip-specific libraries)
target_link_libraries(3rdbirthday PRIVATE
    GLESv3
    EGL
    android
    log
    z
)

target_compile_options(3rdbirthday PRIVATE
    -O2
    -fno-strict-aliasing
    -fvisibility=hidden
)

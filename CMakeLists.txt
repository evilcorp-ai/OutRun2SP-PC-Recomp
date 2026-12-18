cmake_minimum_required(VERSION 3.25)
project(outrun2sp_recomp LANGUAGES C CXX)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated")
set(GENERATED_SOURCES_CMAKE "${GENERATED_DIR}/sources.cmake")

if(NOT EXISTS "${GENERATED_SOURCES_CMAKE}")
    message(FATAL_ERROR "Missing ${GENERATED_SOURCES_CMAKE}. Run 'python tools/recomp/codegen.py' first.")
endif()

include("${GENERATED_SOURCES_CMAKE}")

set(RUNTIME_SOURCES
    src/recomp/dispatch.cpp
    src/runtime/guest_mem.cpp
    src/runtime/posix_shim.cpp
    src/runtime/gl_shim.cpp
    src/runtime/sega_audio.cpp
    src/runtime/input.cpp
    src/runtime/wheel_dinput.cpp
    src/runtime/lindbergh_hw.cpp
)

add_library(outrun2sp_core STATIC
    ${RUNTIME_SOURCES}
    ${RECOMP_GENERATED_SOURCES}
)

target_include_directories(outrun2sp_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${GENERATED_DIR}"
)

if(MSVC)
    target_compile_options(outrun2sp_core PRIVATE /MP /bigobj)
    # Suppress noisy codegen warnings only on auto-generated C files
    set_source_files_properties(${RECOMP_GENERATED_SOURCES} PROPERTIES
        COMPILE_OPTIONS "/W1;/wd4100;/wd4101;/wd4102;/wd4146;/wd4244;/wd4267;/wd4305;/wd4554;/wd4996"
    )
    # recomp_083.c contains three ~8,300-line Sofdec MPEG decoder functions that stall MSVC /O2
    set_source_files_properties("${GENERATED_DIR}/recomp_083.c" PROPERTIES
        COMPILE_OPTIONS "/Od;/W1;/wd4100;/wd4101;/wd4102;/wd4146;/wd4244;/wd4267;/wd4305;/wd4554;/wd4996"
    )
    set_source_files_properties(${RUNTIME_SOURCES} PROPERTIES
        COMPILE_OPTIONS "/W3;/wd4996"
    )
    target_compile_definitions(outrun2sp_core PUBLIC _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

target_link_libraries(outrun2sp_core PUBLIC
    opengl32
    glu32
    ws2_32
    winmm
    dinput8
    dxguid
    user32
    gdi32
)

add_executable(outrun2sp src/main.cpp src/outrun2sp.manifest)
target_link_libraries(outrun2sp PRIVATE outrun2sp_core)
if(MSVC)
    target_compile_options(outrun2sp PRIVATE /W3 /wd4996)
endif()

add_executable(test_recomp_runtime tests/test_recomp_runtime.cpp)
target_link_libraries(test_recomp_runtime PRIVATE outrun2sp_core)
if(MSVC)
    target_compile_options(test_recomp_runtime PRIVATE /W3 /wd4996)
endif()

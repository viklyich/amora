# Build on Windows x64 with CMake 3.28+, Ninja, and the LLVM-MinGW x64 tools on PATH.
# cmake --preset windows-release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_RC_COMPILER=llvm-windres
# cmake --build --preset windows-release
# cmake --install out/release --prefix out/stage
cmake_minimum_required(VERSION 3.28)
project(amora VERSION 0.2.2 LANGUAGES C CXX RC)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "amora targets 64-bit Windows.")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

include(FetchContent)
FetchContent_Declare(libraw
    URL https://codeload.github.com/LibRaw/LibRaw/tar.gz/refs/tags/0.22.3
    URL_HASH SHA256=7edf96c5b70cff88980a02ab0fc8af125cb6a4a377985573c654439d9d02355c)
FetchContent_MakeAvailable(libraw)

# The pinned source ships a Makefile. Use its source tree, omitting the
# separately licensed and optional Phocus integration translation units.
file(GLOB_RECURSE raw_sources "${libraw_SOURCE_DIR}/src/*.cpp")
list(FILTER raw_sources EXCLUDE REGEX "_ph\\.cpp$")
add_library(raw STATIC ${raw_sources})
target_include_directories(raw SYSTEM PUBLIC "${libraw_SOURCE_DIR}")
target_compile_definitions(raw PUBLIC LIBRAW_NODLL PRIVATE _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
target_link_libraries(raw PRIVATE ws2_32)

foreach(tool ANIM_UTILS CWEBP DWEBP GIF2WEBP IMG2WEBP VWEBP WEBPINFO LIBWEBPMUX WEBPMUX EXTRAS)
    set(WEBP_BUILD_${tool} OFF CACHE BOOL "" FORCE)
endforeach()
set(WEBP_USE_THREAD OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(libwebp
    URL https://codeload.github.com/webmproject/libwebp/tar.gz/refs/tags/v1.6.0
    URL_HASH SHA256=93a852c2b3efafee3723efd4636de855b46f9fe1efddd607e1f42f60fc8f2136
    EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(libwebp)

add_library(qview_decode STATIC src/decode.cpp src/raster.cpp src/raw.cpp src/webp.cpp)
target_link_libraries(qview_decode PUBLIC windowscodecs ole32 uuid
    PRIVATE raw webpdemux webpdecoder)
add_executable(amora WIN32 src/viewer.cpp res/viewer.rc)
target_link_libraries(amora PRIVATE qview_decode shell32 user32 gdi32 dwmapi advapi32 uxtheme)
add_executable(amora-codec src/codec_main.cpp src/encode.cpp res/codec.rc)
target_link_libraries(amora-codec PRIVATE qview_decode shlwapi oleaut32 webp)
target_include_directories(amora PRIVATE res)
target_include_directories(amora-codec PRIVATE res)

foreach(target qview_decode amora amora-codec)
    if(MSVC)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/utf-8>)
    else()
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>)
    endif()
endforeach()
if(MSVC)
    target_link_options(amora PRIVATE /MANIFEST:NO)
    target_link_options(amora-codec PRIVATE /MANIFEST:NO)
endif()
if(MINGW)
    target_link_options(amora PRIVATE -municode -static)
    target_link_options(amora-codec PRIVATE -municode -static)
endif()

install(TARGETS amora amora-codec RUNTIME DESTINATION ".")
install(FILES NOTICE DESTINATION ".")
install(FILES LICENSE LICENSES/LLVM-MinGW.txt DESTINATION licenses)
install(FILES "${libraw_SOURCE_DIR}/LICENSE.CDDL" "${libraw_SOURCE_DIR}/LICENSE.LGPL"
    "${libraw_SOURCE_DIR}/COPYRIGHT" DESTINATION licenses/LibRaw)
install(FILES "${libwebp_SOURCE_DIR}/COPYING" "${libwebp_SOURCE_DIR}/PATENTS"
    "${libwebp_SOURCE_DIR}/AUTHORS" DESTINATION licenses/libwebp)

cmake_minimum_required(VERSION 3.28)
project(amora VERSION 0.3.2 LANGUAGES C CXX RC)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "amora targets 64-bit Windows.")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

if(MINGW)
    add_compile_options(-ffunction-sections -fdata-sections -mguard=cf)
    add_link_options(-mguard=cf -Wl,--gc-sections $<$<CONFIG:Release>:-s>)
endif()
if(AMORA_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

include(FetchContent)
FetchContent_Declare(libraw
    URL https://codeload.github.com/LibRaw/LibRaw/tar.gz/refs/tags/0.22.3
    URL_HASH SHA256=7edf96c5b70cff88980a02ab0fc8af125cb6a4a377985573c654439d9d02355c)
FetchContent_MakeAvailable(libraw)

file(GLOB_RECURSE raw_sources "${libraw_SOURCE_DIR}/src/*.cpp")
list(FILTER raw_sources EXCLUDE REGEX "_ph\.cpp$")
set(raw_process "${libraw_SOURCE_DIR}/src/postprocessing/dcraw_process.cpp")
list(REMOVE_ITEM raw_sources "${raw_process}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${raw_process}")
file(READ "${raw_process}" raw_process_source)
set(raw_process_transfer [=[    int rc = raw2image_ex(subtract_inline); // allocate imgdata.image and copy data!
	if (rc != LIBRAW_SUCCESS)
		return rc;]=])
string(FIND "${raw_process_source}" "${raw_process_transfer}" raw_process_transfer_index)
if(raw_process_transfer_index EQUAL -1)
    message(FATAL_ERROR "LibRaw's sensor transfer has changed.")
endif()
string(REPLACE "../../internal/libraw_cxx_defs.h" "internal/libraw_cxx_defs.h" raw_process_source "${raw_process_source}")
string(REPLACE "${raw_process_transfer}" "${raw_process_transfer}
    if (imgdata.rawdata.raw_alloc) {
      free(imgdata.rawdata.raw_alloc);
      imgdata.rawdata.raw_alloc = nullptr;
      imgdata.rawdata.raw_image = nullptr;
      imgdata.rawdata.color3_image = nullptr;
      imgdata.rawdata.color4_image = nullptr;
      imgdata.rawdata.float_image = nullptr;
      imgdata.rawdata.float3_image = nullptr;
      imgdata.rawdata.float4_image = nullptr;
    }" raw_process_source "${raw_process_source}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/dcraw_process.cpp" CONTENT "${raw_process_source}")
list(APPEND raw_sources "${CMAKE_CURRENT_BINARY_DIR}/dcraw_process.cpp")
add_library(raw STATIC ${raw_sources})
target_include_directories(raw SYSTEM PUBLIC "${libraw_SOURCE_DIR}")
target_compile_definitions(raw PUBLIC LIBRAW_NODLL PRIVATE _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
target_link_libraries(raw PRIVATE ws2_32)

foreach(tool ANIM_UTILS CWEBP DWEBP GIF2WEBP IMG2WEBP VWEBP WEBPINFO LIBWEBPMUX WEBPMUX EXTRAS)
    set(WEBP_BUILD_${tool} OFF CACHE BOOL "" FORCE)
endforeach()
set(WEBP_USE_THREAD ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(libwebp
    URL https://codeload.github.com/webmproject/libwebp/tar.gz/refs/tags/v1.6.0
    URL_HASH SHA256=93a852c2b3efafee3723efd4636de855b46f9fe1efddd607e1f42f60fc8f2136
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(libwebp)

set(ZLIB_BUILD_TESTING OFF)
set(ZLIB_BUILD_SHARED OFF)
set(ZLIB_INSTALL OFF)
FetchContent_Declare(zlib
    URL https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.gz
    URL_HASH SHA256=02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(zlib)

foreach(resource viewer.rc viewer.manifest codec.manifest)
    configure_file(res/${resource}.in res/${resource} @ONLY)
endforeach()

add_library(qview_decode STATIC src/animation.cpp src/decode.cpp src/gain_map.cpp src/hdr.cpp src/hdr_png.cpp src/heic_hdr.cpp src/plain.cpp src/raster.cpp src/raw.cpp src/webp.cpp)
target_link_libraries(qview_decode PUBLIC windowscodecs ole32 uuid mfplat mfuuid
    PRIVATE raw webpdemux webpdecoder ZLIB::ZLIBSTATIC)
add_executable(amora WIN32 src/hdr_view.cpp src/update.cpp src/viewer.cpp "${CMAKE_CURRENT_BINARY_DIR}/res/viewer.rc")
target_link_libraries(amora PRIVATE qview_decode shell32 user32 gdi32 dwmapi advapi32 d2d1 d3d11 dxgi winhttp)
target_compile_definitions(amora PRIVATE "AMORA_VERSION=L\"${PROJECT_VERSION}\"")
add_executable(amora-codec src/codec_main.cpp src/encode.cpp res/codec.rc)
target_link_libraries(amora-codec PRIVATE qview_decode oleaut32 webp)
target_include_directories(amora PRIVATE res "${CMAKE_CURRENT_BINARY_DIR}/res")
target_include_directories(amora-codec PRIVATE res "${CMAKE_CURRENT_BINARY_DIR}/res")

foreach(target qview_decode amora amora-codec)
    if(MSVC)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/utf-8>)
    else()
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic;-Wshadow;-Wconversion;-Wsign-conversion;-Wold-style-cast;-Wcast-qual;-Wnon-virtual-dtor;-Woverloaded-virtual;-Wnull-dereference;-Wformat=2;-Wextra-semi>)
    endif()
    set_target_properties(${target} PROPERTIES COMPILE_WARNING_AS_ERROR ON)
endforeach()
if(MSVC)
    target_link_options(amora PRIVATE /MANIFEST:NO)
    target_link_options(amora-codec PRIVATE /MANIFEST:NO)
endif()
if(MINGW)
    target_link_options(amora PRIVATE -municode -static)
    foreach(library d2d1 d3d11 dxgi mfplat shell32 winhttp ws2_32)
        target_link_options(amora PRIVATE -Wl,--delayload=${library}.dll)
    endforeach()
    target_link_libraries(amora PRIVATE delayimp)
    target_link_options(amora-codec PRIVATE -municode -static)
endif()

set(sources animation.cpp codec_main.cpp decode.cpp encode.cpp gain_map.cpp hdr.cpp hdr_png.cpp hdr_view.cpp heic_hdr.cpp plain.cpp raster.cpp raw.cpp update.cpp viewer.cpp webp.cpp)
list(TRANSFORM sources PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/src/")
set(headers "${CMAKE_CURRENT_SOURCE_DIR}/src/hdr_view.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/image.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/update.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/windows_codec.h")
find_program(CLANG_FORMAT clang-format)
find_program(CLANG_TIDY clang-tidy)
find_program(CPPCHECK cppcheck)
if(CLANG_FORMAT AND CLANG_TIDY AND CPPCHECK)
    add_custom_target(check
        COMMAND "${CLANG_FORMAT}" --dry-run --Werror ${sources} ${headers}
        COMMAND "${CLANG_TIDY}" -p "${CMAKE_BINARY_DIR}" --quiet ${sources}
        COMMAND "${CPPCHECK}" "--project=${CMAKE_BINARY_DIR}/compile_commands.json" "--file-filter=${CMAKE_CURRENT_SOURCE_DIR}/src/*"
            --enable=warning,performance,portability --check-level=exhaustive --library=windows --inline-suppr
            --suppress=missingIncludeSystem "--suppress=*:*/_deps/*" --error-exitcode=1 --quiet
        COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure --no-tests=ignore
        DEPENDS amora amora-codec
        VERBATIM)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(../tests tests)
endif()

install(TARGETS amora amora-codec RUNTIME DESTINATION ".")
install(FILES NOTICE DESTINATION ".")
install(FILES LICENSE LICENSES/LLVM-MinGW.txt DESTINATION licenses)
install(FILES "${libraw_SOURCE_DIR}/LICENSE.CDDL" "${libraw_SOURCE_DIR}/LICENSE.LGPL"
    "${libraw_SOURCE_DIR}/COPYRIGHT" DESTINATION licenses/LibRaw)
install(FILES "${libwebp_SOURCE_DIR}/COPYING" "${libwebp_SOURCE_DIR}/PATENTS"
    "${libwebp_SOURCE_DIR}/AUTHORS" DESTINATION licenses/libwebp)
install(FILES "${zlib_SOURCE_DIR}/LICENSE" DESTINATION licenses/zlib)

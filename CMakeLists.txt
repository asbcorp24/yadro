cmake_minimum_required(VERSION 3.20)
project(yadro VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Keep the old option name for compatibility with existing build commands.
# The fallback no longer uses FetchContent: under MSYS2/UCRT64 a nested
# FetchContent/Ninja build can mix cmd.exe and /bin/sh path semantics.
option(YADRO_FETCH_DEPS "Download pinned header-only dependencies when system packages are unavailable" ON)
option(YADRO_VENDOR_WEB_DEPS "Download pinned web dependencies into data/static/vendor for offline runtime" ON)
option(YADRO_WITH_CEF "Build REMOTION fullscreen Chromium shell using a local CEF binary distribution" OFF)
option(YADRO_WITH_RPLIDAR_S2E "Build RPLIDAR S2E Ethernet/UDP support using the SLAMTEC SDK" OFF)
set(CEF_ROOT "" CACHE PATH "Path to an unpacked CEF binary distribution")
set(RPLIDAR_SDK_ROOT "" CACHE PATH "Path to a cloned SLAMTEC rplidar_sdk repository")

find_package(Threads REQUIRED)

set(YADRO_DEPS_DIR "${CMAKE_BINARY_DIR}/_deps/yadro_headers")

function(yadro_download_file url output_file)
    if(EXISTS "${output_file}")
        return()
    endif()

    get_filename_component(output_dir "${output_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${output_dir}")
    set(tmp_file "${output_file}.download")

    message(STATUS "Downloading dependency: ${url}")
    file(DOWNLOAD
        "${url}"
        "${tmp_file}"
        STATUS download_status
        TLS_VERIFY ON
        SHOW_PROGRESS
    )
    list(GET download_status 0 download_code)
    list(GET download_status 1 download_message)
    if(NOT download_code EQUAL 0)
        file(REMOVE "${tmp_file}")
        message(FATAL_ERROR "Failed to download ${url}: ${download_message}")
    endif()
    file(RENAME "${tmp_file}" "${output_file}")
endfunction()

find_package(nlohmann_json 3.11 CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    if(NOT YADRO_FETCH_DEPS)
        message(FATAL_ERROR
            "nlohmann_json not found. On MSYS2/UCRT64 install it with: "
            "pacman -S mingw-w64-ucrt-x86_64-nlohmann-json")
    endif()

    set(YADRO_JSON_HEADER "${YADRO_DEPS_DIR}/nlohmann/include/nlohmann/json.hpp")
    yadro_download_file(
        "https://raw.githubusercontent.com/nlohmann/json/v3.11.3/single_include/nlohmann/json.hpp"
        "${YADRO_JSON_HEADER}"
    )
    add_library(yadro_nlohmann_json INTERFACE)
    target_include_directories(yadro_nlohmann_json INTERFACE
        "${YADRO_DEPS_DIR}/nlohmann/include")
    add_library(nlohmann_json::nlohmann_json ALIAS yadro_nlohmann_json)
endif()

find_package(httplib CONFIG QUIET)
if(NOT httplib_FOUND)
    if(NOT YADRO_FETCH_DEPS)
        message(FATAL_ERROR
            "cpp-httplib not found and dependency downloads are disabled. "
            "Enable YADRO_FETCH_DEPS or provide httplibConfig.cmake.")
    endif()

    set(YADRO_HTTPLIB_HEADER "${YADRO_DEPS_DIR}/httplib/include/httplib.h")
    yadro_download_file(
        "https://raw.githubusercontent.com/yhirose/cpp-httplib/v0.15.3/httplib.h"
        "${YADRO_HTTPLIB_HEADER}"
    )
    add_library(yadro_httplib INTERFACE)
    target_include_directories(yadro_httplib INTERFACE
        "${YADRO_DEPS_DIR}/httplib/include")
    add_library(httplib::httplib ALIAS yadro_httplib)
endif()

# Bootstrap is copied into the static tree so the control panel has no CDN or
# Internet dependency at runtime. The version is pinned for reproducibility.
if(YADRO_VENDOR_WEB_DEPS)
    set(YADRO_BOOTSTRAP_DIR "${CMAKE_SOURCE_DIR}/data/static/vendor/bootstrap")
    yadro_download_file(
        "https://raw.githubusercontent.com/twbs/bootstrap/v5.3.3/dist/css/bootstrap.min.css"
        "${YADRO_BOOTSTRAP_DIR}/bootstrap.min.css"
    )
    yadro_download_file(
        "https://raw.githubusercontent.com/twbs/bootstrap/v5.3.3/dist/js/bootstrap.bundle.min.js"
        "${YADRO_BOOTSTRAP_DIR}/bootstrap.bundle.min.js"
    )
endif()

set(YADRO_CORE_SOURCES
    src/treadmill.cpp
    src/plc200_driver.cpp
    src/protocols.cpp
    src/rplidar_s2e.cpp
    src/web_server.cpp
)

if(YADRO_WITH_RPLIDAR_S2E)
    if(NOT RPLIDAR_SDK_ROOT OR NOT EXISTS "${RPLIDAR_SDK_ROOT}/sdk/include/sl_lidar.h")
        message(FATAL_ERROR
            "YADRO_WITH_RPLIDAR_S2E=ON requires RPLIDAR_SDK_ROOT to point to the "
            "SLAMTEC rplidar_sdk repository. Example: "
            "-DRPLIDAR_SDK_ROOT=C:/dev/rplidar_sdk")
    endif()

    # Match the source set used by the official SDK Makefile. Do not compile
    # legacy rplidar_driver.cpp together with sl_lidar_driver.cpp.
    set(RPLIDAR_SDK_SOURCES
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_lidar_driver.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/hal/thread.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_crc.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_serial_channel.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_lidarprotocol_codec.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_async_transceiver.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_tcp_channel.cpp"
        "${RPLIDAR_SDK_ROOT}/sdk/src/sl_udp_channel.cpp"
    )
    file(GLOB_RECURSE RPLIDAR_DATAUNPACKER_SOURCES CONFIGURE_DEPENDS
        "${RPLIDAR_SDK_ROOT}/sdk/src/dataunpacker/*.cpp")
    list(APPEND RPLIDAR_SDK_SOURCES ${RPLIDAR_DATAUNPACKER_SOURCES})

    if(WIN32)
        list(APPEND RPLIDAR_SDK_SOURCES
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/win32/net_serial.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/win32/net_socket.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/win32/timer.cpp")
    elseif(APPLE)
        list(APPEND RPLIDAR_SDK_SOURCES
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/macOS/net_serial.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/macOS/net_socket.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/macOS/timer.cpp")
    else()
        list(APPEND RPLIDAR_SDK_SOURCES
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/linux/net_serial.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/linux/net_socket.cpp"
            "${RPLIDAR_SDK_ROOT}/sdk/src/arch/linux/timer.cpp")
    endif()

    add_library(rplidar_sdk STATIC ${RPLIDAR_SDK_SOURCES})
    target_include_directories(rplidar_sdk PUBLIC
        "${RPLIDAR_SDK_ROOT}/sdk/include"
        "${RPLIDAR_SDK_ROOT}/sdk/src"
        "${RPLIDAR_SDK_ROOT}/sdk/src/dataunpacker"
        "${RPLIDAR_SDK_ROOT}/sdk/src/dataunpacker/unpacker")
    target_compile_definitions(rplidar_sdk PRIVATE _USE_MATH_DEFINES)

    if(MSVC)
        # CEF's target properties build the desktop shell with the static MSVC
        # runtime (/MT, /MTd). Build the SLAMTEC SDK with the same runtime or
        # the final link fails with LNK2038 RuntimeLibrary MD vs MT.
        set_property(TARGET rplidar_sdk PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()

    if(WIN32)
        # The upstream SDK's legacy HAL checks WIN32/WIN64 instead of MSVC's
        # native _WIN32/_WIN64 macros in hal/types.h.
        target_compile_definitions(rplidar_sdk PRIVATE WIN32)
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            target_compile_definitions(rplidar_sdk PRIVATE WIN64)
        endif()
        target_link_libraries(rplidar_sdk PUBLIC ws2_32)
    endif()
endif()

add_executable(yadro
    src/main.cpp
    ${YADRO_CORE_SOURCES}
)

target_include_directories(yadro PRIVATE src)
target_link_libraries(yadro PRIVATE Threads::Threads nlohmann_json::nlohmann_json httplib::httplib)
if(YADRO_WITH_RPLIDAR_S2E)
    target_compile_definitions(yadro PRIVATE YADRO_RPLIDAR_S2E_SDK=1)
    target_link_libraries(yadro PRIVATE rplidar_sdk)
endif()

if(WIN32)
    target_link_libraries(yadro PRIVATE ws2_32)
endif()

if(MINGW)
    # Ship the core executable without a runtime dependency on the
    # machine's potentially stale libwinpthread/libstdc++ DLLs.
    target_link_options(yadro PRIVATE -static)
endif()

if(MSVC)
    target_compile_options(yadro PRIVATE /EHsc /W4 /permissive-)
else()
    target_compile_options(yadro PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(YADRO_WITH_CEF)
    if(CMAKE_VERSION VERSION_LESS 3.21)
        message(FATAL_ERROR "CEF integration requires CMake 3.21 or newer")
    endif()
    if(NOT CEF_ROOT OR NOT EXISTS "${CEF_ROOT}/cmake/FindCEF.cmake")
        message(FATAL_ERROR
            "YADRO_WITH_CEF=ON requires CEF_ROOT to point to an unpacked CEF binary distribution. "
            "Example: -DCEF_ROOT=C:/dev/cef_binary_..._windows64")
    endif()
    if(WIN32 AND NOT MSVC)
        message(FATAL_ERROR
            "The REMOTION CEF shell on Windows must be built with the Visual Studio 2022/MSVC toolchain. "
            "Keep using MSYS2/UCRT64 for the core-only yadro target, or configure a separate MSVC build for CEF.")
    endif()

    list(APPEND CMAKE_MODULE_PATH "${CEF_ROOT}/cmake")
    find_package(CEF REQUIRED)

    # FindCEF.cmake exposes the Debug/Release libcef import libraries as file
    # paths. Create the standard logical target before linking the application;
    # otherwise CMake treats "libcef_lib" as a literal filename and MSVC looks
    # for a non-existent libcef_lib.lib.
    ADD_LOGICAL_TARGET("libcef_lib" "${CEF_LIB_DEBUG}" "${CEF_LIB_RELEASE}")

    add_subdirectory("${CEF_LIBCEF_DLL_WRAPPER_PATH}" libcef_dll_wrapper)

    add_executable(remotion
        src/remotion_shell.cpp
        ${YADRO_CORE_SOURCES}
    )
    target_include_directories(remotion PRIVATE src "${CEF_ROOT}")
    target_link_libraries(remotion PRIVATE
        Threads::Threads
        nlohmann_json::nlohmann_json
        httplib::httplib
        libcef_lib
        libcef_dll_wrapper
        ${CEF_STANDARD_LIBS}
    )
    add_dependencies(remotion libcef_dll_wrapper)
    if(YADRO_WITH_RPLIDAR_S2E)
        target_compile_definitions(remotion PRIVATE YADRO_RPLIDAR_S2E_SDK=1)
        target_link_libraries(remotion PRIVATE rplidar_sdk)
    endif()
    SET_EXECUTABLE_TARGET_PROPERTIES(remotion)

    if(WIN32)
        target_link_libraries(remotion PRIVATE ws2_32)
    endif()
    if(MSVC)
        # CEF's default target properties disable exception unwinding, while
        # cpp-httplib uses C++ exceptions internally. Re-enable /EHsc on the
        # application target after applying the CEF properties; otherwise CEF's
        # /WX promotes httplib warning C4530 to error C2220.
        target_compile_options(remotion PRIVATE /EHsc /W4 /permissive-)
    else()
        target_compile_options(remotion PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    # With the Ninja generator CEF_TARGET_OUT_DIR is not populated by a
    # multi-config IDE. Explicitly point it at the directory containing
    # remotion.exe so libcef.dll, .pak files and locales are copied next to the
    # executable instead of accidentally targeting the filesystem root.
    set(CEF_TARGET_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    COPY_FILES(remotion "${CEF_BINARY_FILES}" "${CEF_BINARY_DIR}" "${CEF_TARGET_OUT_DIR}")
    COPY_FILES(remotion "${CEF_RESOURCE_FILES}" "${CEF_RESOURCE_DIR}" "${CEF_TARGET_OUT_DIR}")

    install(TARGETS remotion RUNTIME DESTINATION .)
endif()

install(TARGETS yadro RUNTIME DESTINATION bin)
install(DIRECTORY data DESTINATION .)

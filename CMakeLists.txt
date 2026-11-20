cmake_minimum_required(VERSION 3.15)

# The version string lives only in src/version.cpp (return "x.y";)
file(READ src/version.cpp _version_cpp)
if(NOT _version_cpp MATCHES "return[ \t]+\"([^\"]+)\"")
    message(FATAL_ERROR "Cannot find version string in src/version.cpp")
endif()
set(MP4FPSMOD_VERSION ${CMAKE_MATCH_1})

project(mp4fpsmod VERSION ${MP4FPSMOD_VERSION} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Link the MSVC runtime statically, as vcproj/ does (/MT, /MTd)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

#
# Bundled mp4v2: static library, no utilities, no install rules
#
set(BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(BUILD_UTILS OFF CACHE BOOL "" FORCE)
set(MP4V2_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(mp4v2 EXCLUDE_FROM_ALL)

#
# mp4fpsmod
#
add_executable(mp4fpsmod
    src/main.cpp
    src/mp4filex.cpp
    src/mp4trackx.cpp
    src/mp4v2wrapper.cpp
    src/strcnv.cpp
    src/utf8_codecvt_facet.cpp
    src/version.cpp)

# main.cpp uses the bundled getopt.h whenever _MSC_VER is defined. That covers
# cl.exe, clang-cl, and clang --target=*-windows-msvc (which CMake does not
# report as MSVC, because its command line is GNU style).
if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    target_sources(mp4fpsmod PRIVATE src/getopt.c)
    target_compile_definitions(mp4fpsmod PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
if(MSVC)
    target_compile_options(mp4fpsmod PRIVATE /EHsc)
endif()

# mp4fpsmod uses libmp4v2's internal C++ API (#include "impl.h")
target_include_directories(mp4fpsmod PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/mp4v2/src)
target_link_libraries(mp4fpsmod PRIVATE mp4v2)

if(WIN32)
    # CommandLineToArgvW
    target_link_libraries(mp4fpsmod PRIVATE shell32)
endif()

include(GNUInstallDirs)
install(TARGETS mp4fpsmod RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES man/mp4fpsmod.1 DESTINATION "${CMAKE_INSTALL_MANDIR}/man1")

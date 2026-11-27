cmake_minimum_required(VERSION 3.16)
project(musicbox C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# iTunes-style library player for MP3/M4A/WAV and tracker modules
# (MOD/XM/S3M/IT). SDL3 + Dear ImGui for the UI, SQLite for the catalog.
# Vendored: Dear ImGui 1.92.4, SQLite amalgamation, dr_mp3, minimp4,
# pocketmod, stb_image(_write). libopenmpt and libfaad2 are optional runtime
# dependencies loaded with dlopen (no dev packages needed).

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(SDL3 IMPORTED_TARGET sdl3)
endif()
if(TARGET PkgConfig::SDL3)
    set(SDL3_LIB PkgConfig::SDL3)
else()
    find_package(SDL3 REQUIRED CONFIG)
    set(SDL3_LIB SDL3::SDL3)
endif()
find_package(Threads REQUIRED)

set(IMGUI_DIR ${CMAKE_SOURCE_DIR}/third_party/imgui)
add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/imgui_demo.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp ${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_link_libraries(imgui PUBLIC ${SDL3_LIB})

add_library(sqlite3 STATIC third_party/sqlite/sqlite3.c)
target_include_directories(sqlite3 PUBLIC third_party/sqlite)
target_compile_definitions(sqlite3 PRIVATE SQLITE_THREADSAFE=1 SQLITE_DQS=0
    SQLITE_DEFAULT_WAL_SYNCHRONOUS=1 SQLITE_OMIT_LOAD_EXTENSION)
target_link_libraries(sqlite3 PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)

add_executable(musicbox
    src/main.cpp
    src/ui.cpp
    src/catalog.cpp
    src/importer.cpp
    src/probe.cpp
    src/audiotags.cpp
    src/openmpt.cpp
    src/playback.cpp
    src/images.cpp
    src/pocketmod_impl.c
)
target_link_libraries(musicbox PRIVATE imgui sqlite3 Threads::Threads ${CMAKE_DL_LIBS})
if(NOT MSVC)
    target_compile_options(musicbox PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
endif()

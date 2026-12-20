cmake_minimum_required(VERSION 3.24)

project(libram LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
find_package(Threads REQUIRED)

# godot-cpp: pin the 4.8-stable sync commit. A local checkout can be supplied with
# -DGODOT_CPP_DIR=/path/to/godot-cpp to avoid a fresh clone.
set(GODOTCPP_API_VERSION "4.8" CACHE STRING "Godot API version used to generate bindings")
set(GODOTCPP_TARGET "template_release" CACHE STRING "godot-cpp build target")
set(GODOT_CPP_DIR "" CACHE PATH "Optional existing godot-cpp checkout")
if(GODOT_CPP_DIR)
    add_subdirectory("${GODOT_CPP_DIR}" "${CMAKE_BINARY_DIR}/godot-cpp")
else()
    include(FetchContent)
    FetchContent_Declare(
        godot-cpp
        GIT_REPOSITORY https://github.com/godotengine/godot-cpp.git
        GIT_TAG 7d69bf214ce5f4bd2a75ce9047f606bdd536e679
    )
    FetchContent_MakeAvailable(godot-cpp)
endif()

# V8 is supplied as a static library. The README explains where to get the
# libnode bundle used by this project (Node 24's V8 + ICU, one archive).
set(V8_INCLUDE_DIR "" CACHE PATH "Directory containing v8.h and libplatform/libplatform.h")
set(V8_LIBRARY "" CACHE FILEPATH "Static V8 library to link")
if(NOT V8_INCLUDE_DIR OR NOT V8_LIBRARY)
    message(FATAL_ERROR "Set -DV8_INCLUDE_DIR=<dir> and -DV8_LIBRARY=<libnode.a> (see README.md)")
endif()

file(GLOB Libram_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

# Oxc-based TypeScript bridge. The Rust crate is built as a static library and
# linked into the GDExtension, so the editor-only TypeScript path has no
# separate runtime dependency.
set(TSBRIDGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tsbridge")
set(TSBRIDGE_TARGET_DIR "${CMAKE_BINARY_DIR}/tsbridge-target")
set(TSBRIDGE_LIB "${TSBRIDGE_TARGET_DIR}/release/liblibram_tsbridge.a")
add_custom_command(
    OUTPUT "${TSBRIDGE_LIB}"
    COMMAND ${CMAKE_COMMAND} -E env CARGO_TARGET_DIR=${TSBRIDGE_TARGET_DIR} cargo build --release --manifest-path "${TSBRIDGE_DIR}/Cargo.toml"
    DEPENDS "${TSBRIDGE_DIR}/Cargo.toml" "${TSBRIDGE_DIR}/Cargo.lock" "${TSBRIDGE_DIR}/src/lib.rs"
    COMMENT "Building Oxc TypeScript bridge"
    VERBATIM
)
add_custom_target(libram_tsbridge_build DEPENDS "${TSBRIDGE_LIB}")
add_library(libram_tsbridge STATIC IMPORTED GLOBAL)
set_target_properties(libram_tsbridge PROPERTIES IMPORTED_LOCATION "${TSBRIDGE_LIB}")

add_library(libram SHARED ${Libram_SOURCES})
target_include_directories(libram PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${V8_INCLUDE_DIR}")
add_dependencies(libram libram_tsbridge_build)
target_link_libraries(libram PRIVATE godot::cpp "${V8_LIBRARY}" libram_tsbridge)
# libnode's static archive expects the usual platform libraries; V8 itself needs threads.
target_link_libraries(libram PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(libram PRIVATE pthread dl m)
endif()
# v8::ValueSerializer::Delegate has no exported RTTI in libnode; compile only
# the V8 wrapper TU without RTTI to match its ABI.
target_compile_options(libram PRIVATE -fvisibility=hidden -fno-omit-frame-pointer)
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/v8_engine.cpp" PROPERTIES COMPILE_OPTIONS "-fno-rtti")
set_target_properties(libram PROPERTIES
    OUTPUT_NAME "liblibram.linux.x64"
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

install(TARGETS libram LIBRARY DESTINATION bin RUNTIME DESTINATION bin)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/addon/libram.gdextension" DESTINATION .)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/addon/libs/" DESTINATION libs)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/node-LICENSE" DESTINATION licenses)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/oxc-LICENSE" DESTINATION licenses)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/typings/godot.d.ts" "${CMAKE_CURRENT_SOURCE_DIR}/typings/libram.d.ts" DESTINATION typings)

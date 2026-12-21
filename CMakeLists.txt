cmake_minimum_required(VERSION 3.24)

project(libram LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    # Win64MD's wee8.lib is built with /MD; the Win32 wee8.lib is /MT.
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
    else()
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
endif()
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
# puerts/backend-v8 archive (V8 13.6.233.17) used by this project.
set(V8_INCLUDE_DIR "" CACHE PATH "Directory containing v8.h and libplatform/libplatform.h")
set(V8_LIBRARY "" CACHE FILEPATH "Static V8 library to link")
if(NOT V8_INCLUDE_DIR OR NOT V8_LIBRARY)
    message(FATAL_ERROR "Set -DV8_INCLUDE_DIR=<dir> and -DV8_LIBRARY=<libwee8.a> (see README.md)")
endif()

# Output basename in the bin/ folder. Release CI sets this explicitly so the
# same source produces one uniquely named binary per platform, e.g.
# liblibram.linux.x64, liblibram.windows.x64, liblibram.android.arm64.
set(LIBRAM_OUTPUT_NAME "" CACHE STRING "Base name of the built GDExtension library")
if(NOT LIBRAM_OUTPUT_NAME)
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        set(_libram_os windows)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(_libram_os macos)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
        set(_libram_os android)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(_libram_os ios)
    else()
        set(_libram_os linux)
    endif()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(_libram_arch arm64)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(armv7|armv7l|arm)$")
        set(_libram_arch arm32)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i686|x86)$")
        set(_libram_arch x86_32)
    else()
        set(_libram_arch x64)
    endif()
    set(LIBRAM_OUTPUT_NAME "liblibram.${_libram_os}.${_libram_arch}")
endif()

file(GLOB Libram_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

# Oxc-based TypeScript bridge. The Rust crate is built as a static library and
# linked into the GDExtension, so the editor-only TypeScript path has no
# separate runtime dependency.
set(TSBRIDGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tsbridge")
set(TSBRIDGE_TARGET_DIR "${CMAKE_BINARY_DIR}/tsbridge-target")
set(LIBRAM_RUST_TARGET "" CACHE STRING "Rust target triple for the tsbridge crate (for cross builds)")
if(WIN32)
    set(TSBRIDGE_FILE_NAME "libram_tsbridge.lib")
else()
    set(TSBRIDGE_FILE_NAME "liblibram_tsbridge.a")
endif()
if(LIBRAM_RUST_TARGET)
    set(TSBRIDGE_LIB "${TSBRIDGE_TARGET_DIR}/${LIBRAM_RUST_TARGET}/release/${TSBRIDGE_FILE_NAME}")
    set(TSBRIDGE_BUILD_TARGET --target "${LIBRAM_RUST_TARGET}")
else()
    set(TSBRIDGE_LIB "${TSBRIDGE_TARGET_DIR}/release/${TSBRIDGE_FILE_NAME}")
    set(TSBRIDGE_BUILD_TARGET "")
endif()
add_custom_command(
    OUTPUT "${TSBRIDGE_LIB}"
    COMMAND ${CMAKE_COMMAND} -E env CARGO_TARGET_DIR=${TSBRIDGE_TARGET_DIR} cargo build --release --manifest-path "${TSBRIDGE_DIR}/Cargo.toml" ${TSBRIDGE_BUILD_TARGET}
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

# The backend-v8 prebuilt leaves v8_enable_i18n_support off. Link the system
# ICU libraries into libram and expose an ICU-backed Intl bridge in
# src/icu_bridge.cpp (JavaScript-visible Intl constructors). Set
# -DLIBRAM_WITH_ICU=OFF for a build without ICU (Intl will be absent again).
option(LIBRAM_WITH_ICU "Link system ICU for the Intl/Unicode bridge" ON)
if(LIBRAM_WITH_ICU)
    find_package(ICU QUIET COMPONENTS uc i18n)
    if(ICU_FOUND)
        target_link_libraries(libram PRIVATE ICU::uc ICU::i18n)
        target_compile_definitions(libram PRIVATE LIBRAM_WITH_ICU=1)
    else()
        message(WARNING "ICU not found: building libram without the Intl bridge")
    endif()
endif()
# V8 itself needs threads; the static archive expects the usual platform libraries.
if(NOT ANDROID)
    target_link_libraries(libram PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
else()
    target_link_libraries(libram PRIVATE log)
endif()
if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(libram PRIVATE pthread dl m)
endif()

if(WIN32)
    # V8's Windows build and Rust's standard library need these system libraries.
    target_link_libraries(libram PRIVATE winmm dbghelp ntdll synchronization userenv ws2_32 advapi32 bcrypt ole32)
endif()
# V8 is built without RTTI; compile the V8 wrapper TU without RTTI to match
# its ABI (and silence the compiler mismatch).
target_compile_options(libram PRIVATE
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fvisibility=hidden>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-omit-frame-pointer>
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
)
if(WIN32)
    target_compile_definitions(libram PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/v8_engine.cpp" PROPERTIES COMPILE_OPTIONS
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-rtti>;$<$<CXX_COMPILER_ID:MSVC>:/GR->")
# Keep V8's internal symbols private when linking into a shared GDExtension.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    target_link_options(libram PRIVATE "-Wl,--exclude-libs,ALL")
endif()
set_target_properties(libram PROPERTIES
    OUTPUT_NAME "${LIBRAM_OUTPUT_NAME}"
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

install(TARGETS libram LIBRARY DESTINATION bin RUNTIME DESTINATION bin)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/addon/libram.gdextension" DESTINATION .)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/addon/libs/" DESTINATION libs)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/v8-LICENSE" DESTINATION licenses)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/oxc-LICENSE" DESTINATION licenses)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/typings/godot.d.ts" "${CMAKE_CURRENT_SOURCE_DIR}/typings/libram.d.ts" DESTINATION typings)

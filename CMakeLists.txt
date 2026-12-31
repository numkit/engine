cmake_minimum_required(VERSION 3.21)
project(numkit_engine VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    foreach(_ig_env "$ENV{USERPROFILE}" "$ENV{HOME}")
        if(NOT "${_ig_env}" STREQUAL "")
            file(TO_CMAKE_PATH "${_ig_env}/.numkit" _ig_pfx)
            list(APPEND CMAKE_IGNORE_PREFIX_PATH "${_ig_pfx}")
        endif()
    endforeach()
endif()

if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/MP> $<$<COMPILE_LANGUAGE:CXX>:/bigobj>)
else()
    add_compile_options(-Wall -Wextra -fPIC)
endif()

option(NUMKIT_WITH_SIMD   "Enable Highway SIMD acceleration" ON)
option(NUMKIT_BUILD_TESTS "Build pure numkit_engine GoogleTest suite" ON)

include(FetchContent)

# ── Local sibling keelcpp checkouts (when built standalone) ───────────────
foreach(_keel_pair
    "KEEL:keel"
    "KEEL_REGEX:regex"
    "KEEL_VMATH:vmath"
)
    string(REPLACE ":" ";" _keel_parts "${_keel_pair}")
    list(GET _keel_parts 0 _keel_var)
    list(GET _keel_parts 1 _keel_dir)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_${_keel_var})
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../keelcpp/${_keel_dir}/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_${_keel_var}
                "${CMAKE_CURRENT_SOURCE_DIR}/../../../../keelcpp/${_keel_dir}" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/${_keel_dir}/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_${_keel_var}
                "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/${_keel_dir}" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/${_keel_dir}/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_${_keel_var}
                "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/${_keel_dir}" CACHE PATH "")
        endif()
    endif()
endforeach()

# ── Pure L0 dependencies (keel, value, sys) ───────────────────────────────
if(NOT TARGET keel::keel)
    if(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL AND EXISTS "${FETCHCONTENT_SOURCE_DIR_KEEL}/CMakeLists.txt")
        set(KEEL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(KEEL_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(keel GIT_REPOSITORY https://github.com/keelcpp/keel.git GIT_TAG main)
        FetchContent_MakeAvailable(keel)
    else()
        find_package(keel QUIET CONFIG)
    endif()
endif()
foreach(_base_mod value sys)
    if(NOT TARGET numkit_${_base_mod})
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_base_mod}/CMakeLists.txt")
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../${_base_mod}" _deps/numkit_${_base_mod})
        else()
            FetchContent_Declare(
                numkit_${_base_mod}
                GIT_REPOSITORY https://github.com/numkit/${_base_mod}.git
                GIT_TAG main
            )
            FetchContent_MakeAvailable(numkit_${_base_mod})
        endif()
    endif()
endforeach()

# ── Pure L1 Language-Agnostic Host: numkit_engine ─────────────────────────
file(GLOB NUMKIT_ENGINE_SOURCES CONFIGURE_DEPENDS
    "src/common/*.cpp"
    "src/engine/*.cpp"
    "src/debug/*.cpp"
    "src/reactive/*.cpp"
)

add_library(numkit_engine STATIC ${NUMKIT_ENGINE_SOURCES})
add_library(numkit::engine ALIAS numkit_engine)

target_include_directories(numkit_engine
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(numkit_engine
    PUBLIC
        numkit_value
        numkit_sys
    PRIVATE
        keel::keel
)

if(NUMKIT_WITH_SIMD)
    target_compile_definitions(numkit_engine PUBLIC NUMKIT_WITH_SIMD=1)
endif()

if(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL
   AND EXISTS "${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelGuidelines.cmake"
   AND NOT COMMAND keel_enforce_guidelines)
    include("${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelGuidelines.cmake")
endif()

if(NOT EMSCRIPTEN AND NOT NUMKIT_STATIC_PLUGINS AND NOT KEEL_FREESTANDING)
    if(NOT TARGET numkit_value_c AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../value/src/c_api.cpp")
        add_library(numkit_value_c SHARED "${CMAKE_CURRENT_SOURCE_DIR}/../value/src/c_api.cpp")
        add_library(numkit::value_c ALIAS numkit_value_c)
        target_compile_definitions(numkit_value_c PRIVATE NUMKIT_VALUE_C_BUILD=1)
        target_link_libraries(numkit_value_c PUBLIC numkit_value)
    endif()
    add_library(numkit_engine_c SHARED src/c_api.cpp)
    add_library(numkit::engine_c ALIAS numkit_engine_c)
    target_compile_definitions(numkit_engine_c PRIVATE NUMKIT_C_BUILD=1)
    target_include_directories(numkit_engine_c
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_link_libraries(numkit_engine_c
        PUBLIC  numkit_value_c
        PRIVATE numkit_engine ${CMAKE_DL_LIBS}
    )
    if(APPLE)
        set_target_properties(numkit_engine_c PROPERTIES
            BUILD_RPATH "@loader_path;@loader_path/.."
            INSTALL_RPATH "@loader_path"
        )
    elseif(UNIX)
        set_target_properties(numkit_engine_c PROPERTIES
            BUILD_RPATH "$ORIGIN;$ORIGIN/.."
            INSTALL_RPATH "$ORIGIN"
        )
    endif()
endif()

if(COMMAND keel_enforce_guidelines AND NOT TARGET numkit_engine_keel_guidelines)
    set(_NK_ENGINE_GUIDELINE_DEFS "")
    if(MSVC)
        set(_NK_ENGINE_GUIDELINE_DEFS COMPILE_DEFINITIONS "__EXCEPTIONS=1")
    endif()
    keel_enforce_guidelines(numkit_engine
        SCOPE ALL
        BAN_STL ON
        BAN_RAW_INTS ALL
        BAN_RAW_FLOATS ALL
        ALLOW_STDEXCEPT OFF
        ALLOW_STDEXCEPT_IN_HEADERS OFF
        HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include"
        ALLOWED_ANGLE_PREFIXES "numkit/" "stem/"
        EXCLUDE_FILES "c_api\\.h$" "c_api\\.cpp$"
        STANDALONE_HEADERS ${NUMKIT_BUILD_TESTS}
        ${_NK_ENGINE_GUIDELINE_DEFS}
        WARNINGS OFF
    )
endif()

# ── Pure Engine Host Unit Tests ───────────────────────────────────────────
if(NUMKIT_BUILD_TESTS)
    enable_testing()

    if(NOT TARGET GTest::gtest_main)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.14.0
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(numkit_engine_test
        tests/cpp_api_test.cpp
    )
    target_include_directories(numkit_engine_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(numkit_engine_test PRIVATE
        numkit_engine
        GTest::gtest_main
    )
    if(MSVC)
        target_link_options(numkit_engine_test PRIVATE /STACK:8388608)
    endif()

    add_test(NAME numkit_engine_test COMMAND numkit_engine_test)
endif()

# ── Standalone Install Rules ──────────────────────────────────────────────
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(GNUInstallDirs)
    install(TARGETS numkit_engine
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
    if(TARGET numkit_engine_c)
        install(TARGETS numkit_engine_c
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        )
    endif()
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    )
endif()

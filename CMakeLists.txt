cmake_minimum_required(VERSION 3.21)
project(numkit_engine VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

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

# ── Pure L0 dependencies (value, sys) ─────────────────────────────────────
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

if(NOT TARGET keel::regex)
    find_package(keel_regex QUIET CONFIG)
    if(TARGET keel::keel_regex AND NOT TARGET keel::regex)
        add_library(keel::regex ALIAS keel::keel_regex)
    endif()
endif()
if(NOT TARGET keel::regex)
    FetchContent_Declare(keel_regex GIT_REPOSITORY https://github.com/keelcpp/regex.git GIT_TAG 2c31fc8c67af1dd79b712b08558242c82cde08d4)
    FetchContent_MakeAvailable(keel_regex)
endif()

# ── Pure L2 Language Runtime & VM: numkit_engine ──────────────────────────
file(GLOB NUMKIT_ENGINE_SOURCES CONFIGURE_DEPENDS
    "src/common/*.cpp"
    "src/frontend/*.cpp"
    "src/compiler/*.cpp"
    "src/vm/*.cpp"
    "src/engine/*.cpp"
    "src/lang/*.cpp"
    "src/debug/*.cpp"
    "src/reactive/*.cpp"
)

if(MSVC AND (CMAKE_SIZEOF_VOID_P EQUAL 8) AND (NOT CMAKE_GENERATOR_PLATFORM OR CMAKE_GENERATOR_PLATFORM STREQUAL "x64"))
    enable_language(ASM_MASM)
    list(APPEND NUMKIT_ENGINE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/engine/nk_ffi_win64.asm")
endif()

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
        keel::vmath
        keel::regex
)

if(NUMKIT_WITH_SIMD)
    target_compile_definitions(numkit_engine PUBLIC NUMKIT_WITH_SIMD=1)
endif()

# ── Pure Engine Unit Tests ────────────────────────────────────────────────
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

    add_library(nk_ffi_testlib SHARED tests/gtest/nk_ffi_testlib.cpp)

    add_executable(numkit_engine_test
        tests/cpp_api_test.cpp
        tests/gtest/dep_graph_test.cpp
        tests/gtest/engine_architecture_test.cpp
        tests/gtest/engine_runtime_test.cpp
        tests/gtest/lang_test.cpp
        tests/gtest/nk_frontend_test.cpp
        tests/gtest/nk_resolver_test.cpp
        tests/gtest/nk_resolver_flow_test.cpp
        tests/gtest/nk_resolver_reference_test.cpp
        tests/gtest/nk_vm_core_test.cpp
        tests/gtest/nk_vm_borrow_defer_test.cpp
        tests/gtest/nk_interop_debug_test.cpp
        tests/gtest/nk_stage2_json_bin_test.cpp
        tests/gtest/nk_task_ffi_test.cpp
        tests/gtest/vm_architecture_test.cpp
    )
    add_dependencies(numkit_engine_test nk_ffi_testlib)
    target_compile_definitions(numkit_engine_test PRIVATE
        NK_FFI_TESTLIB_PATH="$<TARGET_FILE:nk_ffi_testlib>"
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

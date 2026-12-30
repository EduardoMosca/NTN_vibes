cmake_minimum_required(VERSION 3.16)
project(ntn5g_channel_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_OPENCL "Enable OpenCL 3.0 GPU offload (Intel Arc Unified Memory)" ON)
option(ENABLE_NATIVE_ARCH "Enable -march=native (AVX2/FMA) for CPU DSP baseline" ON)
option(BUILD_TESTING "Build unit tests (GTest)" ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(ZMQ REQUIRED IMPORTED_TARGET libzmq)

find_package(Threads REQUIRED)

if(ENABLE_OPENCL)
    find_package(OpenCL)
    if(OpenCL_FOUND)
        message(STATUS "OpenCL enabled: ${OpenCL_VERSION_STRING}")
    else()
        message(WARNING "ENABLE_OPENCL=ON requested, but opencl-headers not found. Building CPU backend (install opencl-headers to enable Intel Arc GPU offload).")
    endif()
endif()

add_library(channel_engine_core STATIC
    src/fixed_delay_line.cpp
    src/dynamic_leo_dsp.cpp
    src/ntn_link_budget.cpp
    src/opencl_leo_dsp.cpp
    src/dual_sat_mixer.cpp
    src/telemetry_subscriber.cpp
    src/zmq_ipc_transport.cpp
)
target_include_directories(channel_engine_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(channel_engine_core PUBLIC
    PkgConfig::ZMQ
    Threads::Threads
)
target_compile_definitions(channel_engine_core PUBLIC
    NTN_KERNEL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/kernels/ntn_channel.cl"
)
target_compile_options(channel_engine_core PRIVATE -Wall -Wextra -Wpedantic)
if(ENABLE_NATIVE_ARCH AND NOT MSVC)
    target_compile_options(channel_engine_core PRIVATE -march=native)
    message(STATUS "Native arch enabled (-march=native)")
endif()

if(ENABLE_OPENCL AND OpenCL_FOUND)
    target_link_libraries(channel_engine_core PUBLIC OpenCL::OpenCL)
    target_compile_definitions(channel_engine_core PUBLIC NTN_HAS_OPENCL=1)
endif()

add_executable(channel_engine src/main.cpp)
target_link_libraries(channel_engine PRIVATE channel_engine_core)
target_compile_options(channel_engine PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bench_channel_engine bench/bench_channel_engine.cpp)
target_link_libraries(bench_channel_engine PRIVATE channel_engine_core)
target_compile_options(bench_channel_engine PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
    enable_testing()
    find_package(GTest REQUIRED)
    add_executable(test_fixed_delay_line tests/test_fixed_delay_line.cpp)
    target_link_libraries(test_fixed_delay_line PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME FixedDelayLineTest COMMAND test_fixed_delay_line)

    add_executable(test_dynamic_leo_dsp tests/test_dynamic_leo_dsp.cpp)
    target_link_libraries(test_dynamic_leo_dsp PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME DynamicLeoDspTest COMMAND test_dynamic_leo_dsp)

    add_executable(test_dual_sat_mixer tests/test_dual_sat_mixer.cpp)
    target_link_libraries(test_dual_sat_mixer PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME DualSatMixerTest COMMAND test_dual_sat_mixer)

    add_executable(test_ntn_link_budget tests/test_ntn_link_budget.cpp)
    target_link_libraries(test_ntn_link_budget PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME NtnLinkBudgetTest COMMAND test_ntn_link_budget)

    add_executable(test_multi_ue_3d tests/test_multi_ue_3d.cpp)
    target_link_libraries(test_multi_ue_3d PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME MultiUe3dTest COMMAND test_multi_ue_3d)

    add_executable(test_tr38811_profiles tests/test_tr38811_profiles.cpp)
    target_link_libraries(test_tr38811_profiles PRIVATE channel_engine_core GTest::gtest_main)
    add_test(NAME Tr38811ProfilesTest COMMAND test_tr38811_profiles)
endif()

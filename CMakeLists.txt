cmake_minimum_required(VERSION 3.25)

project(InferServe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(INFERSERVE_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(INFERSERVE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(INFERSERVE_BUILD_SERVER "Build the InferServe server and ONNX-dependent targets" ON)
set(INFERSERVE_ONNXRUNTIME_ROOT "" CACHE PATH "Root of a locally installed ONNX Runtime CPU package")

if(INFERSERVE_ENABLE_ASAN AND INFERSERVE_ENABLE_TSAN)
    message(FATAL_ERROR "AddressSanitizer and ThreadSanitizer cannot be enabled together")
endif()

add_library(inferserve_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(inferserve_warnings INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
    )
elseif(MSVC)
    target_compile_options(inferserve_warnings INTERFACE /W4 /WX)
else()
    message(FATAL_ERROR "Unsupported compiler for InferServe warning policy: ${CMAKE_CXX_COMPILER_ID}")
endif()

add_library(inferserve_sanitizers INTERFACE)

if(INFERSERVE_BUILD_SERVER)
    add_executable(inferserve
        src/main.cpp
        src/http_server.cpp
        src/server_runtime.cpp
        src/server_options.cpp
        src/completion_registry.cpp
    )
    set_target_properties(inferserve PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_include_directories(inferserve PRIVATE include)
    target_link_libraries(inferserve PRIVATE inferserve_warnings inferserve_sanitizers)

    if(INFERSERVE_ONNXRUNTIME_ROOT)
        set(_inferserve_onnxruntime_root "${INFERSERVE_ONNXRUNTIME_ROOT}")
    else()
        set(_inferserve_onnxruntime_root "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime-linux-x64-1.20.1")
    endif()
    find_path(INFERSERVE_ONNXRUNTIME_INCLUDE_DIR NAMES onnxruntime_c_api.h HINTS "${_inferserve_onnxruntime_root}/include" NO_DEFAULT_PATH)
    if(EXISTS "${_inferserve_onnxruntime_root}/lib/libonnxruntime.so.1.20.1")
        set(INFERSERVE_ONNXRUNTIME_LIBRARY "${_inferserve_onnxruntime_root}/lib/libonnxruntime.so.1.20.1")
    endif()
    if(INFERSERVE_ONNXRUNTIME_INCLUDE_DIR AND INFERSERVE_ONNXRUNTIME_LIBRARY)
        add_library(inferserve_onnxruntime UNKNOWN IMPORTED)
        set_target_properties(inferserve_onnxruntime PROPERTIES IMPORTED_LOCATION "${INFERSERVE_ONNXRUNTIME_LIBRARY}" INTERFACE_INCLUDE_DIRECTORIES "${INFERSERVE_ONNXRUNTIME_INCLUDE_DIR}")
        message(STATUS "Found ONNX Runtime: ${INFERSERVE_ONNXRUNTIME_LIBRARY}")
    else()
        message(FATAL_ERROR "ONNX Runtime CPU 1.20.1 is required when INFERSERVE_BUILD_SERVER is ON; run scripts/download_onnxruntime.sh or set INFERSERVE_ONNXRUNTIME_ROOT")
    endif()
    target_link_libraries(inferserve PRIVATE inferserve_onnxruntime)

    add_executable(inferserve_onnx_benchmark benchmarks/onnx_runtime_batch_latency.cpp)
    target_include_directories(inferserve_onnx_benchmark PRIVATE include)
    target_link_libraries(inferserve_onnx_benchmark PRIVATE
        inferserve_warnings
        inferserve_sanitizers
        inferserve_onnxruntime
    )
    target_compile_definitions(inferserve_onnx_benchmark PRIVATE
        INFERSERVE_BENCHMARK_DYNAMIC_BATCH_MODEL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/identity_dynamic_batch_2.onnx"
    )

    add_executable(inferserve_onnx_stage_profile benchmarks/onnx_runtime_stage_profile.cpp)
    target_include_directories(inferserve_onnx_stage_profile PRIVATE include)
    target_link_libraries(inferserve_onnx_stage_profile PRIVATE
        inferserve_warnings
        inferserve_sanitizers
        inferserve_onnxruntime
    )

    add_executable(inferserve_completion_registry_profile
        benchmarks/completion_registry_admission_profile.cpp
        src/completion_registry.cpp
    )
    target_include_directories(inferserve_completion_registry_profile PRIVATE include)
    target_link_libraries(inferserve_completion_registry_profile PRIVATE
        inferserve_warnings
        inferserve_sanitizers
    )
endif()

add_executable(inferserve_load_generator
    src/load_generator/benchmark_metadata.cpp
    src/load_generator/closed_loop_executor.cpp
    src/load_generator/csv_export.cpp
    src/load_generator/dispatch_lag.cpp
    src/load_generator/http_transport.cpp
    src/load_generator/main.cpp
    src/load_generator/open_loop_executor.cpp
    src/load_generator/performance_stats.cpp
    src/load_generator/traffic_pattern.cpp
)
target_include_directories(inferserve_load_generator PRIVATE src/load_generator)
target_link_libraries(inferserve_load_generator PRIVATE
    inferserve_warnings
    inferserve_sanitizers
)

include(CTest)

if(BUILD_TESTING)
    include(FetchContent)

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(
        NAME python_benchmark_plot_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_plot_benchmark_results.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    add_test(
        NAME python_experiment_runner_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_run_experiment.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    add_test(
        NAME python_load_generator_calibration_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_calibrate_load_generator.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    add_test(
        NAME python_poll_interval_comparison_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_compare_poll_intervals.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    add_test(
        NAME python_batching_comparison_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_compare_batching.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    add_test(
        NAME python_worker_count_comparison_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest tests/test_compare_worker_counts.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG b514bdc898e2951020cbdca1304b75f5950d1f59 # v1.15.2
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(googletest)

    if(INFERSERVE_BUILD_SERVER)
        add_executable(inferserve_tests
            tests/smoke_test.cpp
            tests/http_server_test.cpp
            tests/runtime_metrics_test.cpp
            tests/server_options_test.cpp
            tests/completion_registry_test.cpp
            src/http_server.cpp
            src/server_runtime.cpp
            src/server_options.cpp
            src/completion_registry.cpp
        )
        target_include_directories(inferserve_tests PRIVATE include)
        target_link_libraries(inferserve_tests PRIVATE
            GTest::gtest_main
            inferserve_warnings
            inferserve_sanitizers
            inferserve_onnxruntime
        )
        target_compile_definitions(inferserve_tests PRIVATE
            INFERSERVE_TEST_MODEL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/identity_1x2.onnx"
            INFERSERVE_TEST_DYNAMIC_BATCH_MODEL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/identity_dynamic_batch_2.onnx"
            INFERSERVE_TEST_PYTHON_REFERENCE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/identity_python_reference.txt"
            INFERSERVE_TEST_MLP_MODEL_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/mlp_dynamic_batch_128x256x128.onnx"
            INFERSERVE_TEST_MLP_REFERENCE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/mlp_python_reference.txt"
        )
    endif()

    add_executable(inferserve_load_generator_tests
        tests/load_generator_benchmark_metadata_test.cpp
        tests/load_generator_closed_loop_test.cpp
        tests/load_generator_csv_export_test.cpp
        tests/load_generator_dispatch_lag_test.cpp
        tests/load_generator_http_transport_test.cpp
        tests/load_generator_open_loop_test.cpp
        tests/load_generator_performance_stats_test.cpp
        tests/load_generator_traffic_pattern_test.cpp
        src/completion_registry.cpp
        src/load_generator/benchmark_metadata.cpp
        src/load_generator/closed_loop_executor.cpp
        src/load_generator/csv_export.cpp
        src/load_generator/dispatch_lag.cpp
        src/load_generator/http_transport.cpp
        src/load_generator/open_loop_executor.cpp
        src/load_generator/performance_stats.cpp
        src/load_generator/traffic_pattern.cpp
        src/http_server.cpp
        src/server_runtime.cpp
    )
    target_include_directories(inferserve_load_generator_tests PRIVATE include src/load_generator)
    target_link_libraries(inferserve_load_generator_tests PRIVATE
        GTest::gtest_main
        inferserve_warnings
        inferserve_sanitizers
    )

    include(GoogleTest)
    if(INFERSERVE_BUILD_SERVER)
        gtest_discover_tests(inferserve_tests PROPERTIES LABELS "server")
    endif()
    gtest_discover_tests(inferserve_load_generator_tests PROPERTIES LABELS "load-generator")
endif()

if(INFERSERVE_ENABLE_ASAN OR INFERSERVE_ENABLE_TSAN)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "Sanitizer presets are supported only on Linux")
    endif()

    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "Sanitizer presets require GCC or Clang")
    endif()

    include(CheckCXXCompilerFlag)
endif()

if(INFERSERVE_ENABLE_ASAN)
    set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=address)
    check_cxx_compiler_flag("-fsanitize=address" INFERSERVE_SUPPORTS_ASAN)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(NOT INFERSERVE_SUPPORTS_ASAN)
        message(FATAL_ERROR "The selected compiler does not support AddressSanitizer")
    endif()

    target_compile_options(inferserve_sanitizers INTERFACE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(inferserve_sanitizers INTERFACE -fsanitize=address)
endif()

if(INFERSERVE_ENABLE_TSAN)
    set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=thread)
    check_cxx_compiler_flag("-fsanitize=thread" INFERSERVE_SUPPORTS_TSAN)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(NOT INFERSERVE_SUPPORTS_TSAN)
        message(FATAL_ERROR "The selected compiler does not support ThreadSanitizer")
    endif()

    target_compile_options(inferserve_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(inferserve_sanitizers INTERFACE -fsanitize=thread)
endif()

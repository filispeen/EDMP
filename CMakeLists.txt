cmake_minimum_required(VERSION 3.24)
project(EDMP VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EDMP_BUILD_TESTS "Build offline unit tests" ON)
option(EDMP_FETCH_MINHOOK "Fetch MinHook via FetchContent on Windows" ON)

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

add_library(edmp_core STATIC
    src/config.cpp
    src/wwise_api.cpp
    src/wwise_recon.cpp
    src/ipc_audio_receiver.cpp
    src/audio_source_plugin.cpp
    src/wwise_bank_builder.cpp
    src/edmp_engine.cpp
    src/ipc_control_server.cpp
    src/imgui_overlay.cpp
)
target_include_directories(edmp_core PUBLIC include src)

if(WIN32)
    if(EDMP_FETCH_MINHOOK)
        include(FetchContent)
        FetchContent_Declare(
            minhook
            GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
            GIT_TAG v1.3.3
        )
        FetchContent_MakeAvailable(minhook)
        target_link_libraries(edmp_core PUBLIC minhook)
        target_compile_definitions(edmp_core PUBLIC EDMP_HAS_MINHOOK=1)
    endif()

    add_library(EDMP SHARED
        src/dllmain.cpp
    )
    target_link_libraries(EDMP PRIVATE edmp_core)
endif()

if(EDMP_BUILD_TESTS)
    enable_testing()

    add_executable(test_stage1 tests/test_stage1.cpp)
    target_link_libraries(test_stage1 PRIVATE edmp_core)
    target_compile_definitions(test_stage1 PRIVATE
        EDMP_BASELINE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/docs/wwise_exports_baseline.txt"
    )
    add_test(NAME stage1_wwise_resolver_and_recon COMMAND test_stage1)

    add_executable(test_stage2 tests/test_stage2.cpp)
    target_link_libraries(test_stage2 PRIVATE edmp_core)
    add_test(NAME stage2_ring_buffer_and_source_plugin COMMAND test_stage2)

    add_executable(test_stage3 tests/test_stage3.cpp)
    target_link_libraries(test_stage3 PRIVATE edmp_core)
    add_test(NAME stage3_bank_builder_and_routing COMMAND test_stage3)

    add_executable(test_stage4 tests/test_stage4.cpp)
    target_link_libraries(test_stage4 PRIVATE edmp_core)
    add_test(NAME stage4_ipc_control_server COMMAND test_stage4)

    add_executable(test_stage5 tests/test_stage5.cpp src/dllmain.cpp)
    target_link_libraries(test_stage5 PRIVATE edmp_core)
    add_test(NAME stage5_edpe_plugin_abi COMMAND test_stage5)
endif()

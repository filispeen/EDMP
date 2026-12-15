cmake_minimum_required(VERSION 3.24)
project(EDMP VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EDMP_BUILD_TESTS "Build offline unit tests" ON)
option(EDMP_FETCH_MINHOOK "Fetch MinHook via FetchContent on Windows" ON)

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

if(MSVC)
    target_compile_options(edmp_core PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
    target_compile_options(edmp_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    if(EDMP_FETCH_MINHOOK)
        include(FetchContent)
        FetchContent_Declare(
            minhook
            GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
            GIT_TAG v1.3.3
        )
        FetchContent_MakeAvailable(minhook)
        if(NOT TARGET minhook)
            add_library(minhook STATIC
                ${minhook_SOURCE_DIR}/src/buffer.c
                ${minhook_SOURCE_DIR}/src/hook.c
                ${minhook_SOURCE_DIR}/src/trampoline.c
                ${minhook_SOURCE_DIR}/src/hde/hde64.c
            )
            target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)
        endif()
        target_link_libraries(edmp_core PUBLIC minhook)
        target_compile_definitions(edmp_core PUBLIC EDMP_HAS_MINHOOK=1)
    endif()

    add_library(EDMP SHARED
        src/dllmain.cpp
    )
    target_link_libraries(EDMP PRIVATE edmp_core)
    if(MSVC)
        target_compile_options(EDMP PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    endif()
endif()

if(EDMP_BUILD_TESTS)
    enable_testing()

    function(edmp_add_test target_name test_name)
        add_executable(${target_name} ${ARGN})
        target_link_libraries(${target_name} PRIVATE edmp_core)
        if(MSVC)
            target_compile_options(${target_name} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
        else()
            target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME ${test_name} COMMAND ${target_name})
    endfunction()

    edmp_add_test(test_stage1 stage1_wwise_resolver_and_recon tests/test_stage1.cpp)
    target_compile_definitions(test_stage1 PRIVATE
        EDMP_BASELINE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/docs/wwise_exports_baseline.txt"
    )

    edmp_add_test(test_stage2 stage2_ring_buffer_and_source_plugin tests/test_stage2.cpp)
    edmp_add_test(test_stage3 stage3_bank_builder_and_routing tests/test_stage3.cpp)
    edmp_add_test(test_stage4 stage4_ipc_control_server tests/test_stage4.cpp)
    edmp_add_test(test_stage5 stage5_edpe_plugin_abi tests/test_stage5.cpp src/dllmain.cpp)
endif()

cmake_minimum_required(VERSION 3.24)
project(EDMP VERSION 0.2.0 LANGUAGES C CXX)

# Ensure compatibility with Wine/Proton builtin MSVCP140.dll and pre-14.40 VC++ runtimes
add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)

if(DEFINED CACHE{EDMP_VERSION} AND NOT "$CACHE{EDMP_VERSION}" STREQUAL "")
    set(EDMP_BUILD_VERSION "$CACHE{EDMP_VERSION}")
else()
    set(EDMP_BUILD_VERSION "${PROJECT_VERSION}")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EDMP_BUILD_TESTS "Build offline unit tests" ON)
option(EDMP_FETCH_MINHOOK "Fetch MinHook via FetchContent on Windows" ON)
option(EDMP_FETCH_IMGUI "Fetch Dear ImGui via FetchContent" ON)
option(EDMP_BUILD_VERSION_PROXY "Build standalone version.dll proxy fallback on Windows" ON)
option(EDMP_ENABLE_LTCG "Enable MSVC Whole Program Optimization (/GL + /LTCG) for release DLLs" OFF)
option(EDMP_ENABLE_PROVIDER_YTM "Build and link embedded YouTube Music (ytm-rs) Rust staticlib provider" OFF)
option(EDMP_ENABLE_PROVIDER_SPOTIFY "Reserved: embedded Spotify Rust provider (Phase 6)" OFF)
option(EDMP_ENABLE_PROVIDER_APPLE "Reserved: embedded Apple Music Rust provider (Phase 6)" OFF)

add_library(edmp_core STATIC
    src/config.cpp
    src/wwise_api.cpp
    src/wwise_hirc_inspector.cpp
    src/source_auditor.cpp
    src/wwise_recon.cpp
    src/audio_source.cpp
    src/c_abi_provider_adapter.cpp
    src/provider_registry.cpp
    src/audio_source_plugin.cpp
    src/wwise_bank_builder.cpp
    src/cockpit_spatial.cpp
    src/hijack_manager.cpp
    src/edmp_engine.cpp
    src/d3d11_overlay_host.cpp
    src/ui_theme.cpp
    src/imgui_overlay.cpp
)
target_include_directories(edmp_core PUBLIC include src)
target_compile_definitions(edmp_core PUBLIC EDMP_VERSION="${EDMP_BUILD_VERSION}")

if(MSVC)
    target_compile_options(edmp_core PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
    target_compile_options(edmp_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(EDMP_FETCH_IMGUI)
    include(FetchContent)
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG v1.91.9
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(imgui)

    set(EDMP_IMGUI_SOURCES
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    )
    if(WIN32)
        list(APPEND EDMP_IMGUI_SOURCES
            ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
            ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
        )
    endif()

    add_library(edmp_imgui STATIC ${EDMP_IMGUI_SOURCES})
    target_include_directories(edmp_imgui SYSTEM PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    if(MSVC)
        target_compile_options(edmp_imgui PRIVATE /w /utf-8)
    else()
        target_compile_options(edmp_imgui PRIVATE -w)
    endif()
    if(WIN32)
        target_link_libraries(edmp_imgui PUBLIC d3d11 dxgi)
    endif()

    target_link_libraries(edmp_core PUBLIC edmp_imgui)
    target_compile_definitions(edmp_core PUBLIC EDMP_HAS_IMGUI=1)
endif()

if(EDMP_ENABLE_PROVIDER_YTM)
    find_program(EDMP_CARGO_EXECUTABLE cargo REQUIRED)
    set(EDMP_RUST_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/providers/Cargo.toml")
    set(EDMP_RUST_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/rust-target")
    if(MSVC)
        set(EDMP_YTM_STATICLIB "${EDMP_RUST_TARGET_DIR}/release/edmp_provider_ytm.lib")
    else()
        set(EDMP_YTM_STATICLIB "${EDMP_RUST_TARGET_DIR}/release/libedmp_provider_ytm.a")
    endif()

    file(GLOB_RECURSE EDMP_RUST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/providers/*.rs"
        "${CMAKE_CURRENT_SOURCE_DIR}/providers/*.toml"
    )
    list(FILTER EDMP_RUST_SOURCES EXCLUDE REGEX "/target/")

    add_custom_command(
        OUTPUT "${EDMP_YTM_STATICLIB}"
        COMMAND "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${EDMP_RUST_TARGET_DIR}"
            "${EDMP_CARGO_EXECUTABLE}" build --release --manifest-path "${EDMP_RUST_MANIFEST}" -p edmp-provider-ytm
        DEPENDS ${EDMP_RUST_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Building embedded Rust provider edmp-provider-ytm (staticlib)"
        VERBATIM
    )
    add_custom_target(edmp_provider_ytm_build DEPENDS "${EDMP_YTM_STATICLIB}")

    add_library(edmp_provider_ytm_lib STATIC IMPORTED GLOBAL)
    set_target_properties(edmp_provider_ytm_lib PROPERTIES
        IMPORTED_LOCATION "${EDMP_YTM_STATICLIB}"
    )
    add_dependencies(edmp_provider_ytm_lib edmp_provider_ytm_build)

    target_compile_definitions(edmp_core PUBLIC EDMP_HAS_PROVIDER_YTM=1)
    target_link_libraries(edmp_core PUBLIC edmp_provider_ytm_lib)
    if(WIN32)
        target_link_libraries(edmp_core PUBLIC
            ws2_32 bcrypt userenv ntdll crypt32 advapi32 secur32 ole32 shell32
        )
    else()
        target_link_libraries(edmp_core PUBLIC pthread dl m)
    endif()
endif()

if(WIN32)
    target_link_libraries(edmp_core PUBLIC d3d11 dxgi windowscodecs)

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
    target_link_libraries(EDMP PRIVATE edmp_core shell32 ole32)
    if(MSVC)
        target_compile_options(EDMP PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
        if(EDMP_ENABLE_LTCG)
            target_compile_options(EDMP PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw;/GL>)
            target_link_options(EDMP PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/LTCG;/OPT:REF;/OPT:ICF>)
        endif()
    endif()

    if(EDMP_BUILD_VERSION_PROXY)
        add_library(edmp_version_proxy SHARED
            src/dllmain.cpp
            src/version_proxy.cpp
            src/version_proxy.def
        )
        target_link_libraries(edmp_version_proxy PRIVATE edmp_core shell32 ole32)
        target_compile_definitions(edmp_version_proxy PRIVATE EDMP_STANDALONE_PROXY=1)
        set_target_properties(edmp_version_proxy PROPERTIES
            OUTPUT_NAME "version"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/standalone"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/standalone"
        )
        if(MSVC)
            target_compile_options(edmp_version_proxy PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
            if(EDMP_ENABLE_LTCG)
                target_compile_options(edmp_version_proxy PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw;/GL>)
                target_link_options(edmp_version_proxy PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/LTCG;/OPT:REF;/OPT:ICF>)
            endif()
        endif()
    endif()

    set(EDMP_STAGE "${CMAKE_CURRENT_BINARY_DIR}/stage")
    add_custom_target(edmp_stage ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${EDMP_STAGE}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:EDMP> "${EDMP_STAGE}/EDMP.dll"
        DEPENDS EDMP
    )
    if(EDMP_BUILD_VERSION_PROXY)
        add_custom_command(TARGET edmp_stage PRE_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${EDMP_STAGE}/standalone"
        )
        add_dependencies(edmp_stage edmp_version_proxy)
        add_custom_command(TARGET edmp_stage POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:edmp_version_proxy> "${EDMP_STAGE}/standalone/version.dll"
        )
    endif()
    if(MSVC)
        set(_edmp_copy_if_exists "${CMAKE_CURRENT_BINARY_DIR}/copy_if_exists.cmake")
        file(WRITE "${_edmp_copy_if_exists}"
            "if(EXISTS \"\${SRC}\")\n"
            "    execute_process(COMMAND \"\${CMAKE_COMMAND}\" -E copy_if_different \"\${SRC}\" \"\${DST}\")\n"
            "endif()\n")
        add_custom_command(TARGET edmp_stage POST_BUILD
            COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_PDB_FILE:EDMP>" "-DDST=${EDMP_STAGE}/EDMP.pdb" -P "${_edmp_copy_if_exists}"
            COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_FILE_DIR:EDMP>/EDMP.map" "-DDST=${EDMP_STAGE}/EDMP.map" -P "${_edmp_copy_if_exists}"
        )
        if(EDMP_BUILD_VERSION_PROXY)
            add_custom_command(TARGET edmp_stage POST_BUILD
                COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_PDB_FILE:edmp_version_proxy>" "-DDST=${EDMP_STAGE}/standalone/version.pdb" -P "${_edmp_copy_if_exists}"
                COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_FILE_DIR:edmp_version_proxy>/version.map" "-DDST=${EDMP_STAGE}/standalone/version.map" -P "${_edmp_copy_if_exists}"
            )
        endif()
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
    edmp_add_test(test_stage4 stage4_provider_ui_and_ring_abi tests/test_stage4.cpp)
    if(WIN32 AND EDMP_BUILD_VERSION_PROXY)
        edmp_add_test(test_stage5 stage5_standalone_overlay_and_config
            tests/test_stage5.cpp src/dllmain.cpp src/version_proxy.cpp)
        target_compile_definitions(test_stage5 PRIVATE
            EDMP_VERSION_PROXY_PATH="$<TARGET_FILE:edmp_version_proxy>"
        )
    else()
        edmp_add_test(test_stage5 stage5_standalone_overlay_and_config
            tests/test_stage5.cpp src/dllmain.cpp)
    endif()
    edmp_add_test(test_stage6_recon stage6_recon_abi_and_hooks tests/test_stage6_recon.cpp)
    edmp_add_test(test_hirc_inspector stage7_hirc_inspector_and_ship_frame tests/test_hirc_inspector.cpp)
    edmp_add_test(test_source_auditor stage8_source_auditor tests/test_source_auditor.cpp)
    edmp_add_test(test_audio_plugin_v2 stage9_audio_plugin_v2 tests/test_audio_plugin_v2.cpp)
    edmp_add_test(test_bank_builder_3d stage10_bank_builder_3d tests/test_bank_builder_3d.cpp)
    edmp_add_test(test_cockpit_spatial stage11_cockpit_spatial tests/test_cockpit_spatial.cpp)
    edmp_add_test(test_hijack_manager stage12_hijack_manager tests/test_hijack_manager.cpp)
    edmp_add_test(test_provider_abi stage13_provider_abi tests/test_provider_abi.cpp)
    edmp_add_test(test_overlay_host stage14_overlay_host_and_artwork tests/test_overlay_host.cpp)
endif()

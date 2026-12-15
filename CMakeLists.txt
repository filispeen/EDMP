cmake_minimum_required(VERSION 3.24)
project(EDMP VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EDMP_BUILD_TESTS "Build offline unit tests" ON)

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus)
endif()

# Placeholder library target for Phase 1 (Wwise Recon + IAkSourcePlugin PoC)
# Uncomment once src/ is populated:
# add_library(EDMP SHARED
#     src/dllmain.cpp
#     src/wwise_api.cpp
#     src/wwise_recon.cpp
#     src/audio_source_plugin.cpp
# )
# target_include_directories(EDMP PRIVATE include src)

if(EDMP_BUILD_TESTS)
    enable_testing()
endif()

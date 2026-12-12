cmake_minimum_required(VERSION 3.24)
project(Neutrino-LLM VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# do not append any suffix as we are targeting QNX
set(CMAKE_EXECUTABLE_SUFFIX "")

# Preserve the VS Code QNX CMake template target
set(SOURCES Neutrino-LLM.cpp)
add_executable(${PROJECT_NAME} ${SOURCES})
# QNX_PROCESSOR is inherited from the QNX toolchain file
install(TARGETS ${PROJECT_NAME} DESTINATION nto/${QNX_PROCESSOR}/bin)

# Real-time 1 kHz watchdog benchmark
add_executable(rt_watchdog src/watchdog/rt_watchdog.cpp)
target_compile_definitions(rt_watchdog PRIVATE _QNX_SOURCE)
install(TARGETS rt_watchdog DESTINATION nto/${QNX_PROCESSOR}/bin)

# Real-time 1 kHz control loop client querying /dev/llm/nemotron-json asynchronously
add_executable(rt_control_client examples/rt_control_client.cpp)
target_compile_definitions(rt_control_client PRIVATE _QNX_SOURCE)
install(TARGETS rt_control_client DESTINATION nto/${QNX_PROCESSOR}/bin)

# Zero-dependency vision / occupancy sensor bridge piping detections to /dev/llm/nemotron-json
add_executable(neutrino-vision-bridge examples/neutrino_vision_bridge.cpp)
target_compile_definitions(neutrino-vision-bridge PRIVATE _QNX_SOURCE)
install(TARGETS neutrino-vision-bridge DESTINATION nto/${QNX_PROCESSOR}/bin)

# QNX HTTP/REST vs. /dev/llm IPC benchmark load client
add_executable(qnx-http-client benchmarks/qnx_http_vs_ipc/qnx_http_client.cpp)
target_compile_definitions(qnx-http-client PRIVATE _QNX_SOURCE)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    target_link_libraries(qnx-http-client PRIVATE socket)
endif()
install(TARGETS qnx-http-client DESTINATION nto/${QNX_PROCESSOR}/bin)

# Upstream llama.cpp (fetched via scripts/fetch_upstream.sh) & /dev/llm resource manager
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llama.cpp/CMakeLists.txt")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries for self-contained QNX deployment" FORCE)
    set(GGML_NATIVE OFF CACHE BOOL "Disable host-native ISA detection" FORCE)
    set(GGML_CPU_ALL_VARIANTS OFF CACHE BOOL "Disable multi-variant CPU dispatch" FORCE)
    set(GGML_CPU_KLEIDIAI OFF CACHE BOOL "Disable KleidiAI" FORCE)
    set(GGML_OPENMP OFF CACHE BOOL "Disable OpenMP" FORCE)
    set(LLAMA_BUILD_COMMON OFF CACHE BOOL "Skip llama.cpp common library" FORCE)
    set(LLAMA_BUILD_TESTS OFF CACHE BOOL "Skip llama.cpp tests" FORCE)
    set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "Skip llama.cpp examples" FORCE)
    set(LLAMA_BUILD_SERVER OFF CACHE BOOL "Skip llama-server" FORCE)
    set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "Skip llama.cpp CLI tools" FORCE)
    set(LLAMA_CURL OFF CACHE BOOL "Disable libcurl in llama.cpp" FORCE)

    if(QNX_PROCESSOR STREQUAL "aarch64le" OR CMAKE_SYSTEM_PROCESSOR MATCHES "^aarch64")
        set(GGML_SYSTEM_ARCH "ARM" CACHE STRING "Target ARM architecture" FORCE)
        set(GGML_CPU_ARM_ARCH "armv8-a" CACHE STRING "BCM2711 Cortex-A72 baseline ARMv8.0-A NEON" FORCE)
    endif()

    add_subdirectory(third_party/llama.cpp EXCLUDE_FROM_ALL)

    add_executable(neutrino-llm-resmgr src/resmgr/main.cpp)
    target_compile_definitions(neutrino-llm-resmgr PRIVATE _QNX_SOURCE)
    target_link_libraries(neutrino-llm-resmgr PRIVATE llama slog2)
    if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
        target_link_options(neutrino-llm-resmgr PRIVATE -Wl,-z,stack-size=8388608)
    endif()
    install(TARGETS neutrino-llm-resmgr DESTINATION nto/${QNX_PROCESSOR}/bin)
else()
    message(WARNING "third_party/llama.cpp not found. Run ./scripts/fetch_upstream.sh to enable libllama and neutrino-llm-resmgr.")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qnx-sensor/lib/libcamapi.so")
    add_executable(neutrino-vision-hud examples/neutrino_vision_hud.cpp)
    target_compile_definitions(neutrino-vision-hud PRIVATE _QNX_SOURCE NEUTRINO_USE_TFLITE=0)
    target_include_directories(neutrino-vision-hud PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qnx-sensor/include"
    )
    target_link_directories(neutrino-vision-hud PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qnx-sensor/lib"
    )
    target_link_libraries(neutrino-vision-hud PRIVATE screen camapi jpeg socket m)
    if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
        target_link_options(neutrino-vision-hud PRIVATE -Wl,-rpath,/usr/lib:/data/neutrino-llm/lib)
    endif()
endif()

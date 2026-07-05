cmake_minimum_required(VERSION 3.16)
project(MiniEOS VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ─── Platform libs ────────────────────────────────────────────────────────────
if(WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0601)
    set(PLATFORM_LIBS ws2_32)
else()
    set(PLATFORM_LIBS pthread)
endif()

# ─── Include paths ────────────────────────────────────────────────────────────
include_directories(
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)

# ─── Source groups ────────────────────────────────────────────────────────────
set(NETWORK_SRC
    src/network/message.cpp
    src/network/tcp_server.cpp
    src/network/tcp_client.cpp
)

set(SWITCH_SRC
    src/switch/node.cpp
    src/switch/neighbor_manager.cpp
    src/switch/hello_protocol.cpp
    src/switch/packet_engine.cpp
    src/switch/failure_manager.cpp
)

set(CLI_SRC
    src/cli/cli.cpp
)

set(UTILS_SRC
    src/utils/config.cpp
    src/utils/logger.cpp
)

set(ROUTING_SRC
    src/routing/lsdb.cpp
    src/routing/dijkstra.cpp
    src/routing/routing_table.cpp
)

# ─── Main executable ─────────────────────────────────────────────────────────
add_executable(mini_eos
    src/main.cpp
    ${NETWORK_SRC}
    ${SWITCH_SRC}
    ${UTILS_SRC}
    ${ROUTING_SRC}
    ${CLI_SRC}
)

target_link_libraries(mini_eos PRIVATE ${PLATFORM_LIBS})

# On Linux/macOS also need pthreads explicitly
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(mini_eos PRIVATE Threads::Threads)
endif()

# ─── Compiler warnings ────────────────────────────────────────────────────────
if(MSVC)
    target_compile_options(mini_eos PRIVATE /W4 /WX-)
else()
    target_compile_options(mini_eos PRIVATE
        -Wall -Wextra -Wpedantic -Wno-unused-parameter
        $<$<CONFIG:Release>:-O2>
        $<$<CONFIG:Debug>:-g -O0>
    )
endif()

# ─── Build output info ────────────────────────────────────────────────────────
message(STATUS "Build type : ${CMAKE_BUILD_TYPE}")
message(STATUS "CXX        : ${CMAKE_CXX_COMPILER}")
message(STATUS "Platform   : ${CMAKE_SYSTEM_NAME}")

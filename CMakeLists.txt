cmake_minimum_required(VERSION 3.20)
project(stratum-local VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for IDE tooling
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Strict warning flags
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -Wall
        -Wextra
        -Wpedantic
        $<$<COMPILE_LANGUAGE:CXX>:-Wconversion>
        $<$<COMPILE_LANGUAGE:CXX>:-Wsign-conversion>
        $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
        $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
    )
endif()

# Dependencies
find_package(PkgConfig REQUIRED)
pkg_check_modules(CAPNP REQUIRED IMPORTED_TARGET capnp capnp-rpc kj kj-async kj-http kj-tls)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

# Include directories
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include/stratum-local/compat
    ${CMAKE_CURRENT_BINARY_DIR}
)

# ------------------------------------------------------------------------------
# 1. Cap'n Proto Wire Schema Compilation
# ------------------------------------------------------------------------------
find_program(CAPNP_EXECUTABLE capnp REQUIRED)
find_program(CAPNPC_CXX_EXECUTABLE capnpc-c++ REQUIRED)

set(CAPNP_SCHEMA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(CAPNP_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/proto)
file(MAKE_DIRECTORY ${CAPNP_GEN_DIR})

set(CAPNP_SRCS
    ${CAPNP_GEN_DIR}/stratum.capnp.c++
    ${CAPNP_GEN_DIR}/stratum.capnp.h
)

add_custom_command(
    OUTPUT ${CAPNP_SRCS}
    COMMAND ${CAPNP_EXECUTABLE} compile
            -I/usr/include
            -I${CAPNP_SCHEMA_DIR}
            --src-prefix=${CAPNP_SCHEMA_DIR}
            -oc++:${CMAKE_CURRENT_BINARY_DIR}/proto
            ${CAPNP_SCHEMA_DIR}/stratum.capnp
    DEPENDS ${CAPNP_SCHEMA_DIR}/stratum.capnp
    COMMENT "Compiling Cap'n Proto schema: stratum.capnp"
    VERBATIM
)

set(BITCOIN_IPC_SCHEMAS
    ${CAPNP_SCHEMA_DIR}/mp/proxy.capnp
    ${CAPNP_SCHEMA_DIR}/bitcoin/common.capnp
    ${CAPNP_SCHEMA_DIR}/bitcoin/echo.capnp
    ${CAPNP_SCHEMA_DIR}/bitcoin/init.capnp
    ${CAPNP_SCHEMA_DIR}/bitcoin/mining.capnp
)

set(BITCOIN_IPC_GEN_SRCS
    ${CAPNP_GEN_DIR}/mp/proxy.capnp.c++
    ${CAPNP_GEN_DIR}/mp/proxy.capnp.h
    ${CAPNP_GEN_DIR}/bitcoin/common.capnp.c++
    ${CAPNP_GEN_DIR}/bitcoin/common.capnp.h
    ${CAPNP_GEN_DIR}/bitcoin/echo.capnp.c++
    ${CAPNP_GEN_DIR}/bitcoin/echo.capnp.h
    ${CAPNP_GEN_DIR}/bitcoin/init.capnp.c++
    ${CAPNP_GEN_DIR}/bitcoin/init.capnp.h
    ${CAPNP_GEN_DIR}/bitcoin/mining.capnp.c++
    ${CAPNP_GEN_DIR}/bitcoin/mining.capnp.h
)

add_custom_command(
    OUTPUT ${BITCOIN_IPC_GEN_SRCS}
    COMMAND ${CAPNP_EXECUTABLE} compile
            -I/usr/include
            -I${CAPNP_SCHEMA_DIR}
            --src-prefix=${CAPNP_SCHEMA_DIR}
            -oc++:${CMAKE_CURRENT_BINARY_DIR}/proto
            ${BITCOIN_IPC_SCHEMAS}
    DEPENDS ${BITCOIN_IPC_SCHEMAS}
    COMMENT "Compiling Bitcoin Core IPC Cap'n Proto schemas"
    VERBATIM
)

add_library(stratum_proto STATIC ${CAPNP_SRCS} ${BITCOIN_IPC_GEN_SRCS})
target_link_libraries(stratum_proto PUBLIC PkgConfig::CAPNP)
target_include_directories(stratum_proto PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/proto
)

# Suppress conversion/pedantic warnings inside Cap'n Proto generated code
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(stratum_proto PRIVATE -Wno-conversion -Wno-sign-conversion -Wno-old-style-cast)
endif()

# ------------------------------------------------------------------------------
# 2. Vendored Compatibility Library (stratum_compat)
#    Pieter Wuille's segwit_addr and Luke Dashjr's libbase58
# ------------------------------------------------------------------------------
add_library(stratum_compat STATIC
    src/compat/segwit_addr.c
    src/compat/base58.c
    src/compat/script_builder.c
)
target_include_directories(stratum_compat PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include/stratum-local/compat
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(stratum_compat PUBLIC
    OpenSSL::Crypto
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(stratum_compat PRIVATE -Wno-conversion -Wno-sign-conversion -Wno-unused-parameter)
endif()

# ------------------------------------------------------------------------------
# 3. Core Domain Library (stratum_common)
# ------------------------------------------------------------------------------
add_library(stratum_common STATIC
    src/common.cpp
    src/config.cpp
    src/net/tcp_server.cpp
    src/net/ws_server.cpp
    src/net/multicast.cpp
    src/net/tls.cpp
    src/ipc/mining_client.cpp
    src/mining/vardiff.cpp
)

target_include_directories(stratum_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(stratum_common PUBLIC
    stratum_compat
    stratum_proto
    OpenSSL::Crypto
    OpenSSL::SSL
    PkgConfig::CAPNP
)

# ------------------------------------------------------------------------------
# 3. Main Server Daemons (stratum-locald & stratum-wsd alias)
# ------------------------------------------------------------------------------
add_executable(stratum-locald
    src/main.cpp
)

target_link_libraries(stratum-locald PRIVATE
    stratum_common
    stratum_proto
)

add_executable(stratum-wsd
    src/main.cpp
)

target_link_libraries(stratum-wsd PRIVATE
    stratum_common
    stratum_proto
)

add_executable(stratum_miner_sim
    tools/stratum_miner_sim.cpp
)

target_link_libraries(stratum_miner_sim PRIVATE
    stratum_common
    stratum_proto
)

# ------------------------------------------------------------------------------
# 4. Testing (CTest)
# ------------------------------------------------------------------------------
enable_testing()

add_subdirectory(tests)

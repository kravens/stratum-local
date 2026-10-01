# Test CMakeLists.txt

# 1. Varint Unit Tests
add_executable(test_varint unit/test_varint.cpp)
target_link_libraries(test_varint PRIVATE stratum_common)
add_test(NAME test_varint COMMAND test_varint)

# 2. Cap'n Proto Wire Serialization Roundtrip Tests
add_executable(test_capnp_wire unit/test_capnp_wire.cpp)
target_link_libraries(test_capnp_wire PRIVATE stratum_common stratum_proto)
add_test(NAME test_capnp_wire COMMAND test_capnp_wire)

# 3. WebSocket Server Lifecycle & Dispatch Tests
add_executable(test_ws_server unit/test_ws_server.cpp)
target_link_libraries(test_ws_server PRIVATE stratum_common stratum_proto)
add_test(NAME test_ws_server COMMAND test_ws_server)

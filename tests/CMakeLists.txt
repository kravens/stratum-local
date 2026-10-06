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

# 4. Bitcoin Core IPC MiningClient Tests
add_executable(test_mining_client unit/test_mining_client.cpp)
target_link_libraries(test_mining_client PRIVATE stratum_common stratum_proto)
add_test(NAME test_mining_client COMMAND test_mining_client)

# 5. Direct Framed TCP Server Lifecycle Tests
add_executable(test_tcp_server unit/test_tcp_server.cpp)
target_link_libraries(test_tcp_server PRIVATE stratum_common stratum_proto)
add_test(NAME test_tcp_server COMMAND test_tcp_server)

# 6. Coinbase & Consensus Unit Tests
add_executable(test_coinbase unit/test_coinbase.cpp)
target_link_libraries(test_coinbase PRIVATE stratum_common stratum_proto)
add_test(NAME test_coinbase COMMAND test_coinbase)

# 7. Vardiff Engine Unit Tests
add_executable(test_vardiff unit/test_vardiff.cpp)
target_link_libraries(test_vardiff PRIVATE stratum_common stratum_proto)
add_test(NAME test_vardiff COMMAND test_vardiff)

# 8. Server Configuration, Address Decoding & Multi-Payout Tests
add_executable(test_config unit/test_config.cpp)
target_link_libraries(test_config PRIVATE stratum_common stratum_proto)
add_test(NAME test_config COMMAND test_config)

# 9. UDP Multicast Job Distribution Tests
add_executable(test_multicast unit/test_multicast.cpp)
target_link_libraries(test_multicast PRIVATE stratum_common stratum_proto)
add_test(NAME test_multicast COMMAND test_multicast)

# 10. Direct Framed TCP over TLS (stratum+tcps://) Tests
add_executable(test_tls unit/test_tls.cpp)
target_link_libraries(test_tls PRIVATE stratum_common stratum_proto)
add_test(NAME test_tls COMMAND test_tls)

# 11. Cap'n Proto JSON Transcoder & Hex Handler Tests
add_executable(test_json_codec unit/test_json_codec.cpp)
target_link_libraries(test_json_codec PRIVATE stratum_common stratum_proto)
add_test(NAME test_json_codec COMMAND test_json_codec)

# 12. MetaEnricher Downstream Annotation Tests
add_executable(test_meta_enricher unit/test_meta_enricher.cpp)
target_link_libraries(test_meta_enricher PRIVATE stratum_common stratum_proto)
add_test(NAME test_meta_enricher COMMAND test_meta_enricher)

# 13. CSWSH Security & JSON Companion Tests
add_executable(test_cswsh_security unit/test_cswsh_security.cpp)
target_link_libraries(test_cswsh_security PRIVATE stratum_common stratum_proto)
add_test(NAME test_cswsh_security COMMAND test_cswsh_security)

# 14. Inconclusive IPC Consensus & Solution Retry Handling Tests
add_executable(test_inconclusive_handling unit/test_inconclusive_handling.cpp)
target_link_libraries(test_inconclusive_handling PRIVATE stratum_common stratum_proto)
add_test(NAME test_inconclusive_handling COMMAND test_inconclusive_handling)

# 15. Configurable Logging Subsystem Tests
add_executable(test_logging unit/test_logging.cpp)
target_link_libraries(test_logging PRIVATE stratum_common stratum_proto)
add_test(NAME test_logging COMMAND test_logging)







include(GoogleTest)

# Unit tests
add_executable(etil_tests
    unit/test_logging.cpp
    unit/test_manifold_service.cpp
    unit/test_manifold_rbac.cpp
    unit/test_manifold_sinks.cpp
    unit/test_manifold_cycle.cpp
    unit/test_manifold_til.cpp
    unit/test_manifold_observable.cpp
    unit/test_manifold_roleadmin.cpp
    unit/test_manifold_integration.cpp
    unit/test_manifold_codecs.cpp
    unit/test_manifold_session_hmac.cpp
    unit/test_manifold_nats_sink.cpp
    unit/test_manifold_amqp_sink.cpp
    unit/test_manifold_echo.cpp
    unit/test_manifold_broker_source.cpp
    unit/test_manifold_test_sinks.cpp
    unit/test_manifold_async_dispatch.cpp
    unit/test_manifold_producer_registry.cpp
    unit/test_manifold_dispatcher_stats.cpp
    unit/test_manifold_loopback.cpp
    unit/test_manifold_loop_registry.cpp
    unit/test_manifold_loop_til.cpp
    unit/test_manifold_loop_til_file.cpp
    unit/test_route_ownership.cpp
    unit/test_service_evaluate.cpp
    unit/test_service_manager_core.cpp
    unit/test_service_til.cpp
    unit/test_execution_context_channels.cpp
    unit/test_word_impl.cpp
    unit/test_dictionary.cpp
    unit/test_primitives.cpp
    unit/test_compiled_body.cpp
    unit/test_interpreter.cpp
    unit/test_metadata.cpp
    unit/test_heap_objects.cpp
    unit/test_string_primitives.cpp
    unit/test_array_primitives.cpp
    unit/test_byte_primitives.cpp
    unit/test_map_primitives.cpp
    unit/test_json_primitives.cpp
    unit/test_observable_primitives.cpp
    unit/test_handler_sets.cpp
    unit/test_lvfs.cpp
    unit/test_async_file_io.cpp
    unit/test_taint.cpp
    unit/test_permissions.cpp
)

target_link_libraries(etil_tests
    PRIVATE
        etil
        GTest::gtest_main
)

# Generate test_paths.hpp — baked-in project root for fixture lookup.
# Runtime override: ETIL_TEST_PROJECT_DIR env var.
set(ETIL_PROJECT_DIR ${CMAKE_SOURCE_DIR})
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/test_paths.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/test_paths.hpp
    @ONLY
)
target_include_directories(etil_tests PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

if(ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED)
    target_compile_definitions(etil_tests
        PRIVATE ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED=1)
endif()

etil_add_link_map(etil_tests)
gtest_discover_tests(etil_tests)

# MCP unit tests (no transport exposed — safe to run natively)
add_executable(etil_mcp_tests
    unit/test_json_rpc.cpp
    unit/test_mcp_server.cpp
    unit/test_mcp_tools.cpp
    unit/test_manifold_sse_out.cpp
    unit/test_manifold_sse_in.cpp
    unit/test_mcp_request_channels.cpp
    unit/test_manifold_integration_phase34.cpp
)

target_link_libraries(etil_mcp_tests
    PRIVATE
        etil_mcp
        GTest::gtest_main
)

etil_add_link_map(etil_mcp_tests)
gtest_discover_tests(etil_mcp_tests
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)

# HTTP client unit tests (URL validation, SSRF blocklist — no network, safe to run natively)
if(ETIL_BUILD_HTTP_CLIENT)
    add_executable(etil_http_client_tests
        unit/test_url_validation.cpp
        unit/test_http_get.cpp
    )

    target_link_libraries(etil_http_client_tests
        PRIVATE
            etil
            GTest::gtest_main
    )

    etil_add_link_map(etil_http_client_tests)
    gtest_discover_tests(etil_http_client_tests)
endif()

# JWT auth unit tests (no network, safe to run natively)
if(ETIL_BUILD_JWT)
    add_executable(etil_jwt_tests
        unit/test_jwt_auth.cpp
        unit/test_oauth_provider.cpp
        unit/test_auth_config.cpp
    )

    target_link_libraries(etil_jwt_tests
        PRIVATE
            etil_mcp
            GTest::gtest_main
    )

    etil_add_link_map(etil_jwt_tests)
    gtest_discover_tests(etil_jwt_tests)
endif()

# MongoDB unit tests (no network unless ETIL_MONGODB_TEST_URI is set)
if(ETIL_BUILD_MONGODB)
    add_executable(etil_mongo_tests
        unit/test_mongo_client.cpp
        unit/test_aaa.cpp
    )

    target_link_libraries(etil_mongo_tests
        PRIVATE
            etil_mcp
            GTest::gtest_main
    )

    etil_add_link_map(etil_mongo_tests)
    gtest_discover_tests(etil_mongo_tests)
endif()

# Linear algebra unit tests
add_executable(etil_linalg_tests
    unit/test_matrix_primitives.cpp
)

target_link_libraries(etil_linalg_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_linalg_tests)
gtest_discover_tests(etil_linalg_tests)

# Selection engine unit tests
add_executable(etil_selection_tests
    unit/test_selection_engine.cpp
)

target_link_libraries(etil_selection_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_selection_tests)
gtest_discover_tests(etil_selection_tests)

# Evolution engine unit tests
add_executable(etil_evolution_tests
    unit/test_evolution.cpp
    unit/test_evolution_channels.cpp
    unit/test_evolvelogger_absorption.cpp
)

target_link_libraries(etil_evolution_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_evolution_tests)
gtest_discover_tests(etil_evolution_tests)

# ConceptDAG unit tests
add_executable(etil_concept_dag_tests
    unit/test_concept_dag.cpp
)

target_link_libraries(etil_concept_dag_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_concept_dag_tests)
gtest_discover_tests(etil_concept_dag_tests)

# AST decompiler unit tests
add_executable(etil_decompiler_tests
    unit/test_decompiler.cpp
)

target_link_libraries(etil_decompiler_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_decompiler_tests)
gtest_discover_tests(etil_decompiler_tests)

# AST compiler unit tests (round-trip fidelity)
add_executable(etil_ast_compiler_tests
    unit/test_ast_compiler.cpp
)

target_link_libraries(etil_ast_compiler_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_ast_compiler_tests)
gtest_discover_tests(etil_ast_compiler_tests)

# Stack simulator unit tests
add_executable(etil_stack_simulator_tests
    unit/test_stack_simulator.cpp
)

target_link_libraries(etil_stack_simulator_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_stack_simulator_tests)
gtest_discover_tests(etil_stack_simulator_tests)

# SHA-256 unit tests
add_executable(etil_sha256_tests
    unit/test_sha256.cpp
)

target_link_libraries(etil_sha256_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_sha256_tests)
gtest_discover_tests(etil_sha256_tests)

# Signature index unit tests
add_executable(etil_signature_index_tests
    unit/test_signature_index.cpp
)

target_link_libraries(etil_signature_index_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_signature_index_tests)
gtest_discover_tests(etil_signature_index_tests)

# Bridge map unit tests
add_executable(etil_bridge_map_tests
    unit/test_bridge_map.cpp
)

target_link_libraries(etil_bridge_map_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_bridge_map_tests)
gtest_discover_tests(etil_bridge_map_tests)

# Type repair unit tests
add_executable(etil_type_repair_tests
    unit/test_type_repair.cpp
)

target_link_libraries(etil_type_repair_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_type_repair_tests)
gtest_discover_tests(etil_type_repair_tests)

# AST genetic operators unit tests
add_executable(etil_ast_genetic_ops_tests
    unit/test_ast_genetic_ops.cpp
)

target_link_libraries(etil_ast_genetic_ops_tests
    PRIVATE
        etil
        GTest::gtest_main
)

etil_add_link_map(etil_ast_genetic_ops_tests)
gtest_discover_tests(etil_ast_genetic_ops_tests)

# HTTP transport unit tests (helper methods only — no socket, safe to run natively)
add_executable(etil_http_tests
    unit/test_http_transport.cpp
)

target_link_libraries(etil_http_tests
    PRIVATE
        etil_mcp
        GTest::gtest_main
)

etil_add_link_map(etil_http_tests)
gtest_discover_tests(etil_http_tests)

# Phase 7 (v2.16.8) of 20260502G — Service Manager + Manifold
# benchmarks. Built unconditionally when ETIL_BUILD_SERVICES is ON
# (default); skipped on WASM. Not auto-registered as a ctest entry —
# benchmarks run on demand via `bin/etil_service_bench` /
# `bin/etil_manifold_bench`. The numerical merge gates are checked
# manually as part of the Phase 7 close-out, not by CI.
if(ETIL_BUILD_SERVICES AND NOT ETIL_WASM_TARGET)
    add_executable(etil_service_bench
        benchmark/service_rpc_latency.cpp
    )
    target_link_libraries(etil_service_bench
        PRIVATE
            etil
            benchmark::benchmark
    )
    etil_add_link_map(etil_service_bench)

    add_executable(etil_manifold_bench
        benchmark/manifold_throughput.cpp
    )
    target_link_libraries(etil_manifold_bench
        PRIVATE
            etil
            benchmark::benchmark
    )
    etil_add_link_map(etil_manifold_bench)
endif()

# TIL integration tests (bash scripts that run .til files through the REPL)
file(GLOB_RECURSE TIL_TEST_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/til/test_*.sh")
foreach(script ${TIL_TEST_SCRIPTS})
    get_filename_component(test_name ${script} NAME_WE)
    add_test(
        NAME "TIL.${test_name}"
        COMMAND bash ${script}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties("TIL.${test_name}" PROPERTIES
        ENVIRONMENT "ETIL_REPL=${CMAKE_BINARY_DIR}/bin/etil_repl"
    )
endforeach()

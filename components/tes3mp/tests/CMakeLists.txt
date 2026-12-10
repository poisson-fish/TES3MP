function(tes3mp_add_test target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "LABEL" "SOURCES;LIBS;ALLOWED")
    add_executable(${target} ${ARG_SOURCES})
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE ${ARG_LIBS})
    set_target_properties(${target} PROPERTIES FOLDER "TES3MP/Tests")
    tes3mp_enable_runtime_safety(${target})
    if(ARG_ALLOWED)
        tes3mp_verify_target_dependencies(${target} ALLOWED ${ARG_ALLOWED})
    else()
        tes3mp_verify_target_dependencies(${target} ALLOWED ${ARG_LIBS})
    endif()
    tes3mp_verify_target_includes(${target}
        FORBIDDEN ${TES3MP_ENGINE_INDEPENDENT_FORBIDDEN_INCLUDES})
    add_test(NAME ${target} COMMAND $<TARGET_FILE:${target}>)
    if(ARG_LABEL)
        set_tests_properties(${target} PROPERTIES LABELS "${ARG_LABEL}")
    endif()
endfunction()

tes3mp_add_test(tes3mp_protocol_tests
    LABEL protocol
    LIBS tes3mp_test_support
    SOURCES
        test_main.cpp
        strong_value_tests.cpp
        protocol_envelope_tests.cpp
        protocol_frame_tests.cpp
        protocol_handshake_tests.cpp
        protocol_authentication_tests.cpp
        character_profile_tests.cpp
        character_creation_protocol_tests.cpp
        protocol_exchange_tests.cpp
        protocol_pose_tests.cpp
        compact_wire_tests.cpp
        melee_combat_tests.cpp
        combat_replication_tests.cpp
        interactive_object_replication_tests.cpp
        inventory_replication_tests.cpp
        spatial_primitive_tests.cpp
        weather_replication_tests.cpp
        world_time_replication_tests.cpp
)
target_include_directories(tes3mp_protocol_tests PRIVATE
    "${tes3mp_flatbuffers_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../protocol"
)
if(TES3MP_ENABLE_TSAN)
    target_compile_definitions(tes3mp_protocol_tests PRIVATE TES3MP_TEST_TSAN_ALLOCATOR_INTERPOSITION=1)
endif()

foreach(corpus
    protocol_frame
    protocol_handshake
    protocol_authentication
    character_creation_protocol
    protocol_exchange
    protocol_pose
)
    add_test(NAME tes3mp_corpus_${corpus}
        COMMAND $<TARGET_FILE:tes3mp_protocol_tests> --verify-corpus ${corpus}
            "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${corpus}"
    )
    set_tests_properties(tes3mp_corpus_${corpus} PROPERTIES LABELS "corpus")
endforeach()

tes3mp_add_test(tes3mp_transport_tests
    LABEL transport
    LIBS tes3mp_test_support
    SOURCES
        test_main.cpp
        transport_queue_tests.cpp
        transport_lifecycle_tests.cpp
        fault_injection_tests.cpp
)

if(TES3MP_ENABLE_GNS_TRANSPORT)
    add_executable(tes3mp_transport_gns_tests
        test_main.cpp
        transport_gns_tests.cpp
        transport_gns_schedule_tests.cpp
    )
    target_compile_features(tes3mp_transport_gns_tests PRIVATE cxx_std_20)
    target_compile_definitions(tes3mp_transport_gns_tests PRIVATE STEAMNETWORKINGSOCKETS_OPENSOURCE)
    target_include_directories(tes3mp_transport_gns_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_link_libraries(tes3mp_transport_gns_tests PRIVATE
        tes3mp_transport_gns tes3mp_test_support GameNetworkingSockets::static)
    set_target_properties(tes3mp_transport_gns_tests PROPERTIES FOLDER "TES3MP/Tests")
    tes3mp_enable_runtime_safety(tes3mp_transport_gns_tests)
    add_test(NAME tes3mp_transport_gns_tests COMMAND $<TARGET_FILE:tes3mp_transport_gns_tests>)
    set_tests_properties(tes3mp_transport_gns_tests PROPERTIES LABELS "transport-gns")
endif()

set(tes3mp_server_core_test_sources
    test_main.cpp
    authenticated_join_tests.cpp
    canonical_persistence_tests.cpp
    canonical_state_tests.cpp
    deterministic_facilities_tests.cpp
    deterministic_harness_tests.cpp
    observability_tests.cpp
    server_authentication_tests.cpp
    server_command_intake_tests.cpp
    server_command_reducer_tests.cpp
    server_core_property_tests.cpp
    server_core_safety_tests.cpp
    server_lifecycle_tests.cpp
    world_state_tests.cpp
)
if(TES3MP_ENABLE_GNS_TRANSPORT)
    list(APPEND tes3mp_server_core_test_sources credential_crypto_tests.cpp)
endif()

tes3mp_add_test(tes3mp_server_core_tests
    LABEL server-core
    LIBS tes3mp_test_support
    SOURCES ${tes3mp_server_core_test_sources}
)

tes3mp_add_test(tes3mp_client_session_tests
    LABEL client-session
    LIBS tes3mp_test_support
    SOURCES
        test_main.cpp
        client_locomotion_tests.cpp
        headless_client_tests.cpp
        session_state_machine_tests.cpp
)

if(TES3MP_BUILD_FUZZERS)
    function(tes3mp_add_fuzzer target source lib)
        add_executable(${target} ${source})
        target_compile_features(${target} PRIVATE cxx_std_20)
        target_link_libraries(${target} PRIVATE ${lib})
        set_target_properties(${target} PROPERTIES FOLDER "TES3MP/Fuzzers")
        tes3mp_enable_runtime_safety(${target})
        tes3mp_enable_libfuzzer(${target})
        tes3mp_verify_target_dependencies(${target} ALLOWED ${lib})
        tes3mp_verify_target_includes(${target}
            FORBIDDEN ${TES3MP_ENGINE_INDEPENDENT_FORBIDDEN_INCLUDES})
    endfunction()

    tes3mp_add_fuzzer(tes3mp_spatial_round_trip_fuzz fuzz/spatial_round_trip_fuzz.cpp tes3mp_test_support)
    tes3mp_add_fuzzer(tes3mp_protocol_frame_fuzz fuzz/protocol_frame_fuzz.cpp tes3mp_protocol)
    tes3mp_add_fuzzer(tes3mp_protocol_handshake_fuzz fuzz/protocol_handshake_fuzz.cpp tes3mp_protocol)
    tes3mp_add_fuzzer(tes3mp_protocol_authentication_fuzz fuzz/protocol_authentication_fuzz.cpp tes3mp_protocol)
    tes3mp_add_fuzzer(tes3mp_character_creation_protocol_fuzz fuzz/character_creation_protocol_fuzz.cpp tes3mp_protocol)
    tes3mp_add_fuzzer(tes3mp_protocol_exchange_fuzz fuzz/protocol_exchange_fuzz.cpp tes3mp_protocol)
    tes3mp_add_fuzzer(tes3mp_protocol_pose_fuzz fuzz/protocol_pose_fuzz.cpp tes3mp_protocol)
endif()

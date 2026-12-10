include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/TES3MPVerifyTargetBoundaries.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/TES3MPRuntimeSafety.cmake)

add_library(tes3mp_server_app STATIC
    authenticated_join_composition.hpp
    authenticated_join_composition.cpp
    canonical_persistence_file.hpp
    canonical_persistence_file.cpp
    connection_session_coordinator.hpp
    connection_session_coordinator.cpp
    interest_projection.hpp
    interest_projection.cpp
    inventory_command_binding.hpp
    inventory_command_binding.cpp
    inventory_interest_projection.hpp
    inventory_interest_projection.cpp
    native_environment_service.hpp
    native_inventory_service.hpp
    player_identity_file.hpp
    player_identity_file.cpp
    queue_telemetry.hpp
    queue_telemetry.cpp
    resume_token_context.hpp
    resume_token_context.cpp
    server_application.hpp
    server_application.cpp
    server_config.hpp
    server_config.cpp
    server_protocol_profile.hpp
    weather_projection.hpp
    weather_projection.cpp
    world_content.hpp
    world_content.cpp
    world_time_projection.hpp
    world_time_projection.cpp
)
add_library(TES3MP::ServerApp ALIAS tes3mp_server_app)
target_compile_features(tes3mp_server_app PUBLIC cxx_std_20)
target_include_directories(tes3mp_server_app PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_link_libraries(tes3mp_server_app PUBLIC tes3mp_protocol tes3mp_transport tes3mp_server_core)
set_target_properties(tes3mp_server_app PROPERTIES FOLDER "TES3MP")
tes3mp_enable_runtime_safety(tes3mp_server_app)

tes3mp_verify_target_dependencies(tes3mp_server_app
    ALLOWED tes3mp_protocol tes3mp_transport tes3mp_server_core)
tes3mp_verify_target_includes(tes3mp_server_app FORBIDDEN "apps/openmw" "tes3mp/test_support")

if(TES3MP_ENABLE_GNS_TRANSPORT AND (BUILD_OPENMW OR BUILD_OPENMW_TESTS))
    add_executable(tes3mp_server main.cpp)
    target_compile_features(tes3mp_server PRIVATE cxx_std_20)
    target_link_libraries(tes3mp_server PRIVATE
        tes3mp_server_app tes3mp_transport_gns tes3mp_native_inventory_host)
    set_target_properties(tes3mp_server PROPERTIES FOLDER "TES3MP")
    tes3mp_enable_runtime_safety(tes3mp_server)
    tes3mp_verify_target_dependencies(tes3mp_server
        ALLOWED tes3mp_server_app tes3mp_transport_gns tes3mp_native_inventory_host)
endif()

if(TES3MP_BUILD_TESTS)
    add_executable(tes3mp_server_app_tests
        server_app_tests_main.cpp
        server_app_tests.cpp
        canonical_persistence_file_tests.cpp
    )
    target_compile_features(tes3mp_server_app_tests PRIVATE cxx_std_20)
    target_link_libraries(tes3mp_server_app_tests PRIVATE tes3mp_server_app)
    set_target_properties(tes3mp_server_app_tests PROPERTIES FOLDER "TES3MP/Tests")
    tes3mp_enable_runtime_safety(tes3mp_server_app_tests)
    tes3mp_verify_target_dependencies(tes3mp_server_app_tests ALLOWED tes3mp_server_app)
    add_test(NAME tes3mp_server_app_tests COMMAND $<TARGET_FILE:tes3mp_server_app_tests>)
    set_tests_properties(tes3mp_server_app_tests PROPERTIES LABELS "server-app")
endif()

include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/TES3MPVerifyTargetBoundaries.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/TES3MPRuntimeSafety.cmake)

tes3mp_validate_runtime_safety()

add_library(openmw_tes3mp_adapter STATIC
    adapter.cpp
    adapter.hpp
    client_connection.cpp
    client_connection.hpp
    engine_coordinator.hpp
    movement_mapping.cpp
    movement_mapping.hpp
    player_profile_manager.cpp
    player_profile_manager.hpp
    providers.hpp
    remote_motion.cpp
    remote_motion.hpp
)
add_library(TES3MP::OpenMWAdapter ALIAS openmw_tes3mp_adapter)

target_compile_features(openmw_tes3mp_adapter PUBLIC cxx_std_20)
target_include_directories(openmw_tes3mp_adapter
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)
target_link_libraries(openmw_tes3mp_adapter
    PUBLIC tes3mp_client_session
)
if(TARGET TES3MP::GameNetworkingSocketsTransport)
    target_link_libraries(openmw_tes3mp_adapter PRIVATE TES3MP::GameNetworkingSocketsTransport)
    target_compile_definitions(openmw_tes3mp_adapter PRIVATE TES3MP_OPENMW_HAS_GNS)
endif()
set_target_properties(openmw_tes3mp_adapter PROPERTIES FOLDER "TES3MP")
tes3mp_enable_runtime_safety(openmw_tes3mp_adapter)

if(TARGET TES3MP::GameNetworkingSocketsTransport)
    tes3mp_verify_target_dependencies(openmw_tes3mp_adapter
        ALLOWED tes3mp_client_session TES3MP::GameNetworkingSocketsTransport)
else()
    tes3mp_verify_target_dependencies(openmw_tes3mp_adapter
        ALLOWED tes3mp_client_session)
endif()

if(TARGET openmw-lib)
    add_library(openmw_tes3mp_desktop_providers STATIC
        desktop_providers.cpp
        desktop_providers.hpp
    )
    if(TES3MP_ENABLE_DESKTOP_AUTOMATION)
        target_sources(openmw_tes3mp_desktop_providers PRIVATE
            desktop_automation.cpp
            desktop_automation.hpp
            native_inventory_automation.cpp
        )
        target_compile_definitions(openmw_tes3mp_desktop_providers PUBLIC TES3MP_OPENMW_DESKTOP_AUTOMATION)
    endif()
    add_library(TES3MP::OpenMWDesktopProviders ALIAS openmw_tes3mp_desktop_providers)

    target_compile_features(openmw_tes3mp_desktop_providers PUBLIC cxx_std_20)
    target_link_libraries(openmw_tes3mp_desktop_providers
        PUBLIC TES3MP::OpenMWAdapter
        PRIVATE openmw-lib
    )
    set_target_properties(openmw_tes3mp_desktop_providers PROPERTIES FOLDER "TES3MP")
    tes3mp_enable_runtime_safety(openmw_tes3mp_desktop_providers)
    tes3mp_verify_target_dependencies(openmw_tes3mp_desktop_providers
        ALLOWED TES3MP::OpenMWAdapter openmw-lib)
endif()

if(TES3MP_BUILD_TESTS)
    add_executable(openmw_tes3mp_adapter_tests adapter_tests.cpp)
    target_compile_features(openmw_tes3mp_adapter_tests PRIVATE cxx_std_20)
    target_link_libraries(openmw_tes3mp_adapter_tests PRIVATE
        TES3MP::OpenMWAdapter tes3mp_server_core)
    if(TARGET TES3MP::GameNetworkingSocketsTransport)
        target_link_libraries(openmw_tes3mp_adapter_tests PRIVATE TES3MP::GameNetworkingSocketsTransport)
        target_compile_definitions(openmw_tes3mp_adapter_tests PRIVATE TES3MP_ADAPTER_TEST_HAS_GNS)
    endif()
    set_target_properties(openmw_tes3mp_adapter_tests PROPERTIES FOLDER "TES3MP/Tests")
    tes3mp_enable_runtime_safety(openmw_tes3mp_adapter_tests)
    if(TARGET TES3MP::GameNetworkingSocketsTransport)
        tes3mp_verify_target_dependencies(openmw_tes3mp_adapter_tests
            ALLOWED TES3MP::OpenMWAdapter tes3mp_server_core TES3MP::GameNetworkingSocketsTransport)
    else()
        tes3mp_verify_target_dependencies(openmw_tes3mp_adapter_tests
            ALLOWED TES3MP::OpenMWAdapter tes3mp_server_core)
    endif()
    add_test(NAME openmw_tes3mp_adapter_tests COMMAND $<TARGET_FILE:openmw_tes3mp_adapter_tests>)
    set_tests_properties(openmw_tes3mp_adapter_tests PROPERTIES LABELS "adapter")
endif()

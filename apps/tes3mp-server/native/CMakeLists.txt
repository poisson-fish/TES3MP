set(TES3MP_OPENMW_CFG_DIR "" CACHE PATH
    "Optional OpenMW config directory containing Morrowind.esm for CTest native integration tests")

# Engine-backed authoritative server runtime leaves. Components under
# components/tes3mp remain independent of OpenMW; engine and network types meet
# only in these dedicated server-runtime targets.
add_library(tes3mp_native_equipment_runtime STATIC
    actor_inventory.hpp
    connected_runtime.cpp
    door_codec.cpp
    door_codec.hpp
    equipment_codec.cpp
    equipment_codec.hpp
    equipment_command.hpp
    equipment_runtime.cpp
    equipment_runtime.hpp
    equipment_session.cpp
    equipment_session.hpp
    inventory_identity.hpp
    inventory_transfer_command.cpp
    inventory_transfer_command.hpp
    ordinary_door.cpp
    ordinary_door.hpp
    persistence.hpp
    session_commit.hpp
    world_items.cpp
)
target_compile_features(tes3mp_native_equipment_runtime PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_equipment_runtime PRIVATE openmw-lib)
set_target_properties(tes3mp_native_equipment_runtime PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_equipment_runtime ALLOWED openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_equipment_runtime
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_library(tes3mp_native_loadout STATIC
    cell_selection.hpp
    loadout.cpp
    loadout.hpp
    placed_containers.cpp
    placed_door.cpp
)
target_compile_features(tes3mp_native_loadout PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_loadout PRIVATE
    tes3mp_native_equipment_runtime openmw-lib Boost::program_options)
set_target_properties(tes3mp_native_loadout PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_loadout
    ALLOWED tes3mp_native_equipment_runtime openmw-lib Boost::program_options)
tes3mp_verify_target_includes(tes3mp_native_loadout
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

# Read-only stock OpenMW scene queries. No graphics context or gameplay writer.
add_library(tes3mp_native_placement_scene STATIC
    placement_scene.cpp
    placement_scene.hpp
)
target_compile_features(tes3mp_native_placement_scene PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_placement_scene PRIVATE
    tes3mp_native_loadout tes3mp_server_app openmw-lib)
set_target_properties(tes3mp_native_placement_scene PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_placement_scene
    ALLOWED tes3mp_native_loadout tes3mp_server_app openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_placement_scene
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwphysics")

add_library(tes3mp_native_actor_runtime STATIC
    actor_processing_regions.hpp
    actor_scene.cpp
    actor_scene.hpp
    ai_magic.cpp
    ai_magic.hpp
    cast_animation.cpp
    cast_animation.hpp
    hit_animation.cpp
    hit_animation.hpp
    magic_runtime.cpp
    magic_runtime.hpp
    melee_animation.cpp
    melee_animation.hpp
)
target_compile_features(tes3mp_native_actor_runtime PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_actor_runtime PRIVATE tes3mp_native_loadout openmw-lib)
set_target_properties(tes3mp_native_actor_runtime PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_actor_runtime ALLOWED tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_actor_runtime
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_library(tes3mp_native_world_script STATIC
    actor_ai.cpp
    actor_ai.hpp
    content_admission.cpp
    content_admission.hpp
    lua_runtime.cpp
    lua_runtime.hpp
    personal_script.cpp
    personal_script.hpp
    world_script.cpp
    world_script.hpp
)
target_compile_features(tes3mp_native_world_script PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_world_script PRIVATE openmw-lib tes3mp_server_core)
set_target_properties(tes3mp_native_world_script PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_world_script ALLOWED openmw-lib tes3mp_server_core)
tes3mp_verify_target_includes(tes3mp_native_world_script
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_library(tes3mp_native_character_construction STATIC
    character_construction.cpp
    character_construction.hpp
)
target_compile_features(tes3mp_native_character_construction PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_character_construction PUBLIC tes3mp_server_core PRIVATE openmw-lib)
set_target_properties(tes3mp_native_character_construction PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_character_construction ALLOWED tes3mp_server_core openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_character_construction
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_library(tes3mp_native_inventory_service STATIC
    actor_campaign.hpp
    actor_spawns.hpp
    area_doors.cpp
    dynamic_actor_set.hpp
    faction_scripts.cpp
    faction_scripts.hpp
    inventory_service.cpp
    inventory_service.hpp
    inventory_service_cells.cpp
    inventory_service_helpers.cpp
    inventory_service_internal.hpp
    inventory_service_player.cpp
    inventory_service_projection.cpp
    inventory_service_recovery.cpp
    inventory_service_stories.cpp
    player_physics.hpp
    sparse_world_save.cpp
    sparse_world_save.hpp
    stock_actor_script.hpp
)
target_compile_features(tes3mp_native_inventory_service PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_inventory_service
    PUBLIC tes3mp_server_app
    PRIVATE
        tes3mp_native_equipment_runtime
        tes3mp_native_actor_runtime
        tes3mp_native_character_construction
        tes3mp_native_world_script
        openmw-lib
)
set_target_properties(tes3mp_native_inventory_service PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_inventory_service
    ALLOWED
        tes3mp_native_equipment_runtime
        tes3mp_native_actor_runtime
        tes3mp_native_character_construction
        tes3mp_native_world_script
        tes3mp_server_app
        openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_inventory_service
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_library(tes3mp_native_inventory_host STATIC
    environment.cpp
    environment.hpp
    inventory_host.cpp
    inventory_host.hpp
    world_script_admission.hpp
)
target_compile_features(tes3mp_native_inventory_host PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_inventory_host
    PUBLIC tes3mp_native_inventory_service
    PRIVATE
        tes3mp_native_loadout
        tes3mp_native_placement_scene
        tes3mp_native_character_construction
        tes3mp_native_world_script
        openmw-lib
)
set_target_properties(tes3mp_native_inventory_host PROPERTIES FOLDER "TES3MP/Native")
tes3mp_verify_target_dependencies(tes3mp_native_inventory_host
    ALLOWED
        tes3mp_native_inventory_service
        tes3mp_native_loadout
        tes3mp_native_placement_scene
        tes3mp_native_character_construction
        tes3mp_native_world_script
        openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_inventory_host
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_executable(tes3mp_native_bootstrap
    bootstrap.cpp
    world_script_admission.hpp
)
target_compile_features(tes3mp_native_bootstrap PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_bootstrap PRIVATE
    tes3mp_native_loadout tes3mp_server_core tes3mp_native_world_script)
set_target_properties(tes3mp_native_bootstrap PROPERTIES FOLDER "TES3MP")
tes3mp_verify_target_dependencies(tes3mp_native_bootstrap
    ALLOWED tes3mp_native_loadout tes3mp_server_core tes3mp_native_world_script)

if(TES3MP_BUILD_TESTS)
    add_executable(tes3mp_native_unit_tests
        native_unit_tests_main.cpp
        actor_physics_tests.cpp
        ai_magic_tests.cpp
        character_construction_tests.cpp
        dialogue_tests.cpp
        dynamic_actor_ownership.hpp
        dynamic_actor_tests.cpp
        melee_state_tests.cpp
        script_context_tests.cpp
        world_script_tests.cpp
    )
    target_compile_features(tes3mp_native_unit_tests PRIVATE cxx_std_20)
    target_link_libraries(tes3mp_native_unit_tests PRIVATE
        tes3mp_native_world_script
        tes3mp_native_character_construction
        tes3mp_native_actor_runtime
        tes3mp_native_loadout
        tes3mp_server_app
        tes3mp_server_core
        openmw-lib
    )
    set_target_properties(tes3mp_native_unit_tests PROPERTIES FOLDER "TES3MP/Tests")
    if(MSVC)
        target_link_options(tes3mp_native_unit_tests PRIVATE /STACK:8388608)
    endif()
    tes3mp_verify_target_dependencies(tes3mp_native_unit_tests
        ALLOWED
            tes3mp_native_world_script
            tes3mp_native_character_construction
            tes3mp_native_actor_runtime
            tes3mp_native_loadout
            tes3mp_server_app
            tes3mp_server_core
            openmw-lib)
    tes3mp_verify_target_includes(tes3mp_native_unit_tests FORBIDDEN "apps/openmw/mwrender")
    add_test(NAME tes3mp_native_unit_tests COMMAND $<TARGET_FILE:tes3mp_native_unit_tests>)
    set_tests_properties(tes3mp_native_unit_tests PROPERTIES LABELS "native-unit")

    add_executable(tes3mp_native_integration_tests
        native_integration_tests_main.cpp
        actor_region_tests.cpp
        door_tests.cpp
        door_tests.hpp
        environment_tests.cpp
        environment_tests.hpp
        exploration_tests.cpp
        loadout_tests.cpp
        melee_presentation_tests.cpp
        placement_tests.cpp
        placement_tests.hpp
    )
    target_compile_features(tes3mp_native_integration_tests PRIVATE cxx_std_20)
    target_compile_definitions(tes3mp_native_integration_tests PRIVATE
        TES3MP_SETTINGS_DEFAULT_CFG="${CMAKE_SOURCE_DIR}/files/settings-default.cfg")
    target_link_libraries(tes3mp_native_integration_tests PRIVATE
        tes3mp_native_loadout
        tes3mp_native_actor_runtime
        tes3mp_native_inventory_host
        tes3mp_native_inventory_service
        tes3mp_client_session
        TES3MP::OpenMWAdapter
    )
    set_target_properties(tes3mp_native_integration_tests PROPERTIES FOLDER "TES3MP/Tests")
    if(MSVC)
        target_link_options(tes3mp_native_integration_tests PRIVATE /STACK:8388608)
    endif()
    tes3mp_verify_target_dependencies(tes3mp_native_integration_tests
        ALLOWED
            tes3mp_native_loadout
            tes3mp_native_actor_runtime
            tes3mp_native_inventory_host
            tes3mp_native_inventory_service
            tes3mp_client_session
            TES3MP::OpenMWAdapter)
    if(TES3MP_OPENMW_CFG_DIR AND EXISTS "${TES3MP_OPENMW_CFG_DIR}/openmw.cfg")
        add_test(NAME tes3mp_native_integration_tests
            COMMAND $<TARGET_FILE:tes3mp_native_integration_tests> --config "${TES3MP_OPENMW_CFG_DIR}")
        set_tests_properties(tes3mp_native_integration_tests PROPERTIES LABELS "native-integration")
    endif()
endif()

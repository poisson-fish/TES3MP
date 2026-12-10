# Temporary M1 link: openmw-lib brings rendering/audio/UI libraries into the
# dependency graph, but the loader does not initialize those services. Replace
# this edge with extracted engine content/runtime libraries before production
# headless packaging. Do not relax components/tes3mp's independent boundaries.
add_library(tes3mp_native_equipment_runtime STATIC
    equipment_runtime.cpp equipment_runtime.hpp equipment_command.hpp inventory_identity.hpp actor_inventory.hpp
    connected_runtime.cpp world_items.cpp door_runtime.cpp ordinary_door.cpp ordinary_door.hpp door_codec.cpp door_codec.hpp equipment_session.cpp equipment_session.hpp inventory_transfer_command.cpp inventory_transfer_command.hpp
    equipment_codec.cpp equipment_codec.hpp equipment_file.cpp equipment_file.hpp
    bounded_file.cpp bounded_file.hpp persistence.hpp runtime_phases.hpp session_commit.hpp)
target_compile_features(tes3mp_native_equipment_runtime PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_equipment_runtime PRIVATE openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_equipment_runtime ALLOWED openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_equipment_runtime
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender"
        "test_allocations.hpp" "equipment_tests.hpp" "transfer_rehearsal.hpp" "transfer_file_sink.hpp")

add_library(tes3mp_native_loadout STATIC loadout.cpp loadout.hpp cell_selection.hpp diagnostic.hpp inventory.cpp enchantment.cpp equipment_probe.cpp placed_containers.cpp placed_door.cpp)
target_compile_features(tes3mp_native_loadout PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_loadout PRIVATE tes3mp_native_equipment_runtime openmw-lib Boost::program_options)
tes3mp_verify_target_dependencies(tes3mp_native_loadout ALLOWED tes3mp_native_equipment_runtime openmw-lib Boost::program_options)
tes3mp_verify_target_includes(tes3mp_native_loadout
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/loadout-dependencies-$<CONFIG>.txt"
    CONTENT "Probe direct: tes3mp_native_loadout\nLoadout direct: $<TARGET_PROPERTY:tes3mp_native_loadout,LINK_LIBRARIES>\nEquipment runtime direct: $<TARGET_PROPERTY:tes3mp_native_equipment_runtime,LINK_LIBRARIES>\nOpenMW direct: $<TARGET_PROPERTY:openmw-lib,LINK_LIBRARIES>\nComponents direct: $<TARGET_PROPERTY:components,LINK_LIBRARIES>\nInitialized: ConfigurationManager, Utf8Encoder, ReadersCache, EsmLoader, ESMStore\nInventory mode additionally initializes: engine classes, WorldModel (one-entry cache), ManualRef, base ContainerStore, CompilerContext/extensions, ScriptManager (declarations only), LocalScripts\nEquipment mode additionally initializes: EquipmentRuntime, two actor InventoryStores, owned effects, plain-shirt transfer/drop/take and coherent session persistence/restart with an optional shared base ContainerStore; NPC stats and declaration locals when requested\nNot constructed: World, Environment, renderer, UI, audio, Lua runtime\nNot exercised: script instructions, live-world compiler queries, global script startup\n")

# Read-only stock OpenMW scene queries. No graphics context or gameplay writer.
add_library(tes3mp_native_placement_scene STATIC placement_scene.cpp placement_scene.hpp)
target_compile_features(tes3mp_native_placement_scene PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_placement_scene PRIVATE tes3mp_native_loadout tes3mp_server_app openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_placement_scene
    ALLOWED tes3mp_native_loadout tes3mp_server_app openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_placement_scene
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwphysics")

# Detached M4 navigation/physics candidates; the host owns durable installation.
add_library(tes3mp_native_actor_runtime STATIC actor_scene.cpp actor_scene.hpp actor_processing_regions.hpp melee_animation.cpp melee_animation.hpp
    magic_runtime.cpp magic_runtime.hpp ai_magic.cpp ai_magic.hpp cast_animation.cpp cast_animation.hpp
    hit_animation.cpp hit_animation.hpp)
target_compile_features(tes3mp_native_actor_runtime PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_actor_runtime PRIVATE tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_actor_runtime ALLOWED tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_actor_runtime
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

# Concrete application adapter; engine/network types meet only in this leaf.
add_library(tes3mp_native_world_script STATIC
    world_script.cpp world_script.hpp
    personal_script.cpp personal_script.hpp
    content_admission.cpp content_admission.hpp
    lua_runtime.cpp lua_runtime.hpp)
target_compile_features(tes3mp_native_world_script PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_world_script PRIVATE openmw-lib tes3mp_server_core)
tes3mp_verify_target_dependencies(tes3mp_native_world_script ALLOWED openmw-lib tes3mp_server_core)
tes3mp_verify_target_includes(tes3mp_native_world_script
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_executable(tes3mp_native_world_script_tests world_script_tests.cpp)
target_compile_features(tes3mp_native_world_script_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_world_script_tests PRIVATE tes3mp_native_world_script tes3mp_server_core tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_world_script_tests
    ALLOWED tes3mp_native_world_script tes3mp_server_core tes3mp_native_loadout openmw-lib)
set_target_properties(tes3mp_native_world_script tes3mp_native_world_script_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

add_executable(tes3mp_native_dialogue_tests dialogue_tests.cpp)
target_compile_features(tes3mp_native_dialogue_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_dialogue_tests PRIVATE tes3mp_native_world_script tes3mp_server_core openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_dialogue_tests ALLOWED tes3mp_native_world_script tes3mp_server_core openmw-lib)
set_target_properties(tes3mp_native_dialogue_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

# Scoped stock reference/faction callers on staged state; no live quest admission.
add_executable(tes3mp_native_script_context_tests script_context_tests.cpp)
target_compile_features(tes3mp_native_script_context_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_script_context_tests PRIVATE openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_script_context_tests ALLOWED openmw-lib)
set_target_properties(tes3mp_native_script_context_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

add_library(tes3mp_native_inventory_service STATIC
    inventory_service.cpp
    inventory_service.hpp
    inventory_service_internal.hpp
    inventory_service_helpers.cpp
    inventory_service_recovery.cpp
    inventory_service_stories.cpp
    inventory_service_player.cpp
    inventory_service_projection.cpp
    inventory_service_cells.cpp
    sparse_world_save.hpp
    sparse_world_save.cpp
    area_doors.cpp
    faction_scripts.cpp faction_scripts.hpp)
target_compile_features(tes3mp_native_inventory_service PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_inventory_service PUBLIC tes3mp_server_app PRIVATE tes3mp_native_equipment_runtime tes3mp_native_actor_runtime tes3mp_native_character_construction tes3mp_native_world_script openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_inventory_service
    ALLOWED tes3mp_native_equipment_runtime tes3mp_native_actor_runtime tes3mp_native_character_construction tes3mp_native_world_script tes3mp_server_app openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_inventory_service
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender" "transfer_rehearsal.hpp" "equipment_tests.hpp")

# Read-only chargen preparation shared with stock OpenMW. Native actor-image
# installation remains a separate transaction seam in the inventory host.
add_library(tes3mp_native_character_construction STATIC character_construction.cpp character_construction.hpp)
target_compile_features(tes3mp_native_character_construction PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_character_construction PUBLIC tes3mp_server_core PRIVATE openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_character_construction ALLOWED tes3mp_server_core openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_character_construction
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

add_executable(tes3mp_native_character_tests character_construction_tests.cpp)
target_compile_features(tes3mp_native_character_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_character_tests PRIVATE tes3mp_native_character_construction tes3mp_server_app openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_character_tests
    ALLOWED tes3mp_native_character_construction tes3mp_server_app openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_character_tests
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")
set_target_properties(tes3mp_native_character_construction tes3mp_native_character_tests
    PROPERTIES FOLDER "TES3MP/NativeProbe")

add_library(tes3mp_native_inventory_host STATIC inventory_host.cpp inventory_host.hpp environment.cpp environment.hpp
    world_script_admission.hpp)
target_compile_features(tes3mp_native_inventory_host PUBLIC cxx_std_20)
target_link_libraries(tes3mp_native_inventory_host PUBLIC tes3mp_native_inventory_service
    PRIVATE tes3mp_native_loadout tes3mp_native_placement_scene tes3mp_native_character_construction tes3mp_native_world_script openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_inventory_host
    ALLOWED tes3mp_native_inventory_service tes3mp_native_loadout tes3mp_native_placement_scene tes3mp_native_character_construction tes3mp_native_world_script openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_inventory_host
    FORBIDDEN "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender" "transfer_rehearsal.hpp" "equipment_tests.hpp")

add_executable(tes3mp_native_loadout_probe main.cpp)
add_executable(tes3mp_native_bootstrap bootstrap.cpp world_script_admission.hpp)
target_link_libraries(tes3mp_native_bootstrap PRIVATE tes3mp_native_loadout tes3mp_server_core tes3mp_native_world_script)
tes3mp_verify_target_dependencies(tes3mp_native_bootstrap ALLOWED tes3mp_native_loadout tes3mp_server_core tes3mp_native_world_script)
target_link_libraries(tes3mp_native_loadout_probe PRIVATE tes3mp_native_loadout)
tes3mp_verify_target_dependencies(tes3mp_native_loadout_probe ALLOWED tes3mp_native_loadout)

add_executable(tes3mp_native_actor_probe actor_probe.cpp)
target_link_libraries(tes3mp_native_actor_probe PRIVATE tes3mp_native_actor_runtime tes3mp_native_loadout)
tes3mp_verify_target_dependencies(tes3mp_native_actor_probe ALLOWED tes3mp_native_actor_runtime tes3mp_native_loadout)

# Standalone, filtered synthetic checks, not the upstream openmw-tests target.
add_executable(tes3mp_native_actor_region_tests actor_region_tests.cpp)
target_compile_features(tes3mp_native_actor_region_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_actor_region_tests PRIVATE tes3mp_native_actor_runtime tes3mp_native_loadout)
tes3mp_verify_target_dependencies(tes3mp_native_actor_region_tests ALLOWED tes3mp_native_actor_runtime tes3mp_native_loadout)
tes3mp_verify_target_includes(tes3mp_native_actor_region_tests
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")
set_target_properties(tes3mp_native_actor_region_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

add_executable(tes3mp_native_exploration_tests exploration_tests.cpp)
target_compile_features(tes3mp_native_exploration_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_exploration_tests PRIVATE tes3mp_native_inventory_host tes3mp_native_inventory_service)
tes3mp_verify_target_dependencies(tes3mp_native_exploration_tests ALLOWED tes3mp_native_inventory_host tes3mp_native_inventory_service)
set_target_properties(tes3mp_native_exploration_tests PROPERTIES FOLDER "TES3MP/NativeProbe")
if(MSVC)
    target_link_options(tes3mp_native_exploration_tests PRIVATE /STACK:8388608)
endif()

add_executable(tes3mp_native_dynamic_actor_tests dynamic_actor_tests.cpp dynamic_actor_ownership.hpp)
target_compile_features(tes3mp_native_dynamic_actor_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_dynamic_actor_tests PRIVATE openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_dynamic_actor_tests ALLOWED openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_dynamic_actor_tests
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")
set_target_properties(tes3mp_native_dynamic_actor_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

add_executable(tes3mp_native_ai_magic_tests ai_magic_tests.cpp)
target_compile_features(tes3mp_native_ai_magic_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_ai_magic_tests PRIVATE tes3mp_native_actor_runtime tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_ai_magic_tests ALLOWED tes3mp_native_actor_runtime tes3mp_native_loadout openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_ai_magic_tests
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")

# M4 movement seam only: the stock solver is linked, without constructing its
# World/renderer/player services. This does not yet install an NPC authority.
add_executable(tes3mp_native_actor_tests actor_physics_tests.cpp)
target_compile_features(tes3mp_native_actor_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_actor_tests PRIVATE openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_actor_tests ALLOWED openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_actor_tests
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")
set_target_properties(tes3mp_native_actor_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

# Explicit actor/clock and gameplay text-key primitives shared with stock melee.
# This is a headless mechanics check, not a network encounter acceptance test.
add_executable(tes3mp_native_melee_tests melee_state_tests.cpp)
target_compile_features(tes3mp_native_melee_tests PRIVATE cxx_std_20)
target_link_libraries(tes3mp_native_melee_tests PRIVATE tes3mp_native_actor_runtime openmw-lib)
tes3mp_verify_target_dependencies(tes3mp_native_melee_tests ALLOWED tes3mp_native_actor_runtime openmw-lib)
tes3mp_verify_target_includes(tes3mp_native_melee_tests
    FORBIDDEN "components/tes3mp" "apps/openmw/mwbase" "apps/openmw/mwgui" "apps/openmw/mwrender")
set_target_properties(tes3mp_native_melee_tests PROPERTIES FOLDER "TES3MP/NativeProbe")

add_executable(tes3mp_native_loadout_tests loadout_tests.cpp environment_tests.cpp environment_tests.hpp
    melee_presentation_tests.cpp
    ../server_app_tests.cpp
    inventory_service_tests.cpp inventory_service_tests.hpp
    placed_container_tests.cpp placement_tests.cpp door_tests.cpp door_tests.hpp
    equipment_tests.cpp equipment_tests.hpp equipment_command.hpp
    transfer_rehearsal.cpp transfer_rehearsal.hpp transfer_rehearsal_tests.cpp
    transfer_save_codec.cpp transfer_save_codec.hpp
    transfer_restart.cpp
    transfer_file_sink.cpp transfer_file_sink.hpp
    transfer_rehearsal_command.cpp
    inventory_view.cpp inventory_view.hpp
    test_allocations.cpp test_allocations.hpp)
target_link_libraries(tes3mp_native_loadout_tests PRIVATE tes3mp_native_loadout tes3mp_native_inventory_host tes3mp_native_inventory_service tes3mp_client_session openmw_tes3mp_adapter)
if(MSVC)
    # Composed recovery fixtures retain several full campaign candidates.
    # Match the usual 8 MiB desktop test stack instead of Windows' 1 MiB default.
    target_link_options(tes3mp_native_loadout_tests PRIVATE /STACK:8388608)
endif()
target_compile_definitions(tes3mp_native_loadout_tests PRIVATE TES3MP_NATIVE_INVENTORY_SCENARIO
    TES3MP_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/../../..")
tes3mp_verify_target_dependencies(tes3mp_native_loadout_tests ALLOWED tes3mp_native_loadout tes3mp_native_inventory_host tes3mp_native_inventory_service tes3mp_client_session openmw_tes3mp_adapter)
set_target_properties(tes3mp_native_equipment_runtime tes3mp_native_loadout tes3mp_native_loadout_probe tes3mp_native_loadout_tests
    PROPERTIES FOLDER "TES3MP/NativeProbe")

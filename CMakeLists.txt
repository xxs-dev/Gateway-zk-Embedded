cmake_minimum_required(VERSION 3.20)
project(ModbusRtu)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_COLOR_DIAGNOSTICS OFF)

option(GATEWAY_ENABLE_SIZE_OPTIMIZATIONS "Enable function/data section GC for smaller edge binaries" ON)
option(GATEWAY_ENABLE_IEC61850_SERVER "Build optional IEC 61850 MMS server binary (requires approved libiec61850 license)" OFF)
if(GATEWAY_ENABLE_IEC61850_SERVER)
    if(NOT "${GATEWAY_IEC61850_LICENSE_APPROVED}" STREQUAL "ON")
        message(FATAL_ERROR "MmsServer refused: explicit GATEWAY_IEC61850_LICENSE_APPROVED=ON required")
    endif()
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
       NOT IS_ABSOLUTE "${GATEWAY_IEC61850_LIBRARY}" OR NOT EXISTS "${GATEWAY_IEC61850_LIBRARY}" OR
       IS_DIRECTORY "${GATEWAY_IEC61850_LIBRARY}" OR
       NOT "${GATEWAY_IEC61850_LIBRARY}" MATCHES "/libiec61850[.](a|so([.][0-9]+)*)$" OR
       NOT IS_ABSOLUTE "${GATEWAY_IEC61850_INCLUDE_DIR}" OR
       IS_DIRECTORY "${GATEWAY_IEC61850_INCLUDE_DIR}/iec61850_server.h" OR
       NOT EXISTS "${GATEWAY_IEC61850_INCLUDE_DIR}/iec61850_server.h")
        message(FATAL_ERROR "MmsServer requires Linux and approved local absolute GATEWAY_IEC61850_LIBRARY and GATEWAY_IEC61850_INCLUDE_DIR paths")
    endif()
endif()
include(CTest)
if(BUILD_TESTING)
    add_executable(manual_recovery_test tools/manual_recovery_test.cpp)
    target_include_directories(manual_recovery_test PRIVATE include)
    add_test(NAME manual_recovery COMMAND manual_recovery_test)
endif()
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(ota_query_crypto_test tools/ota_query_crypto_test.cpp src/ota_query_crypto.cpp)
    target_include_directories(ota_query_crypto_test PRIVATE include)
    target_link_libraries(ota_query_crypto_test PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME ota_query_crypto
        COMMAND bash "${CMAKE_SOURCE_DIR}/tools/ota_query_crypto_local_test.sh" $<TARGET_FILE:ota_query_crypto_test>)
    set_tests_properties(ota_query_crypto PROPERTIES TIMEOUT 30)
endif()
if(BUILD_TESTING AND UNIX)
    add_executable(channel_trace_test tools/channel_trace_test.cpp src/channel_trace.cpp)
    target_include_directories(channel_trace_test PRIVATE include)
    target_link_libraries(channel_trace_test PRIVATE pthread)
    add_test(NAME channel_trace COMMAND channel_trace_test)
    set_tests_properties(channel_trace PROPERTIES TIMEOUT 10)
endif()

add_executable(ems_control_mode_test EXCLUDE_FROM_ALL tools/ems_control_mode_test.cpp)
target_link_libraries(ems_control_mode_test PRIVATE edge_gateway)
add_test(NAME ems_control_mode_test COMMAND ems_control_mode_test)

add_library(edge_gateway
    $<$<PLATFORM_ID:Linux>:src/station_ccu_anchor.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_ipc.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_client_bridge.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_intent_ports.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_coord_dispatch_ingress.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_host.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_ledger.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ccu_egress_gate.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_coord_ha.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ha_mirror.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_ha_failover.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_iec104_mapping.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_iec104_server.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_iec104_wire.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_iec104_gate_port.cpp>
    src/station_dual_lan.cpp
    src/station_dual_lan_linux.cpp
    src/station_ups_storage.cpp
    src/station_ups.cpp
    $<$<PLATFORM_ID:Linux>:src/station_dispatch_arbiter.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_coord_point_bus.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_coord_gate_port.cpp>
    $<$<PLATFORM_ID:Linux>:src/station_cluster_allocator.cpp>
    src/station_agc_projection.cpp
    src/station_safety_runtime.cpp
    src/station_role_policy.cpp
    src/station_atomic_sample_ring.cpp
    src/station_time_sync.cpp
    src/station_time_witness.cpp
    src/station_time_sync_linux.cpp
    src/station_v11_supply_gate.cpp
    src/station_v11_projector.cpp
    src/maintenance_v2/v2_json.cpp
    src/maintenance_v2/v2_crypto.cpp
    src/maintenance_v2/v2_files.cpp
    src/maintenance_v2/v2_process.cpp
    src/channel_trace.cpp
    src/validation/device_config_validation.cpp
    src/validation/modbus_validation.cpp
    src/validation/dlt645_validation.cpp
    src/validation/iec_validation.cpp
    src/validation/can_validation.cpp
    src/validation/dio_validation.cpp
    src/validation/northbound_validation.cpp
    src/agc_avc_realtime.cpp
    src/agc_avc_ring_adapter.cpp
    src/agc_rt_bootstrap.cpp
    src/agc_avc_controller.cpp
    src/agc_avc_command_mailbox.cpp
    src/agc_avc_service.cpp
    src/am5se_iec103_client.cpp
    src/iec103_soe.cpp
    src/soe_store.cpp
    src/alarm_service.cpp
    src/can_driver_service.cpp
    src/can_driver_writeback.cpp
    src/can_frame_state.cpp
    src/can_signal_codec.cpp
    src/collector.cpp
    src/common/collector_base.cpp
    src/command_executor.cpp
    src/cluster_write_authorization.cpp
    src/compute_engine_service.cpp
    src/point_mapping.cpp
    src/point_mapping_stage.cpp
    src/config_loader.cpp
    src/control_dedup_store.cpp
    src/dio_command_executor.cpp
    src/dio_collector.cpp
    src/dlt645_client.cpp
    src/dlt645_command_executor.cpp
    src/dlt645_collector.cpp
    src/dlt645_codec.cpp
    src/dlt645_mock_serial_port.cpp
    src/dlt645_time_sync.cpp
    src/dlt645_standard_points_loader.cpp
    src/event_engine_service.cpp
    src/event_commit_status.cpp
    src/event_store_stats.cpp
    src/ems_cluster.cpp
    src/ems_control_mode.cpp
    src/ems_cluster_dispatch.cpp
    src/ems_cluster_network.cpp
    src/ems_cluster_points.cpp
    src/ems_cluster_transport.cpp
    src/common/gateway_daemon.cpp
    src/common/gateway_daemon_modbus.cpp
    src/edge_ebdt_model.cpp
    src/edge_policy_site_limits.cpp src/edge_policy_site_safety.cpp src/edge_policy_v2.cpp
    src/edge_policy_sensitivity.cpp src/edge_policy_telemetry.cpp src/edge_policy_candidate.cpp
    src/edge_policy_shield.cpp
    src/edge_policy_model_store.cpp
    src/flexible_phase_balance.cpp
    src/graph_ems_engine.cpp
    src/grid_friendly_dispatch.cpp
    src/iec_client.cpp
    src/iec_codec.cpp
    src/iec103_codec.cpp
    src/iec_ft12_link.cpp
    src/iec_ft12_client.cpp
    src/iec103_recording_command.cpp
    src/iec103_recording_transfer_service.cpp
    src/iec_command_executor.cpp
    src/iec_collector.cpp
    src/legacy_telemetry_payload.cpp
    src/legacy_ems_engine.cpp
    src/legacy_ems_point_catalog.cpp
    src/memory_point_store.cpp
    src/mock_serial_port.cpp
    src/ota_service.cpp
    src/ota_query_crypto.cpp
    src/builtin_mqtt_driver_publisher.cpp
    src/mqtt_event_outbox.cpp
    src/mqtt_event_stats.cpp
    src/mqtt_control_result_store.cpp
    src/mqtt_driver_service.cpp
    src/mqtt_forwarder_service.cpp
    src/mqtt_realtime_ring_buffer.cpp
    src/modbus_northbound_server.cpp
    src/modbus_rtu_client.cpp
    src/modbus_tcp_client.cpp
    src/modbus_codec.cpp
    src/posix_serial_port.cpp
    src/point_store_router.cpp
    src/process_file_lock.cpp
    src/power_control_ownership.cpp
    src/priority_control_lease.cpp
    src/read_task_planner.cpp
    src/scada_project_loader.cpp
    src/scada_runtime_map.cpp
    src/scada_control_lease.cpp
    src/scada_upper_computer_safety.cpp
    src/sqlite_sample_writer.cpp
    src/sqlite_alarm_writer.cpp
    src/storage_budget.cpp
    src/system_monitor_runtime_discovery.cpp
    src/system_monitor_points.cpp
    src/sysfs_gpio_port.cpp
    src/system_monitor_service.cpp
    src/diagnostic_process.cpp
    src/timing_policy.cpp
    src/writeback_service.cpp
)

target_include_directories(edge_gateway PUBLIC include)

# 全志 GCC 6 无法编译依赖 C++17 标准库的场站进程。只选取计算服务实际使用的源文件，保留角色准入检查。
set(COMPUTE_LIBRARY edge_gateway)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 7)
    # 单独验证热发布入口，不引入场站历史库的标准库依赖。
    add_library(edge_site_maintenance OBJECT EXCLUDE_FROM_ALL
        src/ota_service.cpp src/maintenance_v2/v2_ota.cpp
        src/maintenance_v2/v2_ota_api.cpp src/maintenance_v2/v2_handlers.cpp)
    target_include_directories(edge_site_maintenance PRIVATE include)
    target_compile_options(edge_site_maintenance PRIVATE -Os)
    add_library(edge_compute STATIC
        src/agc_avc_command_mailbox.cpp
        src/can_signal_codec.cpp
        src/validation/can_validation.cpp
        src/cluster_write_authorization.cpp
        src/compute_engine_service.cpp
        src/config_loader.cpp
        src/control_dedup_store.cpp
        src/validation/device_config_validation.cpp
        src/validation/dio_validation.cpp
        src/dlt645_codec.cpp
        src/validation/dlt645_validation.cpp
        src/ems_cluster_points.cpp
        src/flexible_phase_balance.cpp
        src/graph_ems_engine.cpp
        src/iec_codec.cpp
        src/validation/iec_validation.cpp
        src/memory_point_store.cpp
        src/modbus_codec.cpp
        src/modbus_northbound_server.cpp
        src/validation/modbus_validation.cpp
        src/validation/northbound_validation.cpp
        src/point_mapping.cpp
        src/point_mapping_stage.cpp
        src/point_store_router.cpp
        src/power_control_ownership.cpp
        src/priority_control_lease.cpp
        src/read_task_planner.cpp
        src/station_role_policy.cpp
        src/timing_policy.cpp
        src/maintenance_v2/v2_crypto.cpp
        src/maintenance_v2/v2_files.cpp
        src/maintenance_v2/v2_json.cpp
        src/maintenance_v2/v2_process.cpp
        src/writeback_service.cpp
        src/edge_policy_model_store.cpp src/edge_ebdt_model.cpp src/edge_policy_site_limits.cpp src/edge_policy_site_safety.cpp src/edge_policy_v2.cpp
        src/edge_policy_sensitivity.cpp src/edge_policy_telemetry.cpp src/edge_policy_candidate.cpp
        src/edge_policy_shield.cpp)
    target_include_directories(edge_compute PUBLIC include)
    target_compile_options(edge_compute PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(edge_compute INTERFACE -Wl,--gc-sections)
    target_link_libraries(edge_compute PUBLIC dl pthread rt stdc++fs)
    set(COMPUTE_LIBRARY edge_compute)
endif()
if(NOT MSVC)
    set_source_files_properties(src/edge_policy_model_store.cpp src/edge_ebdt_model.cpp
        src/edge_policy_site_limits.cpp src/edge_policy_site_safety.cpp src/edge_policy_v2.cpp
        src/edge_policy_shield.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:-Os>")
    # 保持与 Python 相同的逐步舍入，避免 ARM 融合乘加改变同分时的分相顺序。
    set_property(SOURCE src/edge_policy_site_safety.cpp src/edge_policy_v2.cpp src/edge_ebdt_model.cpp APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
    set_property(SOURCE src/edge_policy_sensitivity.cpp src/edge_policy_telemetry.cpp src/edge_policy_candidate.cpp APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
endif()
add_executable(PolicyParityCheck tools/policy_parity_check.cpp)
target_link_libraries(PolicyParityCheck PRIVATE ${COMPUTE_LIBRARY})
if(BUILD_TESTING AND UNIX)
    add_executable(edge_policy_site_test tools/edge_policy_site_test.cpp)
    target_link_libraries(edge_policy_site_test PRIVATE ${COMPUTE_LIBRARY})
    target_link_options(edge_policy_site_test PRIVATE -Wl,--wrap=malloc)
    set(SITE_EXAMPLE "${CMAKE_SOURCE_DIR}/tools/policy_training/site_trueExport.json")
    add_executable(edge_policy_v2_test tools/edge_policy_v2_test.cpp)
    target_link_libraries(edge_policy_v2_test PRIVATE ${COMPUTE_LIBRARY})
    target_link_options(edge_policy_v2_test PRIVATE -Wl,--wrap=malloc)
    add_test(NAME edge_policy_v2 COMMAND edge_policy_v2_test "${SITE_EXAMPLE}")
    add_test(NAME edge_policy_v2_reload COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/policy_training/dual_reload.py"
        $<TARGET_FILE:edge_policy_site_test> "${SITE_EXAMPLE}")
    add_executable(edge_policy_sensitivity_test tools/edge_policy_sensitivity_test.cpp)
    target_link_libraries(edge_policy_sensitivity_test PRIVATE ${COMPUTE_LIBRARY})
    target_compile_options(edge_policy_sensitivity_test PRIVATE -ffp-contract=off)
    target_link_options(edge_policy_sensitivity_test PRIVATE -Wl,--wrap=malloc)
    add_test(NAME edge_policy_sensitivity COMMAND edge_policy_sensitivity_test "${SITE_EXAMPLE}")
    add_test(NAME edge_policy_sensitivity_parity COMMAND python3 -B
        "${CMAKE_SOURCE_DIR}/tools/policy_training/test_policy_sensitivity.py"
        $<TARGET_FILE:edge_policy_sensitivity_test>)
    add_test(NAME edge_policy_site COMMAND edge_policy_site_test "${SITE_EXAMPLE}")
    add_test(NAME edge_policy_site_reload COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/site_parity_test.py"
        $<TARGET_FILE:edge_policy_site_test> "${SITE_EXAMPLE}" reload)
    add_test(NAME edge_policy_headroom_parity COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/site_parity_test.py"
        $<TARGET_FILE:edge_policy_site_test> "${CMAKE_SOURCE_DIR}/tools/policy_training/site_night_headroom.json" 10000)
    add_test(NAME edge_policy_site_parity COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/site_parity_test.py"
        $<TARGET_FILE:edge_policy_site_test> "${SITE_EXAMPLE}" 100000)
    foreach(test IN ITEMS edge_policy_candidate edge_policy_telemetry)
        add_executable(${test}_test tools/${test}_test.cpp)
        target_link_libraries(${test}_test PRIVATE ${COMPUTE_LIBRARY})
        target_compile_options(${test}_test PRIVATE -ffp-contract=off)
        target_link_options(${test}_test PRIVATE -Wl,--wrap=malloc)
    endforeach()
    target_link_options(edge_policy_telemetry_test PRIVATE -Wl,--wrap=fstatvfs)
    add_test(NAME edge_policy_telemetry_test COMMAND edge_policy_telemetry_test)
    add_test(NAME edge_policy_candidate_test COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/policy_training/dual_reload.py"
        $<TARGET_FILE:edge_policy_candidate_test> "${SITE_EXAMPLE}")
    add_executable(edge_policy_hot_reload_test tools/edge_policy_hot_reload_test.cpp)
    target_link_libraries(edge_policy_hot_reload_test PRIVATE ${COMPUTE_LIBRARY})
    add_test(NAME edge_policy_hot_reload COMMAND edge_policy_hot_reload_test)
    add_test(NAME policy_parity COMMAND python3 -B "${CMAKE_SOURCE_DIR}/tools/policy_parity_test.py"
        $<TARGET_FILE:edge_policy_hot_reload_test> $<TARGET_FILE:PolicyParityCheck>)
    add_test(NAME policy_limits_ota COMMAND ${CMAKE_COMMAND} -E env
        "POLICY_TEST_COMPUTE=$<TARGET_FILE:ComputeEngine>"
        "POLICY_TEST_STORE=$<TARGET_FILE:edge_policy_site_test>"
        python3 -B "${CMAKE_SOURCE_DIR}/tools/policy_limits_ota_test.py")
    add_test(NAME policy_model_ota COMMAND ${CMAKE_COMMAND} -E env
        "POLICY_TEST_COMPUTE=$<TARGET_FILE:ComputeEngine>"
        python3 -B "${CMAKE_SOURCE_DIR}/tools/production_role_policy_test.py" PolicyModelOtaTest)
endif()
if(BUILD_TESTING)
    foreach(test IN ITEMS edge_policy_sign_guard edge_ebdt_model edge_policy_shield)
        add_executable(${test}_test tools/${test}_test.cpp)
        target_link_libraries(${test}_test PRIVATE ${COMPUTE_LIBRARY})
        add_test(NAME ${test} COMMAND ${test}_test)
    endforeach()
endif()
if(BUILD_TESTING AND UNIX)
    add_executable(system_monitor_realtime_test tools/system_monitor_realtime_test.cpp system_monitor_direct_maintenance.cpp)
    target_link_libraries(system_monitor_realtime_test PRIVATE edge_gateway pthread ${CMAKE_DL_LIBS})
    add_test(NAME system_monitor_realtime COMMAND system_monitor_realtime_test)
    set_tests_properties(system_monitor_realtime PROPERTIES TIMEOUT 30)
    add_executable(channel_trace_api_test tools/channel_trace_api_test.cpp system_monitor_direct_maintenance.cpp)
    target_link_libraries(channel_trace_api_test PRIVATE edge_gateway pthread ${CMAKE_DL_LIBS})
    add_test(NAME channel_trace_api COMMAND channel_trace_api_test)
    set_tests_properties(channel_trace_api PROPERTIES TIMEOUT 30)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 8)
    target_link_libraries(edge_gateway PUBLIC stdc++fs)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(edge_gateway PRIVATE src/station_ha_ipc.cpp src/station_mpst_bridge.cpp src/station_ccu_mpst_adapter.cpp)
    set_source_files_properties(src/station_ha_ipc.cpp src/station_mpst_bridge.cpp
        src/station_ccu_mpst_adapter.cpp src/station_ccu_host.cpp src/station_ccu_client_bridge.cpp
        src/station_ccu_ipc.cpp src/station_ccu_intent_ports.cpp src/station_coord_dispatch_ingress.cpp
        src/station_telemetry_sender.cpp src/station_history_collector.cpp
        src/station_telemetry_device.cpp src/station_telemetry_wire.cpp
        agc_avc_main.cpp src/agc_rt_bootstrap.cpp src/station_role_policy.cpp
        src/agc_avc_realtime.cpp src/agc_avc_ring_adapter.cpp
        PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror")
    function(station_daemon target source)
        add_executable(${target} ${source})
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        target_link_libraries(${target} PRIVATE edge_gateway ${CMAKE_DL_LIBS} pthread rt)
    endfunction()
    station_daemon(StationMpstBridge station_mpst_bridge_main.cpp)
    station_daemon(StationHaWitness station_ha_witness_main.cpp)
    station_daemon(StationCoordDaemon station_coord_daemon_main.cpp)
    station_daemon(StationUpsGuard station_ups_guard_main.cpp)
    station_daemon(StationTelemetryDaemon station_telemetry_daemon_main.cpp)
    station_daemon(StationHistoryDaemon station_history_daemon_main.cpp)
    add_executable(StationCcuGate station_ccu_gate_main.cpp)
    target_link_libraries(StationCcuGate PRIVATE edge_gateway)
    if(BUILD_TESTING)
        station_daemon(station_multiprocess_e2e_test tools/station_multiprocess_e2e_test.cpp)
        add_dependencies(station_multiprocess_e2e_test StationCcuGate StationMpstBridge StationHaWitness
            StationCoordDaemon StationUpsGuard StationTelemetryDaemon StationHistoryDaemon)
        add_test(NAME station_multiprocess_e2e COMMAND station_multiprocess_e2e_test $<TARGET_FILE_DIR:StationCcuGate>)
        set_tests_properties(station_multiprocess_e2e PROPERTIES TIMEOUT 100)
        # Exercise the real --validate entry with a test-only, in-process source of witnessed bytes.
        # No installed witness, live SAS1 reader, or deployed configuration is used by this fixture.
        add_library(station_p62_entry OBJECT agc_avc_main.cpp)
        target_link_libraries(station_p62_entry PRIVATE edge_gateway)
        target_compile_definitions(station_p62_entry PRIVATE main=stationP62Entry
            enforceProcessRoleAdmission=stationP62FixtureAdmission)
        station_daemon(station_p62_control_loop_test tools/station_p62_control_loop_test.cpp)
        target_sources(station_p62_control_loop_test PRIVATE $<TARGET_OBJECTS:station_p62_entry>)
        add_test(NAME station_p62_control_loop COMMAND station_p62_control_loop_test)
        set_tests_properties(station_p62_control_loop PROPERTIES TIMEOUT 45)
        station_daemon(station_p61_prod_wiring_test tools/station_p61_prod_wiring_test.cpp)
        add_dependencies(station_p61_prod_wiring_test StationHistoryDaemon StationTelemetryDaemon StationCcuGate
            Iec104Server AgcAvcController)
        target_link_options(station_p61_prod_wiring_test PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc)
        add_test(NAME station_p61_prod_wiring COMMAND station_p61_prod_wiring_test)
        set_tests_properties(station_p61_prod_wiring PROPERTIES TIMEOUT 90)
        station_daemon(station_p52_ipc_wiring_test tools/station_p52_ipc_wiring_test.cpp)
        add_dependencies(station_p52_ipc_wiring_test StationTelemetryDaemon StationCcuGate Iec104Server AgcAvcController)
        add_test(NAME station_p52_ipc_wiring COMMAND station_p52_ipc_wiring_test)
        set_tests_properties(station_p52_ipc_wiring PROPERTIES TIMEOUT 90)
        station_daemon(station_ccu_mpst_adapter_test tools/station_ccu_mpst_adapter_test.cpp)
        add_dependencies(station_ccu_mpst_adapter_test StationCcuGate)
        add_test(NAME station_ccu_mpst_adapter COMMAND station_ccu_mpst_adapter_test $<TARGET_FILE:StationCcuGate>)
        set_tests_properties(station_ccu_mpst_adapter PROPERTIES TIMEOUT 90)
        add_executable(station_ccu_ipc_test tools/station_ccu_ipc_test.cpp)
        target_link_libraries(station_ccu_ipc_test PRIVATE edge_gateway)
        add_dependencies(station_ccu_ipc_test StationCcuGate)
        add_test(NAME station_ccu_ipc COMMAND station_ccu_ipc_test $<TARGET_FILE:StationCcuGate>)
        set_tests_properties(station_ccu_ipc PROPERTIES TIMEOUT 60)
    endif()
    # Offline engineering/test code is never part of edge_gateway or the default installation.
    add_library(station_mms_core STATIC EXCLUDE_FROM_ALL src/station_mms_model.cpp src/station_mms_server.cpp)
    target_include_directories(station_mms_core PUBLIC include)
    if(GATEWAY_ENABLE_IEC61850_SERVER)
        add_executable(MmsServer mms_server_main.cpp)
        target_include_directories(MmsServer PRIVATE "${GATEWAY_IEC61850_INCLUDE_DIR}")
        target_link_libraries(MmsServer PRIVATE station_mms_core edge_gateway "${GATEWAY_IEC61850_LIBRARY}")
        if(GATEWAY_IEC61850_SITE_ADAPTER)
            if(NOT IS_ABSOLUTE "${GATEWAY_IEC61850_SITE_ADAPTER}" OR NOT EXISTS "${GATEWAY_IEC61850_SITE_ADAPTER}")
                message(FATAL_ERROR "Expected a local approved MMS site adapter source")
            endif()
            target_sources(MmsServer PRIVATE "${GATEWAY_IEC61850_SITE_ADAPTER}")
            target_compile_definitions(MmsServer PRIVATE GATEWAY_MMS_SITE_ADAPTER=1)
        endif()
    endif()
    if(BUILD_TESTING)
        add_executable(station_mms_server_test tools/station_mms_server_test.cpp
            src/station_atomic_sample_ring.cpp src/station_time_sync.cpp
            src/station_ccu_ledger.cpp src/station_ccu_egress_gate.cpp)
        target_link_libraries(station_mms_server_test PRIVATE station_mms_core ${CMAKE_DL_LIBS} pthread rt)
        foreach(scenario model invalid digest quality report control)
            add_test(NAME station_p23_${scenario} COMMAND station_mms_server_test ${scenario})
            set_tests_properties(station_p23_${scenario} PROPERTIES TIMEOUT 45)
        endforeach()
        if(NOT GATEWAY_ENABLE_IEC61850_SERVER)
            add_test(NAME station_p23_off COMMAND ${CMAKE_COMMAND}
                -DBINARY=$<TARGET_FILE:station_mms_server_test> -DREADELF=${CMAKE_READELF}
                -DSERVER=$<TARGET_EXISTS:MmsServer> -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/station_mms_off_test.cmake)
        endif()
    endif()
    add_library(station_history OBJECT
        src/station_history_collector.cpp src/station_history_sink.cpp src/station_history_policy.cpp)
    target_include_directories(station_history PUBLIC include)
    target_sources(edge_gateway PRIVATE $<TARGET_OBJECTS:station_history>)
    if(BUILD_TESTING)
        add_executable(station_history_sink_test tools/station_history_sink_test.cpp
            src/storage_budget.cpp src/sqlite_sample_writer.cpp src/station_telemetry_wire.cpp)
        target_link_libraries(station_history_sink_test PRIVATE station_history ${CMAKE_DL_LIBS} pthread)
        foreach(scenario sink batch outage disk sql capacity archive migration legacy
                         quota defaultquota inlineupgrade emptyreason exception persistent)
            add_test(NAME station_p22_${scenario} COMMAND station_history_sink_test ${scenario})
            set_tests_properties(station_p22_${scenario} PROPERTIES TIMEOUT 45)
        endforeach()
    endif()
    add_library(station_telemetry OBJECT
        src/station_telemetry_wire.cpp src/station_telemetry_sender.cpp
        src/station_telemetry_receiver.cpp src/station_telemetry_device.cpp)
    target_include_directories(station_telemetry PUBLIC include)
    target_sources(edge_gateway PRIVATE $<TARGET_OBJECTS:station_telemetry>)
    if(BUILD_TESTING)
        add_executable(station_telemetry_transport_test tools/station_telemetry_transport_test.cpp)
        target_link_libraries(station_telemetry_transport_test PRIVATE station_telemetry ${CMAKE_DL_LIBS})
        foreach(scenario wire udp ferry replay receiver crash keys conflict inbox late split full close_slots stale_slots)
            add_test(NAME station_p21_${scenario} COMMAND station_telemetry_transport_test ${scenario})
            set_tests_properties(station_p21_${scenario} PROPERTIES TIMEOUT 45)
        endforeach()
    endif()
    add_library(station_scada_ha OBJECT src/station_scada_ha.cpp src/station_scada_package.cpp)
    target_include_directories(station_scada_ha PUBLIC include)
    target_sources(edge_gateway PRIVATE $<TARGET_OBJECTS:station_scada_ha>)
    if(BUILD_TESTING)
        add_executable(station_scada_ha_test tools/station_scada_ha_test.cpp
            src/maintenance_v2/v2_crypto.cpp src/maintenance_v2/v2_json.cpp
            src/station_atomic_sample_ring.cpp src/station_time_sync.cpp)
        target_link_libraries(station_scada_ha_test PRIVATE station_scada_ha station_telemetry ${CMAKE_DL_LIBS} pthread rt)
        foreach(scenario power partition lag package boundary restore)
            add_test(NAME station_p32_${scenario} COMMAND station_scada_ha_test ${scenario})
            set_tests_properties(station_p32_${scenario} PROPERTIES TIMEOUT 45)
        endforeach()
    endif()
    add_library(event_store_runtime src/event_store_runtime.cpp)
    target_link_libraries(event_store_runtime PUBLIC edge_gateway pthread)
    add_library(event_store_client src/event_store_client.cpp)
    target_link_libraries(event_store_client PUBLIC event_store_runtime)
    add_library(event_store_producer src/event_store_producer.cpp src/event_store_management.cpp)
    target_link_libraries(event_store_producer PUBLIC event_store_client)
    add_library(event_store_sender src/event_store_sender.cpp src/event_store_replay_factory.cpp)
    target_link_libraries(event_store_sender PUBLIC event_store_client)
    add_library(event_stats_reader src/event_stats_reader.cpp src/mqtt_event_stats_factory.cpp)
    target_link_libraries(event_stats_reader PUBLIC event_store_runtime)
    add_executable(EventStore EXCLUDE_FROM_ALL event_store_main.cpp)
    target_link_libraries(EventStore PRIVATE event_store_runtime)
    if(BUILD_TESTING)
        add_executable(event_store_test tools/event_store_test.cpp)
        target_link_libraries(event_store_test PRIVATE event_store_runtime dl)
        add_dependencies(event_store_test sqlite_outbox_failure_fixture)
        add_test(NAME event_store COMMAND event_store_test $<TARGET_FILE:sqlite_outbox_failure_fixture>)
        set_tests_properties(event_store PROPERTIES TIMEOUT 60)
        add_executable(event_store_delivery_test tools/event_store_delivery_test.cpp)
        target_link_libraries(event_store_delivery_test PRIVATE edge_gateway dl)
        add_dependencies(event_store_delivery_test sqlite_outbox_failure_fixture)
        add_test(NAME event_store_delivery COMMAND event_store_delivery_test $<TARGET_FILE:sqlite_outbox_failure_fixture>)
        set_tests_properties(event_store_delivery PROPERTIES TIMEOUT 60)
        add_executable(event_store_client_test tools/event_store_client_test.cpp)
        target_link_libraries(event_store_client_test PRIVATE event_store_client dl)
        add_test(NAME event_store_client COMMAND event_store_client_test)
        set_tests_properties(event_store_client PROPERTIES TIMEOUT 90)
        # Driven by the Python migration suite with isolated database fixtures.
        add_executable(event_store_migrate_ipc_test tools/event_store_migrate_ipc_test.cpp)
        target_link_libraries(event_store_migrate_ipc_test PRIVATE event_store_client dl)
        add_executable(event_store_producer_test tools/event_store_producer_test.cpp)
        target_link_libraries(event_store_producer_test PRIVATE event_store_producer)
        add_test(NAME event_store_producer COMMAND event_store_producer_test)
        set_tests_properties(event_store_producer PROPERTIES TIMEOUT 60)
        add_executable(event_engine_ipc_test tools/event_engine_ipc_test.cpp)
        target_link_libraries(event_engine_ipc_test PRIVATE event_store_producer)
        add_test(NAME event_engine_ipc COMMAND event_engine_ipc_test)
        set_tests_properties(event_engine_ipc PROPERTIES TIMEOUT 60)
        add_executable(event_store_sender_test tools/event_store_sender_test.cpp)
        target_link_libraries(event_store_sender_test PRIVATE event_store_sender dl)
        add_test(NAME event_store_sender COMMAND event_store_sender_test)
        set_tests_properties(event_store_sender PROPERTIES TIMEOUT 90)
        add_executable(event_store_transport_test tools/event_store_transport_test.cpp)
        target_link_libraries(event_store_transport_test PRIVATE event_store_sender event_store_producer)
        add_test(NAME event_store_transport COMMAND event_store_transport_test)
        set_tests_properties(event_store_transport PROPERTIES TIMEOUT 60)
        add_executable(event_store_management_test tools/event_store_management_test.cpp)
        target_link_libraries(event_store_management_test PRIVATE event_store_producer dl)
        add_test(NAME event_store_management COMMAND event_store_management_test)
        set_tests_properties(event_store_management PROPERTIES TIMEOUT 90)
        add_executable(event_history_projection_test tools/event_history_projection_test.cpp)
        target_link_libraries(event_history_projection_test PRIVATE edge_gateway dl)
        add_test(NAME event_history_projection COMMAND event_history_projection_test)
        set_tests_properties(event_history_projection PROPERTIES TIMEOUT 60)
        add_executable(event_store_history_runtime_test tools/event_store_history_runtime_test.cpp)
        target_link_libraries(event_store_history_runtime_test PRIVATE event_store_runtime dl)
        add_test(NAME event_store_history_runtime COMMAND event_store_history_runtime_test)
        set_tests_properties(event_store_history_runtime PROPERTIES TIMEOUT 60)
        add_executable(event_store_cpu_test tools/event_store_cpu_test.cpp)
        target_link_libraries(event_store_cpu_test PRIVATE event_store_runtime dl)
        target_link_options(event_store_cpu_test PRIVATE -Wl,--wrap=realpath)
        add_test(NAME event_store_cpu COMMAND event_store_cpu_test --check)
        set_tests_properties(event_store_cpu PROPERTIES TIMEOUT 60)
        add_executable(event_store_index_init_test tools/event_store_index_init_test.cpp)
        target_link_libraries(event_store_index_init_test PRIVATE event_store_runtime dl)
        add_test(NAME event_store_index_init COMMAND event_store_index_init_test)
        set_tests_properties(event_store_index_init PROPERTIES TIMEOUT 60)
        add_executable(event_store_pipeline_baseline_test tools/event_store_pipeline_baseline_test.cpp)
        target_link_libraries(event_store_pipeline_baseline_test PRIVATE edge_gateway)
        add_test(NAME event_store_pipeline_baseline COMMAND event_store_pipeline_baseline_test)
        set_tests_properties(event_store_pipeline_baseline PROPERTIES TIMEOUT 60)
        add_executable(event_store_capacity_test tools/event_store_capacity_test.cpp)
        target_link_libraries(event_store_capacity_test PRIVATE event_store_runtime dl)
        add_test(NAME event_store_capacity COMMAND event_store_capacity_test)
        set_tests_properties(event_store_capacity PROPERTIES TIMEOUT 60)
        add_executable(event_store_stats_test tools/event_store_stats_test.cpp)
        target_link_libraries(event_store_stats_test PRIVATE event_store_runtime)
        add_test(NAME event_store_stats COMMAND event_store_stats_test)
        set_tests_properties(event_store_stats PROPERTIES TIMEOUT 60)
        add_executable(event_stats_reader_test tools/event_stats_reader_test.cpp)
        target_link_libraries(event_stats_reader_test PRIVATE event_stats_reader)
        add_test(NAME event_stats_reader COMMAND event_stats_reader_test)
        set_tests_properties(event_stats_reader PROPERTIES TIMEOUT 90)
        add_executable(mqtt_event_stats_test tools/mqtt_event_stats_test.cpp)
        target_link_libraries(mqtt_event_stats_test PRIVATE event_stats_reader)
        add_test(NAME mqtt_event_stats COMMAND mqtt_event_stats_test)
        set_tests_properties(mqtt_event_stats PROPERTIES TIMEOUT 60)
    endif()
endif()
target_compile_options(edge_gateway PRIVATE -fdiagnostics-color=never)
if(GATEWAY_ENABLE_SIZE_OPTIMIZATIONS AND NOT MSVC)
    target_compile_options(edge_gateway PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(edge_gateway INTERFACE -Wl,--gc-sections)
endif()
if(WIN32)
    target_link_libraries(edge_gateway PUBLIC ws2_32)
else()
    target_link_libraries(edge_gateway PUBLIC dl pthread rt)
endif()

add_executable(ModbusRtu main.cpp)
target_link_libraries(ModbusRtu PRIVATE edge_gateway)
target_compile_options(ModbusRtu PRIVATE -fdiagnostics-color=never)

add_executable(Dlt645Driver dlt645_main.cpp)
target_link_libraries(Dlt645Driver PRIVATE edge_gateway)
target_compile_options(Dlt645Driver PRIVATE -fdiagnostics-color=never)

add_executable(DioDriver dio_driver_main.cpp)
target_link_libraries(DioDriver PRIVATE edge_gateway)
target_compile_options(DioDriver PRIVATE -fdiagnostics-color=never)

add_executable(CanDriver can_driver_main.cpp)
target_link_libraries(CanDriver PRIVATE edge_gateway)
target_compile_options(CanDriver PRIVATE -fdiagnostics-color=never)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(Iec104Server iec104_server_main.cpp)
    target_link_libraries(Iec104Server PRIVATE edge_gateway)
    set_source_files_properties(iec104_server_main.cpp src/station_iec104_mapping.cpp src/station_iec104_server.cpp
        src/station_iec104_wire.cpp src/station_iec104_gate_port.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror")
    set_source_files_properties(src/station_dispatch_arbiter.cpp src/station_cluster_allocator.cpp
        src/station_coord_point_bus.cpp src/station_coord_gate_port.cpp src/station_agc_projection.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror")
    if(BUILD_TESTING)
        foreach(test station_iec104_mapping station_iec104_server)
            add_executable(${test}_test tools/${test}_test.cpp)
            target_link_libraries(${test}_test PRIVATE edge_gateway)
            target_compile_options(${test}_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
            add_test(NAME ${test} COMMAND ${test}_test)
            set_tests_properties(${test} PROPERTIES TIMEOUT 60)
        endforeach()
    endif()
endif()
add_executable(IecDriver iec_driver_main.cpp)
target_link_libraries(IecDriver PRIVATE edge_gateway)
target_compile_options(IecDriver PRIVATE -fdiagnostics-color=never)

add_executable(pointctl tools/pointctl.cpp)
target_link_libraries(pointctl PRIVATE edge_gateway)
target_compile_options(pointctl PRIVATE -fdiagnostics-color=never)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Explicit opt-in target for the isolated shadow acceptance, never a product install.
    add_executable(ems_shadow_live_helper EXCLUDE_FROM_ALL tools/ems_shadow_live_helper.cpp)
    target_link_libraries(ems_shadow_live_helper PRIVATE edge_gateway pthread rt)
    add_executable(display_private_point_fixture EXCLUDE_FROM_ALL tools/display_private_point_fixture.cpp)
    target_link_libraries(display_private_point_fixture PRIVATE edge_gateway pthread rt)
    add_executable(display_private_point_fixture_test EXCLUDE_FROM_ALL tools/display_private_point_fixture_test.cpp)
    target_link_libraries(display_private_point_fixture_test PRIVATE edge_gateway pthread rt)
    add_executable(memory_point_store_migrate
        tools/memory_point_store_migrate.cpp src/memory_point_store_migration.cpp)
    target_link_libraries(memory_point_store_migrate PRIVATE pthread rt)
    option(GATEWAY_BUILD_EMS_SHADOW_HELPER_TESTS "Build isolated shadow helper regression" OFF)
    if(BUILD_TESTING AND GATEWAY_BUILD_EMS_SHADOW_HELPER_TESTS)
        add_executable(ems_shadow_live_helper_test tools/ems_shadow_live_helper_test.cpp)
        target_link_libraries(ems_shadow_live_helper_test PRIVATE edge_gateway pthread rt)
        add_test(NAME ems_shadow_live_helper COMMAND ems_shadow_live_helper_test)
        set_tests_properties(ems_shadow_live_helper PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
    endif()
    if(BUILD_TESTING)
        add_executable(memory_point_store_migration_test
            tools/memory_point_store_migration_test.cpp
            src/memory_point_store_migration.cpp src/memory_point_store.cpp)
        target_include_directories(memory_point_store_migration_test PRIVATE include)
        target_link_libraries(memory_point_store_migration_test PRIVATE edge_gateway pthread rt)
        add_dependencies(memory_point_store_migration_test memory_point_store_migrate)
        add_test(NAME memory_point_store_migration COMMAND memory_point_store_migration_test)
        set_tests_properties(memory_point_store_migration PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        add_executable(memory_point_store_shm11_test tools/memory_point_store_shm11_test.cpp)
        target_link_libraries(memory_point_store_shm11_test PRIVATE edge_gateway)
        add_executable(memory_point_store_v11_migration_test
            tools/memory_point_store_v11_migration_test.cpp src/memory_point_store_migration.cpp)
        target_link_libraries(memory_point_store_v11_migration_test PRIVATE edge_gateway pthread rt)
        add_test(NAME memory_point_store_shm11 COMMAND memory_point_store_shm11_test)
        add_test(NAME memory_point_store_v11_migration COMMAND memory_point_store_v11_migration_test)
        set_tests_properties(memory_point_store_shm11 memory_point_store_v11_migration PROPERTIES TIMEOUT 60)
    endif()
endif()

add_executable(MqttDriver mqtt_driver_main.cpp)
target_link_libraries(MqttDriver PRIVATE edge_gateway)
target_compile_options(MqttDriver PRIVATE -fdiagnostics-color=never)

add_executable(MqttForwarder mqtt_forwarder_main.cpp)
target_link_libraries(MqttForwarder PRIVATE edge_gateway)
target_compile_options(MqttForwarder PRIVATE -fdiagnostics-color=never)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(MqttDriver PRIVATE event_stats_reader)
    target_link_libraries(MqttDriver PRIVATE event_store_producer event_store_sender)
    target_link_libraries(MqttForwarder PRIVATE event_stats_reader)
    target_link_libraries(MqttForwarder PRIVATE event_store_sender)
endif()

add_executable(EventEngine event_engine_main.cpp)
target_link_libraries(EventEngine PRIVATE edge_gateway)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(EventEngine PRIVATE event_store_producer event_stats_reader)
endif()
target_compile_options(EventEngine PRIVATE -fdiagnostics-color=never)

add_executable(ComputeEngine compute_engine_main.cpp)
target_link_libraries(ComputeEngine PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(ComputeEngine PRIVATE -fdiagnostics-color=never)

add_executable(agc_avc_rt_benchmark tools/agc_avc_rt_benchmark.cpp)
target_link_libraries(agc_avc_rt_benchmark PRIVATE edge_gateway)
add_executable(AgcAvcController agc_avc_main.cpp)
target_link_libraries(AgcAvcController PRIVATE edge_gateway)
target_compile_options(AgcAvcController PRIVATE -fdiagnostics-color=never)

add_executable(EmsClusterCoordinator ems_cluster_main.cpp)
target_link_libraries(EmsClusterCoordinator PRIVATE edge_gateway)
target_compile_options(EmsClusterCoordinator PRIVATE -fdiagnostics-color=never)

set(MAINTENANCE_V2_SOURCES
    src/maintenance_v2/v2_ticket.cpp
    src/maintenance_v2/v2_state.cpp
    src/maintenance_v2/v2_tx.cpp
    src/maintenance_v2/station_gate.cpp
    src/maintenance_v2/v2_handlers.cpp
    src/maintenance_v2/v2_station_health.cpp
    src/maintenance_v2/v2_config.cpp
    src/maintenance_v2/v2_stream.cpp
    src/maintenance_v2/v2_ota.cpp
    src/maintenance_v2/v2_ota_api.cpp
    src/maintenance_v2/v2_mapping.cpp
    src/maintenance_v2/v2_server.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(StationTimeWitness station_time_witness_main.cpp)
    target_link_libraries(StationTimeWitness PRIVATE edge_gateway)
endif()
add_executable(SystemMonitor system_monitor_main.cpp system_monitor_direct_maintenance.cpp ${MAINTENANCE_V2_SOURCES})
target_link_libraries(SystemMonitor PRIVATE edge_gateway)
target_compile_options(SystemMonitor PRIVATE -fdiagnostics-color=never)

add_executable(LocalDisplay local_display_main.cpp)
target_link_libraries(LocalDisplay PRIVATE edge_gateway)
target_compile_options(LocalDisplay PRIVATE -fdiagnostics-color=never)

add_executable(QtDisplayBridge qt_display_bridge_main.cpp)
target_link_libraries(QtDisplayBridge PRIVATE edge_gateway)
target_compile_options(QtDisplayBridge PRIVATE -fdiagnostics-color=never)

find_package(Qt6 COMPONENTS Widgets QUIET)
if(Qt6Widgets_FOUND)
    add_executable(LocalDisplayQtEms
        local_display_qt_ems_main.cpp
        local_display_qt_scada_scene.cpp
        local_display_qt_access_control.cpp
        local_display_qt_pcs_power_control.cpp
        local_display_qt_control_receipt.cpp
        local_display_qt_value_map.cpp
        local_display_qt_debug_banner.cpp
    )
    target_link_libraries(LocalDisplayQtEms PRIVATE edge_gateway Qt6::Widgets)
    target_compile_options(LocalDisplayQtEms PRIVATE -fdiagnostics-color=never)
    add_executable(local_display_qt_value_map_test tools/local_display_qt_value_map_test.cpp local_display_qt_value_map.cpp)
    target_include_directories(local_display_qt_value_map_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(local_display_qt_value_map_test PRIVATE Qt6::Core)
    target_compile_options(local_display_qt_value_map_test PRIVATE -fdiagnostics-color=never)
    add_executable(local_display_qt_access_test
        tools/local_display_qt_access_test.cpp
        local_display_qt_access_control.cpp
    )
    target_include_directories(local_display_qt_access_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(local_display_qt_access_test PRIVATE Qt6::Widgets)
    target_compile_options(local_display_qt_access_test PRIVATE -fdiagnostics-color=never)
else()
    find_package(Qt5 COMPONENTS Widgets QUIET)
    if(Qt5Widgets_FOUND)
        add_executable(LocalDisplayQtEms
            local_display_qt_ems_main.cpp
            local_display_qt_scada_scene.cpp
            local_display_qt_access_control.cpp
            local_display_qt_pcs_power_control.cpp
            local_display_qt_control_receipt.cpp
            local_display_qt_value_map.cpp
            local_display_qt_debug_banner.cpp
        )
        target_link_libraries(LocalDisplayQtEms PRIVATE edge_gateway Qt5::Widgets)
        target_compile_options(LocalDisplayQtEms PRIVATE -fdiagnostics-color=never)
        add_executable(local_display_qt_value_map_test tools/local_display_qt_value_map_test.cpp local_display_qt_value_map.cpp)
        target_include_directories(local_display_qt_value_map_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(local_display_qt_value_map_test PRIVATE Qt5::Core)
        target_compile_options(local_display_qt_value_map_test PRIVATE -fdiagnostics-color=never)
        add_executable(local_display_qt_access_test
            tools/local_display_qt_access_test.cpp
            local_display_qt_access_control.cpp
        )
        target_include_directories(local_display_qt_access_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(local_display_qt_access_test PRIVATE Qt5::Widgets)
        target_compile_options(local_display_qt_access_test PRIVATE -fdiagnostics-color=never)
    else()
        message(STATUS "Qt Widgets not found; LocalDisplayQtEms target disabled")
    endif()
endif()

if(BUILD_TESTING AND TARGET LocalDisplayQtEms)
    add_executable(local_display_qt_soe_test tools/local_display_qt_soe_test.cpp)
    target_include_directories(local_display_qt_soe_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(Qt6Widgets_FOUND)
        target_link_libraries(local_display_qt_soe_test PRIVATE edge_gateway Qt6::Widgets)
    else()
        target_link_libraries(local_display_qt_soe_test PRIVATE edge_gateway Qt5::Widgets)
    endif()
    add_test(NAME local_display_qt_soe COMMAND local_display_qt_soe_test)
    set_tests_properties(local_display_qt_soe PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)
    add_executable(local_display_qt_lanhu_test
        tools/local_display_qt_lanhu_test.cpp
        local_display_qt_scada_scene.cpp
        local_display_qt_access_control.cpp
        local_display_qt_pcs_power_control.cpp
        local_display_qt_control_receipt.cpp
        local_display_qt_value_map.cpp
    )
    target_include_directories(local_display_qt_lanhu_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(Qt6Widgets_FOUND)
        target_link_libraries(local_display_qt_lanhu_test PRIVATE edge_gateway Qt6::Widgets)
    else()
        target_link_libraries(local_display_qt_lanhu_test PRIVATE edge_gateway Qt5::Widgets)
    endif()
    add_test(NAME local_display_qt_lanhu COMMAND local_display_qt_lanhu_test)
    set_tests_properties(local_display_qt_lanhu PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
    # control-confirmation: receipt dialog wording, late receipts and the per-point lock
    add_executable(local_display_qt_control_receipt_test
        tools/local_display_qt_control_receipt_test.cpp
        local_display_qt_control_receipt.cpp
    )
    target_include_directories(local_display_qt_control_receipt_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(Qt6Widgets_FOUND)
        target_link_libraries(local_display_qt_control_receipt_test PRIVATE edge_gateway Qt6::Widgets)
    else()
        target_link_libraries(local_display_qt_control_receipt_test PRIVATE edge_gateway Qt5::Widgets)
    endif()
    add_test(NAME local_display_qt_control_receipt COMMAND local_display_qt_control_receipt_test)
    set_tests_properties(local_display_qt_control_receipt PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
    add_executable(local_display_qt_pcs_receipt_test
        tools/local_display_qt_pcs_receipt_test.cpp
        local_display_qt_pcs_power_control.cpp
        local_display_qt_control_receipt.cpp
    )
    target_include_directories(local_display_qt_pcs_receipt_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(Qt6Widgets_FOUND)
        target_link_libraries(local_display_qt_pcs_receipt_test PRIVATE edge_gateway Qt6::Widgets)
    else()
        target_link_libraries(local_display_qt_pcs_receipt_test PRIVATE edge_gateway Qt5::Widgets)
    endif()
    add_test(NAME local_display_qt_pcs_receipt COMMAND local_display_qt_pcs_receipt_test)
    set_tests_properties(local_display_qt_pcs_receipt PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
    add_executable(local_display_qt_debug_banner_test tools/local_display_qt_debug_banner_test.cpp local_display_qt_debug_banner.cpp)
    target_include_directories(local_display_qt_debug_banner_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(Qt6Widgets_FOUND)
        target_link_libraries(local_display_qt_debug_banner_test PRIVATE Qt6::Widgets)
    else()
        target_link_libraries(local_display_qt_debug_banner_test PRIVATE Qt5::Widgets)
    endif()
    add_test(NAME local_display_qt_debug_banner COMMAND local_display_qt_debug_banner_test)
    set_tests_properties(local_display_qt_debug_banner PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
endif()

add_executable(CameraService camera_service_main.cpp)
target_link_libraries(CameraService PRIVATE edge_gateway)
target_compile_options(CameraService PRIVATE -fdiagnostics-color=never)

add_executable(stress_runner tools/stress_runner.cpp)
target_link_libraries(stress_runner PRIVATE edge_gateway)
target_compile_options(stress_runner PRIVATE -fdiagnostics-color=never)

add_library(gateway_test_lab_support
    test-lab/src/can_simulator.cpp
    test-lab/src/iec104_simulator.cpp
    test-lab/src/modbus_simulator.cpp
    test-lab/src/serial_simulator.cpp
)
target_include_directories(gateway_test_lab_support PUBLIC test-lab/include include)
target_compile_options(gateway_test_lab_support PRIVATE -fdiagnostics-color=never)
if(WIN32)
    target_link_libraries(gateway_test_lab_support PUBLIC ws2_32)
else()
    target_link_libraries(gateway_test_lab_support PUBLIC pthread)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(gateway_test_lab_support PUBLIC stdc++fs)
endif()

add_executable(GatewayTestLabSim test-lab/src/main.cpp)
set_target_properties(GatewayTestLabSim PROPERTIES OUTPUT_NAME gateway-test-lab-sim)
target_link_libraries(GatewayTestLabSim PRIVATE gateway_test_lab_support)
target_compile_options(GatewayTestLabSim PRIVATE -fdiagnostics-color=never)

add_executable(gateway_test_lab_modbus_test test-lab/tests/modbus_simulator_test.cpp)
target_link_libraries(gateway_test_lab_modbus_test PRIVATE gateway_test_lab_support edge_gateway)
target_compile_options(gateway_test_lab_modbus_test PRIVATE -fdiagnostics-color=never)

add_executable(gateway_test_lab_serial_test test-lab/tests/serial_simulator_test.cpp)
target_link_libraries(gateway_test_lab_serial_test PRIVATE gateway_test_lab_support edge_gateway)
target_compile_options(gateway_test_lab_serial_test PRIVATE -fdiagnostics-color=never)

add_executable(gateway_test_lab_iec104_test test-lab/tests/iec104_simulator_test.cpp)
target_link_libraries(gateway_test_lab_iec104_test PRIVATE gateway_test_lab_support edge_gateway)
target_compile_options(gateway_test_lab_iec104_test PRIVATE -fdiagnostics-color=never)

add_executable(dio_smoke_test tools/dio_smoke_test.cpp)
target_link_libraries(dio_smoke_test PRIVATE edge_gateway)
target_compile_options(dio_smoke_test PRIVATE -fdiagnostics-color=never)

add_executable(can_signal_codec_test tools/can_signal_codec_test.cpp)
target_link_libraries(can_signal_codec_test PRIVATE edge_gateway)
target_compile_options(can_signal_codec_test PRIVATE -fdiagnostics-color=never)

add_executable(iec_codec_test tools/iec_codec_test.cpp)
target_link_libraries(iec_codec_test PRIVATE edge_gateway)
target_compile_options(iec_codec_test PRIVATE -fdiagnostics-color=never)

add_executable(am5se_iec103_codec_test tools/am5se_iec103_codec_test.cpp)
add_executable(am5se_soe_test tools/am5se_soe_test.cpp)
add_executable(am5se_soe_recording_test tools/am5se_soe_recording_test.cpp)
target_link_libraries(am5se_soe_recording_test PRIVATE edge_gateway)
add_test(NAME am5se_soe_recording COMMAND am5se_soe_recording_test)
target_link_libraries(am5se_soe_test PRIVATE edge_gateway)
add_test(NAME am5se_soe COMMAND am5se_soe_test)
target_link_libraries(am5se_iec103_codec_test PRIVATE edge_gateway)
target_compile_options(am5se_iec103_codec_test PRIVATE -fdiagnostics-color=never)

add_executable(am5se_iec103_client_integration_test tools/am5se_iec103_client_integration_test.cpp)
target_link_libraries(am5se_iec103_client_integration_test PRIVATE edge_gateway)
target_compile_options(am5se_iec103_client_integration_test PRIVATE -fdiagnostics-color=never)

add_executable(iec103_recording_command_test tools/iec103_recording_command_test.cpp)
target_link_libraries(iec103_recording_command_test PRIVATE edge_gateway)
target_compile_options(iec103_recording_command_test PRIVATE -fdiagnostics-color=never)

add_executable(iec103_recording_transfer_service_test tools/iec103_recording_transfer_service_test.cpp)
target_link_libraries(iec103_recording_transfer_service_test PRIVATE edge_gateway)
target_compile_options(iec103_recording_transfer_service_test PRIVATE -fdiagnostics-color=never)

add_executable(iec104_client_integration_test tools/iec104_client_integration_test.cpp)
target_link_libraries(iec104_client_integration_test PRIVATE edge_gateway)
target_compile_options(iec104_client_integration_test PRIVATE -fdiagnostics-color=never)

add_executable(iec_collector_incremental_test tools/iec_collector_incremental_test.cpp)
target_link_libraries(iec_collector_incremental_test PRIVATE edge_gateway)
target_compile_options(iec_collector_incremental_test PRIVATE -fdiagnostics-color=never)

add_executable(config_loader_test tools/config_loader_test.cpp)
target_link_libraries(config_loader_test PRIVATE edge_gateway)
target_compile_options(config_loader_test PRIVATE -fdiagnostics-color=never)

add_executable(json_value_number_test tools/json_value_number_test.cpp)
target_include_directories(json_value_number_test PRIVATE include)
if(BUILD_TESTING)
    add_test(NAME json_value_number COMMAND json_value_number_test)
endif()

add_executable(timing_policy_test tools/timing_policy_test.cpp)
target_link_libraries(timing_policy_test PRIVATE edge_gateway)
target_compile_options(timing_policy_test PRIVATE -fdiagnostics-color=never)

add_executable(config_corpus_load_test tools/config_corpus_load_test.cpp)
target_link_libraries(config_corpus_load_test PRIVATE edge_gateway)
add_executable(collector_clock_and_expiry_test tools/collector_clock_and_expiry_test.cpp)
target_link_libraries(collector_clock_and_expiry_test PRIVATE edge_gateway)

# driver-review: modbus
foreach(driver_review_modbus_test
        modbus_command_write_test modbus_rtu_link_test modbus_tcp_link_test
        modbus_config_validation_test gateway_daemon_modbus_test)
    add_executable(${driver_review_modbus_test} tools/${driver_review_modbus_test}.cpp)
    target_link_libraries(${driver_review_modbus_test} PRIVATE edge_gateway)
    target_compile_options(${driver_review_modbus_test} PRIVATE -fdiagnostics-color=never)
endforeach()
# driver-review: serial (kernel RS-485 direction control; POSIX only)
if(UNIX)
    add_executable(posix_serial_rs485_test tools/posix_serial_rs485_test.cpp)
    target_link_libraries(posix_serial_rs485_test PRIVATE edge_gateway)
    target_compile_options(posix_serial_rs485_test PRIVATE -fdiagnostics-color=never)
endif()
# driver-review: shm-upgrade (pending-write queue mixed-version check; see doc/部署运维/共享待写队列升级规程.md)
if(UNIX)
    add_executable(shm_pending_write_mix tools/shm_pending_write_mix.cpp)
    target_compile_definitions(shm_pending_write_mix PRIVATE PWMIX_STAMPED_QUEUE)
    target_include_directories(shm_pending_write_mix PRIVATE src)
    target_link_libraries(shm_pending_write_mix PRIVATE edge_gateway pthread rt)
    # Old-release builds of the same tool, e.g. -DEDGE_SHM_MIX_OLD_TOOLS="/tmp/pwmix-dabb8fd;/tmp/pwmix-29f5068".
    set(EDGE_SHM_MIX_OLD_TOOLS "" CACHE STRING "shm_pending_write_mix binaries built from earlier releases")
endif()
# driver-review: dlt645
foreach(dlt645_review_test dlt645_codec_test dlt645_link_test dlt645_collector_schedule_test dlt645_config_test
        dlt645_extensions_test)
    add_executable(${dlt645_review_test} tools/${dlt645_review_test}.cpp)
    target_link_libraries(${dlt645_review_test} PRIVATE edge_gateway)
    target_compile_options(${dlt645_review_test} PRIVATE -fdiagnostics-color=never)
endforeach()
# driver-review: iec
add_executable(iec_ft12_link_test tools/iec_ft12_link_test.cpp)
target_link_libraries(iec_ft12_link_test PRIVATE edge_gateway)
target_compile_options(iec_ft12_link_test PRIVATE -fdiagnostics-color=never)
add_executable(iec104_semantics_test tools/iec104_semantics_test.cpp)
target_link_libraries(iec104_semantics_test PRIVATE edge_gateway)
target_compile_options(iec104_semantics_test PRIVATE -fdiagnostics-color=never)
add_executable(iec_validation_test tools/iec_validation_test.cpp)
target_link_libraries(iec_validation_test PRIVATE edge_gateway)
target_compile_options(iec_validation_test PRIVATE -fdiagnostics-color=never)
# driver-review: can-dio
add_executable(can_signal_layout_test tools/can_signal_layout_test.cpp)
target_link_libraries(can_signal_layout_test PRIVATE edge_gateway)
add_executable(can_driver_runtime_test tools/can_driver_runtime_test.cpp)
target_link_libraries(can_driver_runtime_test PRIVATE edge_gateway)
target_include_directories(can_driver_runtime_test PRIVATE src)
add_executable(dio_driver_review_test tools/dio_driver_review_test.cpp)
target_link_libraries(dio_driver_review_test PRIVATE edge_gateway ${CMAKE_DL_LIBS})
if(BUILD_TESTING)
    add_test(NAME can_signal_layout COMMAND can_signal_layout_test ${CMAKE_SOURCE_DIR})
    add_test(NAME can_driver_runtime COMMAND can_driver_runtime_test)
    add_test(NAME dio_driver_review COMMAND dio_driver_review_test)
endif()
# driver-review: can-dio (round 5) — submitted / confirmed / mismatch / unknown / failed receipts of
# CAN and local DO writes agree across first reply, ledger, replay, late reply and restart.
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(can_dio_control_outcome_test tools/can_dio_control_outcome_test.cpp)
    target_link_libraries(can_dio_control_outcome_test PRIVATE edge_gateway ${CMAKE_DL_LIBS})
    add_test(NAME can_dio_control_outcome COMMAND can_dio_control_outcome_test)
endif()
# driver-review: nb-mqtt
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # ThreadSanitizer build of the northbound server alone (point store read stubbed in the test).
    add_executable(modbus_northbound_tsan_test tools/modbus_northbound_tsan_test.cpp src/modbus_northbound_server.cpp)
    target_include_directories(modbus_northbound_tsan_test PRIVATE include)
    target_compile_options(modbus_northbound_tsan_test PRIVATE -fsanitize=thread -O1 -g)
    target_link_options(modbus_northbound_tsan_test PRIVATE -fsanitize=thread)
    target_link_libraries(modbus_northbound_tsan_test PRIVATE pthread)
    add_test(NAME modbus_northbound_tsan COMMAND modbus_northbound_tsan_test)
endif()
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(mqtt_command_outcome_test tools/mqtt_command_outcome_test.cpp)
    target_link_libraries(mqtt_command_outcome_test PRIVATE edge_gateway)
    add_test(NAME mqtt_command_outcome COMMAND mqtt_command_outcome_test)
    # driver-review: nb-mqtt (round 3) — result classes consistent across first reply, ledger, replay,
    # late reply and a real process restart.
    add_executable(control_outcome_consistency_test tools/control_outcome_consistency_test.cpp)
    target_link_libraries(control_outcome_consistency_test PRIVATE edge_gateway)
    add_test(NAME control_outcome_consistency COMMAND control_outcome_consistency_test)
endif()
# driver-review: agc-mailbox (round 5) — mailbox authorization by ingress + server policy, never by payload source.
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(agc_avc_mailbox_authorization_test tools/agc_avc_mailbox_authorization_test.cpp)
    target_link_libraries(agc_avc_mailbox_authorization_test PRIVATE edge_gateway)
    add_test(NAME agc_avc_mailbox_authorization COMMAND agc_avc_mailbox_authorization_test)
endif()
# driver-review: tls (local TLS broker stub, run-time generated certificates; skips without openssl/python3)
if(BUILD_TESTING AND UNIX AND NOT CMAKE_CROSSCOMPILING)
    add_executable(mqtt_tls_transport_test tools/mqtt_tls_transport_test.cpp)
    target_link_libraries(mqtt_tls_transport_test PRIVATE edge_gateway)
    add_test(NAME mqtt_tls_transport COMMAND mqtt_tls_transport_test ${CMAKE_SOURCE_DIR})
    set_tests_properties(mqtt_tls_transport PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_test(NAME mqtt_transport_deploy_policy
        COMMAND sh "${CMAKE_SOURCE_DIR}/tools/mqtt_transport_deploy_policy_test.sh")
    set_tests_properties(mqtt_transport_deploy_policy PROPERTIES TIMEOUT 60)
endif()

add_executable(collector_partial_failure_test tools/collector_partial_failure_test.cpp)
target_link_libraries(collector_partial_failure_test PRIVATE edge_gateway)
target_compile_options(collector_partial_failure_test PRIVATE -fdiagnostics-color=never)

add_executable(gateway_daemon_realtime_priority_test tools/gateway_daemon_realtime_priority_test.cpp)
target_link_libraries(gateway_daemon_realtime_priority_test PRIVATE edge_gateway)
target_compile_options(gateway_daemon_realtime_priority_test PRIVATE -fdiagnostics-color=never)

add_executable(priority_control_lease_test tools/priority_control_lease_test.cpp)
target_link_libraries(priority_control_lease_test PRIVATE edge_gateway)
target_compile_options(priority_control_lease_test PRIVATE -fdiagnostics-color=never)

add_executable(agc_avc_controller_test tools/agc_avc_controller_test.cpp)
target_link_libraries(agc_avc_controller_test PRIVATE edge_gateway)
target_compile_options(agc_avc_controller_test PRIVATE -fdiagnostics-color=never)
add_executable(agc_avc_unknown_result_test tools/agc_avc_unknown_result_test.cpp)
target_link_libraries(agc_avc_unknown_result_test PRIVATE edge_gateway)
target_compile_options(agc_avc_unknown_result_test PRIVATE -fdiagnostics-color=never)

add_executable(modbus_rtu_client_resync_test tools/modbus_rtu_client_resync_test.cpp)
target_link_libraries(modbus_rtu_client_resync_test PRIVATE edge_gateway)
target_compile_options(modbus_rtu_client_resync_test PRIVATE -fdiagnostics-color=never)

add_executable(modbus_codec_test tools/modbus_codec_test.cpp)
target_link_libraries(modbus_codec_test PRIVATE edge_gateway)
target_compile_options(modbus_codec_test PRIVATE -fdiagnostics-color=never)

add_executable(hgm6110nc_control_test tools/hgm6110nc_control_test.cpp)
target_link_libraries(hgm6110nc_control_test PRIVATE edge_gateway)
target_compile_options(hgm6110nc_control_test PRIVATE -fdiagnostics-color=never)

add_executable(dlt645_client_interval_test tools/dlt645_client_interval_test.cpp)
target_link_libraries(dlt645_client_interval_test PRIVATE edge_gateway)
target_compile_options(dlt645_client_interval_test PRIVATE -fdiagnostics-color=never)

add_executable(dlt645_command_executor_test tools/dlt645_command_executor_test.cpp)
target_link_libraries(dlt645_command_executor_test PRIVATE edge_gateway)
target_compile_options(dlt645_command_executor_test PRIVATE -fdiagnostics-color=never)

add_executable(modbus_tcp_client_limit_test tools/modbus_tcp_client_limit_test.cpp)
target_link_libraries(modbus_tcp_client_limit_test PRIVATE edge_gateway)
target_compile_options(modbus_tcp_client_limit_test PRIVATE -fdiagnostics-color=never)

add_executable(modbus_northbound_server_test tools/modbus_northbound_server_test.cpp)
target_link_libraries(modbus_northbound_server_test PRIVATE edge_gateway)
target_compile_options(modbus_northbound_server_test PRIVATE -fdiagnostics-color=never)

add_executable(memory_point_store_lifecycle_test tools/memory_point_store_lifecycle_test.cpp)
target_link_libraries(memory_point_store_lifecycle_test PRIVATE edge_gateway)
target_compile_options(memory_point_store_lifecycle_test PRIVATE -fdiagnostics-color=never)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(posix_robust_mutex_probe tools/posix_robust_mutex_probe.cpp)
    target_link_libraries(posix_robust_mutex_probe PRIVATE pthread)
    target_compile_options(posix_robust_mutex_probe PRIVATE -fdiagnostics-color=never)
endif()

if(UNIX)
    add_executable(filesystem_compat_test tools/filesystem_compat_test.cpp)
    target_include_directories(filesystem_compat_test PRIVATE include)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 8)
        target_link_libraries(filesystem_compat_test PRIVATE stdc++fs)
    endif()
    add_test(NAME filesystem_compat COMMAND filesystem_compat_test)
    add_executable(control_dedup_store_test tools/control_dedup_store_test.cpp)
    target_link_libraries(control_dedup_store_test PRIVATE edge_gateway)
    add_test(NAME control_dedup_store COMMAND control_dedup_store_test)
    add_executable(control_dedup_integration_test tools/control_dedup_integration_test.cpp)
    target_link_libraries(control_dedup_integration_test PRIVATE edge_gateway)
    add_test(NAME control_dedup_integration COMMAND control_dedup_integration_test)
    add_executable(control_dedup_protocol_test tools/control_dedup_protocol_test.cpp)
    target_link_libraries(control_dedup_protocol_test PRIVATE edge_gateway)
    add_test(NAME control_dedup_protocol COMMAND control_dedup_protocol_test)
    add_library(sqlite_failure_fixture SHARED tools/sqlite_failure_fixture.cpp)
    target_compile_options(sqlite_failure_fixture PRIVATE -fdiagnostics-color=never)
    add_executable(sqlite_writer_failure_test tools/sqlite_writer_failure_test.cpp)
    target_link_libraries(sqlite_writer_failure_test PRIVATE edge_gateway dl)
    target_compile_options(sqlite_writer_failure_test PRIVATE -fdiagnostics-color=never)
    add_dependencies(sqlite_writer_failure_test sqlite_failure_fixture)

    add_library(sqlite_outbox_failure_fixture SHARED tools/sqlite_outbox_failure_fixture.cpp)
    target_link_libraries(sqlite_outbox_failure_fixture PRIVATE dl)
    add_executable(sqlite_outbox_failure_test tools/sqlite_outbox_failure_test.cpp)
    target_link_libraries(sqlite_outbox_failure_test PRIVATE edge_gateway dl)
    add_dependencies(sqlite_outbox_failure_test sqlite_outbox_failure_fixture sqlite_failure_fixture)

    add_executable(persistent_flush_pressure_test tools/persistent_flush_pressure_test.cpp)
    target_link_libraries(persistent_flush_pressure_test PRIVATE edge_gateway dl)
    target_compile_options(persistent_flush_pressure_test PRIVATE -fdiagnostics-color=never)
    add_dependencies(persistent_flush_pressure_test sqlite_failure_fixture)

    add_executable(sqlite_sample_writer_retention_test tools/sqlite_sample_writer_retention_test.cpp)
    target_link_libraries(sqlite_sample_writer_retention_test PRIVATE edge_gateway dl)
    target_compile_options(sqlite_sample_writer_retention_test PRIVATE -fdiagnostics-color=never)
    add_executable(sqlite_history_storage_guard_test tools/sqlite_history_storage_guard_test.cpp)
    target_link_libraries(sqlite_history_storage_guard_test PRIVATE edge_gateway dl)
    target_compile_options(sqlite_history_storage_guard_test PRIVATE -fdiagnostics-color=never)
    add_test(NAME sqlite_history_storage_guard COMMAND sqlite_history_storage_guard_test)
    add_executable(storage_retention_test tools/storage_retention_test.cpp)
    target_link_libraries(storage_retention_test PRIVATE edge_gateway dl)
    add_test(NAME storage_retention COMMAND storage_retention_test)
    set_tests_properties(storage_retention PROPERTIES TIMEOUT 30)
    add_executable(storage_budget_test tools/storage_budget_test.cpp)
    target_link_libraries(storage_budget_test PRIVATE edge_gateway)
    add_test(NAME storage_budget COMMAND storage_budget_test)
    add_executable(storage_budget_ndebug_test tools/storage_budget_test.cpp)
    target_compile_definitions(storage_budget_ndebug_test PRIVATE NDEBUG)
    target_link_libraries(storage_budget_ndebug_test PRIVATE edge_gateway)
    add_test(NAME storage_budget_ndebug COMMAND storage_budget_ndebug_test)

    add_executable(posix_serial_port_recovery_test tools/posix_serial_port_recovery_test.cpp)
    target_link_libraries(posix_serial_port_recovery_test PRIVATE edge_gateway)
    target_compile_options(posix_serial_port_recovery_test PRIVATE -fdiagnostics-color=never)
endif()

add_executable(point_store_router_normalize_test tools/point_store_router_normalize_test.cpp)
target_link_libraries(point_store_router_normalize_test PRIVATE edge_gateway)
target_compile_options(point_store_router_normalize_test PRIVATE -fdiagnostics-color=never)

add_executable(point_store_router_retention_test tools/point_store_router_retention_test.cpp)
target_link_libraries(point_store_router_retention_test PRIVATE edge_gateway)
target_compile_options(point_store_router_retention_test PRIVATE -fdiagnostics-color=never)

add_executable(scada_runtime_test tools/scada_runtime_test.cpp)
target_link_libraries(scada_runtime_test PRIVATE edge_gateway)
target_compile_options(scada_runtime_test PRIVATE -fdiagnostics-color=never)

add_executable(scada_upper_computer_safety_test tools/scada_upper_computer_safety_test.cpp)
target_link_libraries(scada_upper_computer_safety_test PRIVATE edge_gateway)
target_compile_options(scada_upper_computer_safety_test PRIVATE -fdiagnostics-color=never)

add_executable(builtin_mqtt_driver_publisher_test tools/builtin_mqtt_driver_publisher_test.cpp)
target_link_libraries(builtin_mqtt_driver_publisher_test PRIVATE edge_gateway)
target_compile_options(builtin_mqtt_driver_publisher_test PRIVATE -fdiagnostics-color=never)

add_executable(mqtt_event_outbox_target_test tools/mqtt_event_outbox_target_test.cpp)
target_link_libraries(mqtt_event_outbox_target_test PRIVATE edge_gateway)
target_compile_options(mqtt_event_outbox_target_test PRIVATE -fdiagnostics-color=never)

if(UNIX)
    add_executable(sqlite_outbox_benchmark tools/sqlite_outbox_benchmark.cpp src/mqtt_event_outbox.cpp src/event_store_stats.cpp)
    target_include_directories(sqlite_outbox_benchmark PRIVATE include)
    target_link_libraries(sqlite_outbox_benchmark PRIVATE dl pthread)
endif()

add_executable(mqtt_driver_service_test tools/mqtt_driver_service_test.cpp)
target_link_libraries(mqtt_driver_service_test PRIVATE edge_gateway)
target_compile_options(mqtt_driver_service_test PRIVATE -fdiagnostics-color=never)

add_executable(mqtt_forwarder_service_test tools/mqtt_forwarder_service_test.cpp)
target_link_libraries(mqtt_forwarder_service_test PRIVATE edge_gateway)
target_compile_options(mqtt_forwarder_service_test PRIVATE -fdiagnostics-color=never)

if(BUILD_TESTING)
    add_executable(mqtt_full_snapshot_encoding_test tools/mqtt_full_snapshot_encoding_test.cpp)
    target_link_libraries(mqtt_full_snapshot_encoding_test PRIVATE edge_gateway)
    add_test(NAME mqtt_full_identity_driver COMMAND mqtt_driver_service_test --full-identity)
    add_test(NAME mqtt_full_identity_forwarder COMMAND mqtt_forwarder_service_test --full-identity)
    add_test(NAME mqtt_full_identity_encoding COMMAND mqtt_full_snapshot_encoding_test)
    set_tests_properties(mqtt_full_identity_driver mqtt_full_identity_forwarder mqtt_full_identity_encoding
        PROPERTIES TIMEOUT 60)
endif()

add_executable(event_engine_service_test tools/event_engine_service_test.cpp)
target_link_libraries(event_engine_service_test PRIVATE edge_gateway)
target_compile_options(event_engine_service_test PRIVATE -fdiagnostics-color=never)

add_executable(point_mapping_test tools/point_mapping_test.cpp)
target_link_libraries(point_mapping_test PRIVATE edge_gateway)
target_compile_options(point_mapping_test PRIVATE -fdiagnostics-color=never)
target_compile_definitions(point_mapping_test PRIVATE POINT_MAPPING_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME point_mapping COMMAND point_mapping_test)

add_executable(compute_engine_service_test tools/compute_engine_service_test.cpp)
target_link_libraries(compute_engine_service_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(compute_engine_service_test PRIVATE -fdiagnostics-color=never)
add_executable(compute_graph_observation_test tools/compute_graph_observation_test.cpp)
target_link_libraries(compute_graph_observation_test PRIVATE edge_gateway)
target_compile_options(compute_graph_observation_test PRIVATE -fdiagnostics-color=never)
if(UNIX)
    add_executable(compute_graph_http_test EXCLUDE_FROM_ALL tools/compute_graph_http_test.cpp system_monitor_direct_maintenance.cpp)
    target_link_libraries(compute_graph_http_test PRIVATE edge_gateway pthread ${CMAKE_DL_LIBS})
endif()

add_executable(ems_cluster_test tools/ems_cluster_test.cpp)
target_link_libraries(ems_cluster_test PRIVATE edge_gateway)
target_compile_options(ems_cluster_test PRIVATE -fdiagnostics-color=never)

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(cluster_driver_send_guard_test tools/cluster_driver_send_guard_test.cpp)
    target_link_libraries(cluster_driver_send_guard_test PRIVATE edge_gateway)
    target_link_options(cluster_driver_send_guard_test PRIVATE
        -Wl,--wrap=send -Wl,--wrap=select -Wl,--wrap=write -Wl,--wrap=nanosleep)
    add_test(NAME cluster_driver_send_guard COMMAND cluster_driver_send_guard_test)
    set_tests_properties(cluster_driver_send_guard PROPERTIES TIMEOUT 30)
    add_executable(cluster_driver_rejection_test tools/cluster_driver_rejection_test.cpp)
    target_link_libraries(cluster_driver_rejection_test PRIVATE edge_gateway)
    add_test(NAME cluster_driver_rejection COMMAND cluster_driver_rejection_test)
    set_tests_properties(cluster_driver_rejection PROPERTIES TIMEOUT 30)
    add_executable(ems_cluster_transport_bounds_test
        tools/ems_cluster_transport_bounds_test.cpp
        src/ems_cluster.cpp src/ems_cluster_dispatch.cpp src/ems_cluster_transport.cpp)
    target_include_directories(ems_cluster_transport_bounds_test PRIVATE include)
    target_link_options(ems_cluster_transport_bounds_test PRIVATE
        -Wl,--wrap=accept -Wl,--wrap=recv -Wl,--wrap=recvfrom
        -Wl,--wrap=send -Wl,--wrap=poll -Wl,--wrap=__recv_chk -Wl,--wrap=__recvfrom_chk
        -Wl,--wrap=__poll_chk)
    add_test(NAME ems_cluster_transport_bounds COMMAND ems_cluster_transport_bounds_test)
    set_tests_properties(ems_cluster_transport_bounds PROPERTIES TIMEOUT 20)
endif()

if(UNIX)
    add_executable(cluster_write_authorization_test tools/cluster_write_authorization_test.cpp)
    target_link_libraries(cluster_write_authorization_test PRIVATE edge_gateway)
    add_executable(ems_cluster_output_authority_test tools/ems_cluster_output_authority_test.cpp)
    target_link_libraries(ems_cluster_output_authority_test PRIVATE edge_gateway)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(ems_cluster_output_authority_test PRIVATE
            -Wl,--wrap=_ZN12edge_gateway16MemoryPointStore23publishClusterAuthorityERKNS_24ClusterAuthoritySnapshotE
            -Wl,--wrap=_ZN12edge_gateway16MemoryPointStore9putLatestERKNS_10PointValueE)
    endif()
    add_executable(ems_cluster_strategy_startup_test tools/ems_cluster_strategy_startup_test.cpp)
    target_link_libraries(ems_cluster_strategy_startup_test PRIVATE edge_gateway)
    add_executable(ems_cluster_capability_snapshot_test tools/ems_cluster_capability_snapshot_test.cpp)
    target_link_libraries(ems_cluster_capability_snapshot_test PRIVATE edge_gateway)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(ems_cluster_load_sampler_test tools/ems_cluster_load_sampler_test.cpp)
        target_include_directories(ems_cluster_load_sampler_test PRIVATE include)
        target_compile_options(ems_cluster_load_sampler_test PRIVATE -ffunction-sections -fdata-sections)
        target_link_options(ems_cluster_load_sampler_test PRIVATE
            -Wl,--gc-sections -Wl,--wrap=_ZNSt6chrono3_V212system_clock3nowEv)
        target_link_libraries(ems_cluster_load_sampler_test PRIVATE pthread)
    endif()
    add_executable(cluster_router_authority_test tools/cluster_router_authority_test.cpp)
    target_link_libraries(cluster_router_authority_test PRIVATE edge_gateway)
    add_executable(cluster_config_authority_test tools/cluster_config_authority_test.cpp)
    target_link_libraries(cluster_config_authority_test PRIVATE edge_gateway)
endif()

add_executable(legacy_ems_test tools/legacy_ems_test.cpp)
if(TARGET edge_compute)
    target_sources(legacy_ems_test PRIVATE src/legacy_ems_engine.cpp src/legacy_ems_point_catalog.cpp)
endif()
target_link_libraries(legacy_ems_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(legacy_ems_test PRIVATE -fdiagnostics-color=never)

add_executable(graph_ems_voltage_quality_test tools/graph_ems_voltage_quality_test.cpp)
target_link_libraries(graph_ems_voltage_quality_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(graph_ems_voltage_quality_test PRIVATE -fdiagnostics-color=never)

add_executable(graph_ems_cluster_dispatch_test tools/graph_ems_cluster_dispatch_test.cpp)
target_link_libraries(graph_ems_cluster_dispatch_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(graph_ems_cluster_dispatch_test PRIVATE -fdiagnostics-color=never)

add_executable(flexible_phase_balance_test tools/flexible_phase_balance_test.cpp)
target_link_libraries(flexible_phase_balance_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(flexible_phase_balance_test PRIVATE -fdiagnostics-color=never)

add_executable(grid_friendly_dispatch_test tools/grid_friendly_dispatch_test.cpp)
target_link_libraries(grid_friendly_dispatch_test PRIVATE edge_gateway)
target_compile_options(grid_friendly_dispatch_test PRIVATE -fdiagnostics-color=never)

add_executable(graph_ems_v2_loader_test tools/graph_ems_v2_loader_test.cpp)
if(BUILD_TESTING)
    add_executable(confirmed_control_test tools/confirmed_control_test.cpp)
    target_link_libraries(confirmed_control_test PRIVATE edge_gateway)
    add_test(NAME confirmed_control COMMAND confirmed_control_test)
    # control-confirmation: operator wording of receipts and confirmed controls with auxiliary feedback
    add_executable(control_receipt_view_test tools/control_receipt_view_test.cpp)
    target_link_libraries(control_receipt_view_test PRIVATE edge_gateway)
    add_test(NAME control_receipt_view COMMAND control_receipt_view_test)
    add_executable(control_transaction_registry_test tools/control_transaction_registry_test.cpp)
    target_link_libraries(control_transaction_registry_test PRIVATE edge_gateway)
    add_test(NAME control_transaction_registry COMMAND control_transaction_registry_test)
endif()
add_executable(grid_reserve_test tools/grid_reserve_test.cpp)
target_link_libraries(grid_reserve_test PRIVATE edge_gateway)
target_link_libraries(graph_ems_v2_loader_test PRIVATE ${COMPUTE_LIBRARY})
target_compile_options(graph_ems_v2_loader_test PRIVATE -fdiagnostics-color=never)

add_executable(EmsParityCheck tools/ems_parity_check.cpp)
target_link_libraries(EmsParityCheck PRIVATE edge_gateway)
target_compile_options(EmsParityCheck PRIVATE -fdiagnostics-color=never)

add_executable(ota_service_test tools/ota_service_test.cpp)
add_executable(ota_production_inspection_probe EXCLUDE_FROM_ALL tools/ota_production_inspection_probe.cpp system_monitor_direct_maintenance.cpp)
target_link_libraries(ota_production_inspection_probe PRIVATE edge_gateway)
add_executable(ota_runtime_handoff_service_test tools/ota_runtime_handoff_service_test.cpp)
target_link_libraries(ota_runtime_handoff_service_test PRIVATE edge_gateway)
target_link_libraries(ota_service_test PRIVATE edge_gateway)
target_compile_options(ota_service_test PRIVATE -fdiagnostics-color=never)
add_executable(ota_final_state_test tools/ota_final_state_test.cpp system_monitor_direct_maintenance.cpp)
target_link_libraries(ota_final_state_test PRIVATE edge_gateway)
target_compile_options(ota_final_state_test PRIVATE -fdiagnostics-color=never)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(ota_final_state_test PRIVATE OTA_FINALIZATION_FAULT_TEST)
    target_link_options(ota_final_state_test PRIVATE -Wl,--wrap=rename -Wl,--wrap=fsync)
endif()

add_executable(system_monitor_service_test tools/system_monitor_service_test.cpp)
target_link_libraries(system_monitor_service_test PRIVATE edge_gateway)
target_compile_options(system_monitor_service_test PRIVATE -fdiagnostics-color=never)

add_executable(diagnostic_process_test tools/diagnostic_process_test.cpp src/diagnostic_process.cpp)
target_include_directories(diagnostic_process_test PRIVATE include)
target_compile_definitions(diagnostic_process_test PRIVATE EDGE_DIAGNOSTIC_PROCESS_TEST_HOOKS)
target_compile_options(diagnostic_process_test PRIVATE -fdiagnostics-color=never)
if(UNIX)
    target_link_libraries(diagnostic_process_test PRIVATE pthread)
endif()

add_executable(system_monitor_diagnostic_test tools/system_monitor_diagnostic_test.cpp)
target_link_libraries(system_monitor_diagnostic_test PRIVATE edge_gateway)
target_compile_options(system_monitor_diagnostic_test PRIVATE -fdiagnostics-color=never)

add_executable(system_monitor_runtime_discovery_test tools/system_monitor_runtime_discovery_test.cpp)
target_link_libraries(system_monitor_runtime_discovery_test PRIVATE edge_gateway)
target_compile_options(system_monitor_runtime_discovery_test PRIVATE -fdiagnostics-color=never)

add_executable(
    system_monitor_direct_maintenance_contract_test
    tools/system_monitor_direct_maintenance_contract_test.cpp
    system_monitor_direct_maintenance.cpp
)
add_executable(command_receipt_observation_test
    tools/command_receipt_observation_test.cpp system_monitor_direct_maintenance.cpp)
target_link_libraries(command_receipt_observation_test PRIVATE edge_gateway)
target_compile_options(command_receipt_observation_test PRIVATE -fdiagnostics-color=never)
target_link_libraries(system_monitor_direct_maintenance_contract_test PRIVATE edge_gateway)
target_compile_options(system_monitor_direct_maintenance_contract_test PRIVATE -fdiagnostics-color=never)
add_executable(
    system_monitor_direct_maintenance_owner_test
    tools/system_monitor_direct_maintenance_contract_test.cpp
    system_monitor_direct_maintenance.cpp
    src/system_monitor_service.cpp
    src/diagnostic_process.cpp
)
target_compile_definitions(system_monitor_direct_maintenance_owner_test PRIVATE EDGE_DIAGNOSTIC_PROCESS_TEST_HOOKS)
target_link_libraries(system_monitor_direct_maintenance_owner_test PRIVATE edge_gateway)
target_compile_options(system_monitor_direct_maintenance_owner_test PRIVATE -fdiagnostics-color=never)
target_link_options(system_monitor_direct_maintenance_owner_test PRIVATE
    "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/system_monitor_direct_maintenance_owner.map")

if(BUILD_TESTING)
    add_test(NAME command_receipt_observation COMMAND command_receipt_observation_test)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(
            NAME storage_budget_entrypoint_audit
            COMMAND Python3::Interpreter
                "${CMAKE_SOURCE_DIR}/tools/storage_budget_entrypoint_audit.py"
        )
    endif()
    add_test(NAME agc_avc_controller COMMAND agc_avc_controller_test)
    add_test(NAME agc_avc_unknown_result COMMAND agc_avc_unknown_result_test)
    add_test(NAME mqtt_forwarder_service COMMAND mqtt_forwarder_service_test)
    add_test(NAME point_store_router_retention COMMAND point_store_router_retention_test)
    add_test(NAME scada_runtime COMMAND scada_runtime_test)
    if(TARGET local_display_qt_access_test)
        add_test(NAME local_display_qt_access COMMAND local_display_qt_access_test)
    endif()
    add_test(NAME ems_cluster COMMAND ems_cluster_test)
    if(UNIX)
        add_test(NAME cluster_write_authorization COMMAND cluster_write_authorization_test)
        add_test(NAME ems_cluster_output_authority COMMAND ems_cluster_output_authority_test)
        add_test(NAME ems_cluster_strategy_startup COMMAND ems_cluster_strategy_startup_test)
        add_test(NAME ems_cluster_capability_snapshot COMMAND ems_cluster_capability_snapshot_test)
        if(TARGET ems_cluster_load_sampler_test)
            add_test(NAME ems_cluster_load_sampler COMMAND ems_cluster_load_sampler_test)
        endif()
        add_test(NAME cluster_router_authority COMMAND cluster_router_authority_test)
        add_test(NAME cluster_config_authority COMMAND cluster_config_authority_test)
    endif()
    add_test(NAME gateway_test_lab_modbus COMMAND gateway_test_lab_modbus_test)
    add_test(NAME gateway_test_lab_serial COMMAND gateway_test_lab_serial_test)
    add_test(NAME gateway_test_lab_iec104 COMMAND gateway_test_lab_iec104_test)
    add_test(NAME am5se_iec103_codec COMMAND am5se_iec103_codec_test)
    add_test(NAME am5se_iec103_passive_tcp COMMAND am5se_iec103_client_integration_test)
    add_test(NAME iec103_recording_command COMMAND iec103_recording_command_test)
    add_test(NAME iec103_recording_transfer COMMAND iec103_recording_transfer_service_test)
    add_test(NAME iec104_client_integration COMMAND iec104_client_integration_test)
    add_test(NAME iec_collector_incremental COMMAND iec_collector_incremental_test)
    add_test(NAME can_signal_codec COMMAND can_signal_codec_test)
    add_test(NAME config_corpus_load COMMAND config_corpus_load_test ${CMAKE_SOURCE_DIR})
    add_test(NAME collector_clock_and_expiry COMMAND collector_clock_and_expiry_test)
    # driver-review: modbus
    add_test(NAME modbus_command_write COMMAND modbus_command_write_test)
    add_test(NAME modbus_rtu_link COMMAND modbus_rtu_link_test)
    add_test(NAME modbus_tcp_link COMMAND modbus_tcp_link_test)
    add_test(NAME modbus_config_validation COMMAND modbus_config_validation_test)
    add_test(NAME gateway_daemon_modbus COMMAND gateway_daemon_modbus_test)
    # driver-review: serial
    if(TARGET posix_serial_rs485_test)
        add_test(NAME posix_serial_rs485 COMMAND posix_serial_rs485_test)
        set_tests_properties(posix_serial_rs485 PROPERTIES TIMEOUT 5)
    endif()
    # driver-review: shm-upgrade
    if(UNIX)
        add_test(NAME gateway_services_queue
            COMMAND sh "${CMAKE_SOURCE_DIR}/tools/gateway_services_queue_test.sh")
        set_tests_properties(gateway_services_queue PROPERTIES TIMEOUT 30)
        add_test(NAME pointctl_queue_view
            COMMAND sh "${CMAKE_SOURCE_DIR}/tools/pointctl_queue_view_test.sh" $<TARGET_FILE:pointctl>)
        set_tests_properties(pointctl_queue_view PROPERTIES TIMEOUT 30)
    endif()
    # Registered only when old-release tools are given.
    if(TARGET shm_pending_write_mix AND EDGE_SHM_MIX_OLD_TOOLS)
        add_test(NAME shm_pending_write_mix_check
            COMMAND sh ${CMAKE_SOURCE_DIR}/tools/shm_pending_write_mix_check.sh
                $<TARGET_FILE:shm_pending_write_mix> ${EDGE_SHM_MIX_OLD_TOOLS})
        set_tests_properties(shm_pending_write_mix_check PROPERTIES TIMEOUT 120)
    endif()
    # driver-review: dlt645
    add_test(NAME dlt645_codec COMMAND dlt645_codec_test)
    add_test(NAME dlt645_link COMMAND dlt645_link_test)
    add_test(NAME dlt645_collector_schedule COMMAND dlt645_collector_schedule_test ${CMAKE_SOURCE_DIR})
    add_test(NAME dlt645_config COMMAND dlt645_config_test ${CMAKE_SOURCE_DIR})
    add_test(NAME dlt645_extensions COMMAND dlt645_extensions_test)
    # driver-review: iec
    add_test(NAME iec_ft12_link COMMAND iec_ft12_link_test)
    add_test(NAME iec104_semantics COMMAND iec104_semantics_test)
    add_test(NAME iec_validation COMMAND iec_validation_test)
    set_tests_properties(iec_ft12_link iec104_semantics iec_validation PROPERTIES TIMEOUT 60)
    add_test(NAME collector_partial_failure COMMAND collector_partial_failure_test)
    add_test(NAME compute_engine_service COMMAND compute_engine_service_test)
    add_test(NAME config_loader COMMAND config_loader_test)
    add_test(NAME dio_smoke COMMAND dio_smoke_test)
    add_test(NAME dlt645_client_interval COMMAND dlt645_client_interval_test)
    add_test(NAME dlt645_command_executor COMMAND dlt645_command_executor_test)
    add_test(NAME event_engine_service COMMAND event_engine_service_test)
    add_test(NAME gateway_daemon_realtime_priority COMMAND gateway_daemon_realtime_priority_test)
    add_test(NAME iec_codec COMMAND iec_codec_test)
    add_test(NAME memory_point_store_lifecycle COMMAND memory_point_store_lifecycle_test)
    set_tests_properties(memory_point_store_lifecycle PROPERTIES TIMEOUT 15)
    if(TARGET posix_robust_mutex_probe)
        add_test(NAME posix_robust_mutex_probe COMMAND posix_robust_mutex_probe)
        add_test(
            NAME memory_point_store_robust_owner_death
            COMMAND memory_point_store_lifecycle_test --robust-owner-death-only
        )
        set_tests_properties(
            posix_robust_mutex_probe
            memory_point_store_robust_owner_death
            PROPERTIES TIMEOUT 5 LABELS "native-runtime-gate"
        )
    endif()
    if(UNIX)
        add_executable(memory_point_store_multiwriter_test
            tools/memory_point_store_multiwriter_test.cpp src/memory_point_store.cpp)
        target_include_directories(memory_point_store_multiwriter_test PRIVATE include)
        target_link_libraries(memory_point_store_multiwriter_test PRIVATE pthread rt)
        target_compile_options(memory_point_store_multiwriter_test PRIVATE -fdiagnostics-color=never)
        add_test(NAME memory_point_store_multiwriter COMMAND memory_point_store_multiwriter_test)
        set_tests_properties(memory_point_store_multiwriter PROPERTIES TIMEOUT 35)
        add_executable(memory_point_store_reader_cache_test
            tools/memory_point_store_reader_cache_test.cpp src/memory_point_store.cpp)
        target_include_directories(memory_point_store_reader_cache_test PRIVATE include)
        target_link_libraries(memory_point_store_reader_cache_test PRIVATE pthread rt)
        target_compile_options(memory_point_store_reader_cache_test PRIVATE -fdiagnostics-color=never)
        add_test(NAME memory_point_store_reader_cache COMMAND memory_point_store_reader_cache_test)
        set_tests_properties(memory_point_store_reader_cache PROPERTIES TIMEOUT 15)
    endif()
    if(TARGET sqlite_writer_failure_test)
        add_test(NAME sqlite_writer_failure COMMAND sqlite_writer_failure_test $<TARGET_FILE:sqlite_failure_fixture>)
        add_test(NAME sqlite_outbox_failure COMMAND sqlite_outbox_failure_test $<TARGET_FILE:sqlite_outbox_failure_fixture> $<TARGET_FILE:sqlite_failure_fixture>)
        set_tests_properties(sqlite_writer_failure PROPERTIES TIMEOUT 15)
    endif()
    if(TARGET persistent_flush_pressure_test)
        add_test(NAME persistent_flush_pressure_gateway COMMAND persistent_flush_pressure_test gateway $<TARGET_FILE:sqlite_failure_fixture>)
        add_test(NAME persistent_flush_pressure_can COMMAND persistent_flush_pressure_test can $<TARGET_FILE:sqlite_failure_fixture>)
        set_tests_properties(persistent_flush_pressure_gateway persistent_flush_pressure_can PROPERTIES TIMEOUT 60)
        add_test(NAME point_history_background_gateway COMMAND persistent_flush_pressure_test gateway $<TARGET_FILE:sqlite_failure_fixture> retention)
        add_test(NAME point_history_background_can COMMAND persistent_flush_pressure_test can $<TARGET_FILE:sqlite_failure_fixture> retention)
        set_tests_properties(point_history_background_gateway point_history_background_can PROPERTIES TIMEOUT 60)
    endif()
    if(TARGET sqlite_sample_writer_retention_test)
        add_test(NAME sqlite_sample_writer_retention COMMAND sqlite_sample_writer_retention_test)
        set_tests_properties(sqlite_sample_writer_retention PROPERTIES TIMEOUT 30)
    endif()
    if(TARGET posix_serial_port_recovery_test)
        add_test(NAME posix_serial_port_recovery COMMAND posix_serial_port_recovery_test)
        set_tests_properties(posix_serial_port_recovery PROPERTIES TIMEOUT 5)
    endif()
    add_test(NAME modbus_northbound_server COMMAND modbus_northbound_server_test)
    add_test(NAME modbus_codec COMMAND modbus_codec_test)
    add_test(NAME modbus_rtu_client_resync COMMAND modbus_rtu_client_resync_test)
    add_test(NAME modbus_tcp_client_limit COMMAND modbus_tcp_client_limit_test)
    add_test(NAME mqtt_driver_service COMMAND mqtt_driver_service_test)
    add_test(NAME mqtt_event_outbox_target COMMAND mqtt_event_outbox_target_test)
    add_test(NAME ota_service COMMAND ota_service_test)
    add_test(NAME ota_final_state COMMAND ota_final_state_test)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME ota_handoff_availability COMMAND ota_final_state_test --handoff-availability)
        set_tests_properties(ota_handoff_availability PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    endif()
    if(UNIX)
        add_test(NAME ota_checksum COMMAND ota_service_test --checksum-only)
        set_tests_properties(ota_checksum PROPERTIES TIMEOUT 15)
    endif()
    if(UNIX)
        add_executable(ota_checksum_test tools/ota_checksum_test.cpp src/ota_service.cpp src/ota_query_crypto.cpp src/storage_budget.cpp)
        target_include_directories(ota_checksum_test PRIVATE include)
        target_link_libraries(ota_checksum_test PRIVATE pthread ${CMAKE_DL_LIBS})
        target_compile_options(ota_checksum_test PRIVATE -fdiagnostics-color=never)
        add_test(NAME ota_checksum_standalone COMMAND ota_checksum_test)
        set_tests_properties(ota_checksum_standalone PROPERTIES TIMEOUT 15)
    endif()
    add_test(NAME point_store_router_normalize COMMAND point_store_router_normalize_test)
    add_test(NAME priority_control_lease COMMAND priority_control_lease_test)
    add_test(NAME scada_upper_computer_safety COMMAND scada_upper_computer_safety_test)
    add_test(NAME system_monitor_runtime_discovery COMMAND system_monitor_runtime_discovery_test)
    add_test(NAME system_monitor_service COMMAND system_monitor_service_test)
    add_test(NAME diagnostic_process COMMAND diagnostic_process_test)
    set_tests_properties(diagnostic_process PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME system_monitor_diagnostic COMMAND system_monitor_diagnostic_test)
    set_tests_properties(system_monitor_diagnostic PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME timing_policy COMMAND timing_policy_test)
    if(UNIX)
        add_test(NAME mqtt_offline_restart_replay COMMAND builtin_mqtt_driver_publisher_test)
        add_test(NAME gateway_services_boot
            COMMAND sh "${CMAKE_SOURCE_DIR}/tools/gateway_services_boot_test.sh")
        set_tests_properties(gateway_services_boot PROPERTIES TIMEOUT 15)
        add_test(
            NAME gateway_cellular_failover
            COMMAND sh "${CMAKE_SOURCE_DIR}/tools/gateway_cellular_failover_test.sh"
        )
        add_test(
            NAME gateway_test_lab_modbus_e2e
            COMMAND sh
                "${CMAKE_SOURCE_DIR}/test-lab/tests/run_modbus_e2e.sh"
                "${CMAKE_SOURCE_DIR}"
                "${CMAKE_BINARY_DIR}"
        )
        set_tests_properties(gateway_test_lab_modbus_e2e PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        add_test(
            NAME gateway_test_lab_protocol_e2e
            COMMAND sh
                "${CMAKE_SOURCE_DIR}/test-lab/tests/run_protocol_e2e.sh"
                "${CMAKE_SOURCE_DIR}"
                "${CMAKE_BINARY_DIR}"
        )
        set_tests_properties(gateway_test_lab_protocol_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
        add_test(
            NAME gateway_test_lab_performance_report_e2e
            COMMAND sh
                "${CMAKE_SOURCE_DIR}/test-lab/tests/run_performance_report_e2e.sh"
                "${CMAKE_SOURCE_DIR}"
                "${CMAKE_BINARY_DIR}"
        )
        set_tests_properties(gateway_test_lab_performance_report_e2e PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
    endif()
    add_test(NAME graph_ems_v2_loader COMMAND graph_ems_v2_loader_test)
    add_test(NAME grid_reserve COMMAND grid_reserve_test)
    add_test(NAME graph_ems_voltage_quality COMMAND graph_ems_voltage_quality_test)
    add_test(NAME graph_ems_cluster_dispatch COMMAND graph_ems_cluster_dispatch_test)
    add_test(NAME flexible_phase_balance COMMAND flexible_phase_balance_test)
    add_test(NAME grid_friendly_dispatch COMMAND grid_friendly_dispatch_test)
    add_test(NAME legacy_ems_migration_parity COMMAND legacy_ems_test)
    add_test(NAME system_monitor_direct_maintenance_contract COMMAND system_monitor_direct_maintenance_contract_test)
    add_executable(maintenance_v2_test tools/maintenance_v2_test.cpp system_monitor_direct_maintenance.cpp ${MAINTENANCE_V2_SOURCES})
    target_link_libraries(maintenance_v2_test PRIVATE edge_gateway)
    target_compile_options(maintenance_v2_test PRIVATE -fdiagnostics-color=never)
    target_compile_definitions(maintenance_v2_test PRIVATE MAINTENANCE_V2_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/tools/testdata")
    add_test(NAME maintenance_v2 COMMAND maintenance_v2_test)

    foreach(station_test station_ups station_dual_lan station_atomic_sample_ring station_time_sync station_v11_projector)
        add_executable(${station_test}_test tools/${station_test}_test.cpp)
        target_link_libraries(${station_test}_test PRIVATE edge_gateway)
        add_test(NAME ${station_test} COMMAND ${station_test}_test)
        set_tests_properties(${station_test} PROPERTIES TIMEOUT 30)
    endforeach()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        foreach(slice_case dispatch allocator coord projection)
            add_executable(station_p12_${slice_case}_test tools/station_p12_${slice_case}_test.cpp)
            target_link_libraries(station_p12_${slice_case}_test PRIVATE edge_gateway)
            target_compile_options(station_p12_${slice_case}_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
            add_test(NAME station_p12_${slice_case} COMMAND station_p12_${slice_case}_test)
            set_tests_properties(station_p12_${slice_case} PROPERTIES TIMEOUT 30)
        endforeach()
        add_executable(station_coord_ha_test tools/station_coord_ha_test.cpp)
        target_link_libraries(station_coord_ha_test PRIVATE edge_gateway)
        target_compile_options(station_coord_ha_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
        foreach(scenario mirror quorum restart contention delayed receipt timing)
            add_test(NAME station_p31_${scenario} COMMAND station_coord_ha_test ${scenario})
            set_tests_properties(station_p31_${scenario} PROPERTIES TIMEOUT 120)
        endforeach()
        add_executable(station_ccu_egress_gate_test tools/station_ccu_egress_gate_test.cpp)
        target_link_libraries(station_ccu_egress_gate_test PRIVATE edge_gateway)
        add_test(NAME station_ccu_egress_gate COMMAND station_ccu_egress_gate_test)
        set_tests_properties(station_ccu_egress_gate PROPERTIES TIMEOUT 60)
        add_executable(station_ups_io_fixture tools/station_ups_io_fixture.cpp)
        target_link_libraries(station_ups_io_fixture PRIVATE edge_gateway)
        target_link_options(station_ups_io_fixture PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat -Wl,--wrap=write)
        foreach(fault clear publish runtime_enospc runtime_fsync dual split4_low split4_mains split5_low split5_mains)
            add_test(NAME station_ups_io_${fault} COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/station_ups_io_test.py" $<TARGET_FILE:station_ups_io_fixture> ${fault})
            set_tests_properties(station_ups_io_${fault} PROPERTIES TIMEOUT 15)
        endforeach()
        add_executable(station_agc_avc_realtime_test tools/station_agc_avc_realtime_test.cpp)
        target_link_libraries(station_agc_avc_realtime_test PRIVATE edge_gateway)
        target_link_options(station_agc_avc_realtime_test PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc)
        add_test(NAME station_agc_avc_realtime COMMAND station_agc_avc_realtime_test)
        add_test(NAME agc_avc_rt_benchmark_test COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/agc_rt_benchmark_test.py $<TARGET_FILE:agc_avc_rt_benchmark>)
        foreach(fault IN ITEMS illegal outOfBounds outletRevoked unexpectedAck)
            add_test(NAME agc_avc_rt_benchmark_${fault} COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/agc_rt_benchmark_test.py --verify-injection ${fault} $<TARGET_FILE:agc_avc_rt_benchmark>)
        endforeach()
        add_executable(station_time_witness_test tools/station_time_witness_test.cpp)
        target_link_libraries(station_time_witness_test PRIVATE edge_gateway)
        add_test(NAME station_time_witness COMMAND station_time_witness_test)
        set_tests_properties(station_time_witness PROPERTIES TIMEOUT 30)
    endif()
    add_executable(station_role_policy_test tools/station_role_policy_test.cpp)
    target_link_libraries(station_role_policy_test PRIVATE edge_gateway)
    add_test(NAME station_role_policy COMMAND station_role_policy_test)
    add_executable(maintenance_v2_station_gate_test tools/maintenance_v2_station_gate_test.cpp system_monitor_direct_maintenance.cpp ${MAINTENANCE_V2_SOURCES})
    target_link_libraries(maintenance_v2_station_gate_test PRIVATE edge_gateway)
    target_compile_definitions(maintenance_v2_station_gate_test PRIVATE STATION_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tools/station_role_policy_test.py")
    add_test(NAME maintenance_v2_station_gate COMMAND maintenance_v2_station_gate_test)
    add_test(NAME station_ups_ordering COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/station_ups_ordering_test.py" $<TARGET_FILE:station_ups_test>)
    set_tests_properties(station_ups_ordering PROPERTIES TIMEOUT 30)
    add_test(NAME station_safety_linux COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/station_safety_linux_test.py" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(station_safety_linux PROPERTIES TIMEOUT 30)
    add_test(NAME station_direct_process COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/station_direct_process_test.py" "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME station_provision_journal COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/station_role_policy_test.py)

    add_executable(maintenance_v2_batch_test tools/maintenance_v2_batch_test.cpp system_monitor_direct_maintenance.cpp ${MAINTENANCE_V2_SOURCES})
    target_link_libraries(maintenance_v2_batch_test PRIVATE edge_gateway)
    add_test(NAME maintenance_v2_batch COMMAND maintenance_v2_batch_test)
    add_test(NAME system_monitor_direct_maintenance_owner COMMAND system_monitor_direct_maintenance_owner_test --owner)
    set_tests_properties(
        graph_ems_v2_loader
        graph_ems_voltage_quality
        graph_ems_cluster_dispatch
        legacy_ems_migration_parity
        point_store_router_retention
        system_monitor_direct_maintenance_contract
        gateway_test_lab_modbus
        am5se_iec103_codec
        am5se_iec103_passive_tcp
        iec103_recording_command
        iec103_recording_transfer
        iec104_client_integration
        iec_collector_incremental
        can_signal_codec
        collector_partial_failure
        compute_engine_service
        config_loader
        dio_smoke
        dlt645_client_interval
        dlt645_command_executor
        event_engine_service
        gateway_daemon_realtime_priority
        iec_codec
        memory_point_store_lifecycle
        modbus_northbound_server
        modbus_rtu_client_resync
        modbus_tcp_client_limit
        mqtt_driver_service
        mqtt_event_outbox_target
        mqtt_forwarder_service
        ota_service
        point_store_router_normalize
        priority_control_lease
        scada_upper_computer_safety
        system_monitor_runtime_discovery
        system_monitor_service
        timing_policy
        PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(system_monitor_service PROPERTIES RUN_SERIAL TRUE)
endif()

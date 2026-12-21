add_executable(edge_gateway_hal_bridge_test main.cpp relay_chain.cpp frame_chain.cpp serial_chain.cpp ../profile_test.cpp)
target_link_options(edge_gateway_hal_bridge_test PRIVATE "-Wl,--wrap=tcdrain,--wrap=write,--wrap=tcflush,--wrap=_ZN12edge_gateway26pendingWriteMonotonicNowMsEv")
target_link_libraries(edge_gateway_hal_bridge_test PRIVATE edge_gateway util)
target_compile_definitions(edge_gateway_hal_bridge_test PRIVATE
    HAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/../fixtures"
    HAL_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/../../../config/hardware")
foreach(case IN ITEMS sync_errors startup_failures driver_exit_code legacy startup serial can digital faults ota health relay_chain frame_chain serial_chain)
    add_test(NAME hal.bridge.${case} COMMAND edge_gateway_hal_bridge_test ${case})
    set_tests_properties(hal.bridge.${case} PROPERTIES LABELS bridge TIMEOUT 30)
endforeach()

# 业务程序与脚本在私有挂载中使用真实的固定路径，独立管理器记录每次重启。
file(GLOB maintenance_sources "${PROJECT_SOURCE_DIR}/src/maintenance_v2/v2_*.cpp")
add_executable(edge_gateway_hal_workflow_test workflow.cpp maintenance.cpp upgrade.cpp recovery.cpp checkpoints.cpp resume.cpp legacy_jobs.cpp legacy_edge_jobs.cpp
    "${PROJECT_SOURCE_DIR}/src/hal/bridge/owner.cpp"
    "${PROJECT_SOURCE_DIR}/system_monitor_direct_maintenance.cpp" ${maintenance_sources})
target_link_libraries(edge_gateway_hal_workflow_test PRIVATE edge_gateway)
target_compile_definitions(edge_gateway_hal_workflow_test PRIVATE HAL_OWNER_TEST)
target_link_options(edge_gateway_hal_workflow_test PRIVATE
    "-Wl,--wrap=fstat,--wrap=__fxstat"
    "-Wl,--wrap=fdopendir,--wrap=readdir,--wrap=fstatat,--wrap=__fxstatat,--wrap=read"
    "-Wl,--wrap=linkat,--wrap=fsync,--wrap=unlinkat,--wrap=renameat,--wrap=_ZNK12edge_gateway3hal18LinuxHardwareProbe4scanEv")
foreach(case IN ITEMS driver_binding binding maintenance direct history restart rollback concurrent generation approval
        barrier add-site tamper clean symlink parent async_generation fallback partial cleared before_witness
        commit_exit commit_revoke commit_stop proof_readback clear_retry complete_stop boot_finish
        scada_zero scada_unset slow_writer complete_sync lost_complete machine_code staging_resume
        scada_ticket_zero scada_ticket_unset scada_mode_zero scada_mode_unset scada_ids direct_machine
        scada_sync_zero scada_sync_unset scada_admissions scada_swap scada_renamed
        scada_key_root_zero scada_key_root_unset scada_key_nested_zero scada_key_nested_unset
        scada_failed_both_zero scada_failed_both_unset scada_failed_missing_zero scada_failed_missing_unset
        scada_key_root_plus_zero scada_key_root_plus_unset
        scada_key_nested_plus_zero scada_key_nested_plus_unset
        scada_failed_empty_both_zero scada_failed_empty_both_unset
        scada_failed_empty_missing_zero scada_failed_empty_missing_unset
        scada_failed_shared_both_zero scada_failed_shared_both_unset
        scada_failed_shared_missing_zero scada_failed_shared_missing_unset
        scada_failed_shared_sync_missing_zero scada_failed_shared_sync_missing_unset
        scada_failed_overlap_both_zero scada_failed_overlap_both_unset
        scada_failed_overlap_missing_zero scada_failed_overlap_missing_unset
        scada_failed_overlap_rolled_missing_zero scada_failed_overlap_rolled_missing_unset
        scada_failed_overlap_unchanged_missing_zero scada_failed_overlap_unchanged_missing_unset
        scada_download_0_zero scada_download_0_unset scada_download_1_zero scada_download_1_unset
        scada_download_2_zero scada_download_2_unset
        scada_path_zero scada_path_unset scada_path_slash_zero scada_path_slash_unset
        scada_old_zero scada_old_unset retry_writer old_settle staging_promote
        legacy_rollback staging_limit owner_limit restore direct_alone direct_opposite direct_restart proof journal legacy_v2 downloads scan)
    add_test(NAME hal.bridge.${case} COMMAND unshare -mpf --mount-proc --propagation private
        bash "${CMAKE_CURRENT_SOURCE_DIR}/isolated.sh" "${PROJECT_SOURCE_DIR}/deploy"
        "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/commissioned.json"
        ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:edge_gateway_hal_workflow_test> ${case})
    set_tests_properties(hal.bridge.${case} PROPERTIES LABELS bridge TIMEOUT 120)
endforeach()

add_test(NAME hal.bridge.watchdog_recovery COMMAND unshare -mnfp --mount-proc --propagation private
    bash "${CMAKE_CURRENT_SOURCE_DIR}/isolated.sh" "${PROJECT_SOURCE_DIR}/deploy"
    "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/commissioned.json"
    python3 -IB "${CMAKE_CURRENT_SOURCE_DIR}/watchdog_recovery.py" "${PROJECT_SOURCE_DIR}" watchdog_recovery)
set_tests_properties(hal.bridge.watchdog_recovery PROPERTIES LABELS bridge TIMEOUT 120)

# 用真实的入口和锁，在启动采集线程前停住，不接触硬件。
function(add_driver_fixture name entry)
    add_executable(${name} "${PROJECT_SOURCE_DIR}/${entry}" driver_hardware.cpp)
    target_link_libraries(${name} PRIVATE edge_gateway)
    target_link_options(${name} PRIVATE
        "-Wl,--wrap=_ZNK12edge_gateway3hal18LinuxHardwareProbe4scanEv"
        "-Wl,--wrap=_ZNK12edge_gateway3hal18LinuxHardwareProbe10serialKeysERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
        "-Wl,--wrap=_ZN12edge_gateway13GatewayDaemon5startEv"
        "-Wl,--wrap=_ZN12edge_gateway15PosixSerialPortC1ENS_17SerialPortOptionsE")
endfunction()
add_driver_fixture(edge_gateway_hal_modbus_test main.cpp)
add_driver_fixture(edge_gateway_hal_dlt645_test dlt645_main.cpp)

add_test(NAME hal.bridge.driver_entries COMMAND unshare -mnfp --mount-proc --propagation private
    bash "${CMAKE_CURRENT_SOURCE_DIR}/isolated.sh" "${PROJECT_SOURCE_DIR}/deploy"
    "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/commissioned.json"
    python3 -IB "${CMAKE_CURRENT_SOURCE_DIR}/driver_entries.py" "${PROJECT_SOURCE_DIR}"
    $<TARGET_FILE:ModbusRtu> $<TARGET_FILE:Dlt645Driver> $<TARGET_FILE:DioDriver>
    $<TARGET_FILE:CanDriver> $<TARGET_FILE:IecDriver>
    $<TARGET_FILE:edge_gateway_hal_modbus_test> $<TARGET_FILE:edge_gateway_hal_dlt645_test>
    ${CMAKE_CROSSCOMPILING_EMULATOR} driver_entries)
set_tests_properties(hal.bridge.driver_entries PROPERTIES LABELS bridge TIMEOUT 180)

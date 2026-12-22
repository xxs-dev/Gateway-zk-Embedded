add_executable(edge_gateway_hal_test
    main.cpp
    profile_test.cpp
    backend_test.cpp
    transport_test.cpp
    release_test.cpp
    admission_test.cpp
    allocation_fault.cpp
    wiring_test.cpp
)
target_link_libraries(edge_gateway_hal_test PRIVATE edge_gateway_hal)
target_compile_definitions(edge_gateway_hal_test PRIVATE
    HAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    HAL_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/../../config/hardware"
)
foreach(case IN ITEMS
        ups_token ups_overlap ups_move allocation_failure audit_recovery serial_callbacks
        group_revocation serial_reentry serial_aliases final_snapshot transactions ups_reentry
        policy_limits poweroff_modes witness_expiry pending_grant executor_expiry ticket_consumption
        V11_drawing V11_pins parser_limits drafts strict_json T01_identity T01_binding T01_aliases T03_direction T04_fd
        serial_ioctl T03_readback T04_unmanaged T05_reserved T05_output T06_roles owners
        release_continuity release_expiry binding_expiration physical
        T01_assembly T01_snapshot lease_rollback lease_permissions lease_targets T09a_time system_contracts
        T02a_first_reject T02b_recheck T12a_legacy T12b_board T12b_downgrade T12b_rollback
        T13a_standalone T13b_controlled T13c_markers T15b_ups)
    add_test(NAME hal.${case} COMMAND edge_gateway_hal_test ${case})
    set_tests_properties(hal.${case} PROPERTIES LABELS hal TIMEOUT 10)
endforeach()

if(TARGET edge_gateway_hal_linux)
    add_executable(edge_gateway_hal_linux_test
        linux/main.cpp linux/network.cpp linux/v11.cpp linux/process.cpp linux/hardware.cpp linux/system.cpp
        linux/serial_can.cpp linux/reopen.cpp linux/digital_io.cpp linux/timers.cpp profile_test.cpp
        linux/faults.cpp allocation_fault.cpp)
    target_link_options(edge_gateway_hal_linux_test PRIVATE
        -Wl,--wrap=fstat,--wrap=__fxstat -Wl,--wrap=fdopendir -Wl,--wrap=readdir -Wl,--wrap=poll -Wl,--wrap=flock -Wl,--wrap=pwrite
        -Wl,--wrap=fsync -Wl,--wrap=open -Wl,--wrap=openat -Wl,--wrap=read -Wl,--wrap=inotify_add_watch
        -Wl,--wrap=inotify_init1 -Wl,--wrap=socket -Wl,--wrap=bind -Wl,--wrap=recv
        -Wl,--wrap=write -Wl,--wrap=close -Wl,--wrap=tcdrain -Wl,--wrap=tcgetattr
        -Wl,--wrap=fork -Wl,--wrap=kill -Wl,--wrap=waitpid)
    target_link_libraries(edge_gateway_hal_linux_test PRIVATE edge_gateway_hal_linux util)
    target_compile_definitions(edge_gateway_hal_linux_test PRIVATE
        HAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
        HAL_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/../../config/hardware")
    foreach(case IN ITEMS
            network_can network_modem network_errors network_changes network_index recheck_errors eeprom_steps
            network_before_lock network_under_lock network_final_before network_final_held network_monitor
            network_parent_scan network_parent_before network_parent_publish network_interrupt network_route
            flock_group flock_rollback flock_kill T15b_process
            audit_restart audit_damage audit_concurrent
            zhongke_22_6 com26_v11 invalid_identity aliases
            mounts T10a_space T09a_clock systemd
            lease_assignment release_reentry sysfs_first_write sysfs_controller
            assemble_on_restore assemble_on_write assembly_release assembly_release_stale assembly_release_throw
            watchdog_identity generation_deadline idle_serial idle_can serial_fork can_rebind
            serial_cancel serial_owner serial_baseline serial_snapshot read_limits read_cancel duplex
            can_snapshot can_lengths can_identity duplicate_port
            pty_serial pty_deadline serial_change rs485_auto rs485_ioctl rs485_drift
            can_wire can_gates can_errors can_timeout can_packets
            relay_safe relay_reserved relay_evidence relay_feedback gpio_input
            sysfs_release sysfs_takeover sysfs_topology din_dropped input_expiry
            din_events din_evidence sysfs_lines sysfs_denied
            rtc_lease rtc_topology watchdog_cancel watchdog_recovery watchdog_close_failure
            rtc_calendar rtc_readonly watchdog_owners watchdog_permit watchdog_timeout watchdog_close
            trusted_paths lock_rename locale ledger_loss ledger_boundary ledger_approval ledger_limit
            mount_identity real_mount mount_failures clock_paths systemd_process service_witness
            frozen_ports eeprom_origin hardware_paths input_ownership v11_contract v11_root
            serial_exclusions modem_ports external_serial controlled_stages controlled_changes
            repair_evidence child_reaping modem_positions mixed_history incompatible_history)
        add_test(NAME hal.linux.${case} COMMAND edge_gateway_hal_linux_test ${case})
        set_tests_properties(hal.linux.${case} PROPERTIES LABELS hal TIMEOUT 30)
    endforeach()
    set_tests_properties(hal.linux.real_mount PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Windows 离线复核使用系统中已安装的 JSON Schema 校验器。
if(WIN32)
    find_program(HAL_POWERSHELL NAMES pwsh REQUIRED)
    add_test(NAME hal.schema_pairs COMMAND "${HAL_POWERSHELL}" -NoProfile
        -File "${CMAKE_CURRENT_SOURCE_DIR}/schema_test.ps1"
        -Executable "$<TARGET_FILE:edge_gateway_hal_test>"
        -Profiles "${CMAKE_CURRENT_SOURCE_DIR}/../../config/hardware")
    set_tests_properties(hal.schema_pairs PROPERTIES LABELS hal TIMEOUT 60)
endif()

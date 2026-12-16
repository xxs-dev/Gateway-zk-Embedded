add_executable(edge_gateway_hal_test
    main.cpp
    profile_test.cpp
    backend_test.cpp
    transport_test.cpp
    release_test.cpp
)
target_link_libraries(edge_gateway_hal_test PRIVATE edge_gateway_hal)
target_compile_definitions(edge_gateway_hal_test PRIVATE
    HAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    HAL_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/../../config/hardware"
)
foreach(case IN ITEMS
        drafts strict_json T01_identity T01_binding T01_aliases T03_direction T04_fd
        T03_readback T04_unmanaged T05_reserved T05_output T06_roles owners
        T01_assembly T01_snapshot lease_rollback lease_permissions T09a_time system_contracts
        T02a_first_reject T02b_recheck T12a_legacy T12b_board T12b_downgrade T12b_rollback
        T13a_standalone T13b_controlled T13c_markers T15b_ups)
    add_test(NAME hal.${case} COMMAND edge_gateway_hal_test ${case})
    set_tests_properties(hal.${case} PROPERTIES LABELS hal TIMEOUT 10)
endforeach()

add_executable(edge_gateway_hal_bridge_test main.cpp ../profile_test.cpp)
target_link_libraries(edge_gateway_hal_bridge_test PRIVATE edge_gateway util)
target_compile_definitions(edge_gateway_hal_bridge_test PRIVATE
    HAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/../fixtures"
    HAL_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/../../../config/hardware")
foreach(case IN ITEMS legacy startup serial can digital faults ota health)
    add_test(NAME hal.bridge.${case} COMMAND edge_gateway_hal_bridge_test ${case})
    set_tests_properties(hal.bridge.${case} PROPERTIES LABELS bridge TIMEOUT 30)
endforeach()

option(EDGE_GATEWAY_ENABLE_HAL_INTEGRATION "允许 Linux 业务显式选用 HAL" OFF)
if(EDGE_GATEWAY_ENABLE_HAL_INTEGRATION)
    if(NOT EDGE_GATEWAY_BUILD_HAL_PHASE0 OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "业务接入 HAL 需要 Linux 且开启 EDGE_GATEWAY_BUILD_HAL_PHASE0")
    endif()
    # 根目录稍后才定义业务库。延后挂接，避免改变关闭时的目标和链接顺序。
    function(edge_gateway_attach_hal)
        target_sources(edge_gateway PRIVATE
            src/hal/bridge/startup.cpp
            src/hal/bridge/serial.cpp
            src/hal/bridge/can.cpp
            src/hal/bridge/digital_io.cpp
            src/hal/bridge/downloads.cpp
            src/hal/bridge/ota_records.cpp
            src/hal/bridge/ota.cpp)
        target_link_libraries(edge_gateway PUBLIC edge_gateway_hal_linux)
        target_compile_definitions(edge_gateway PUBLIC EDGE_GATEWAY_ENABLE_HAL_INTEGRATION=1)
    endfunction()
    cmake_language(DEFER CALL edge_gateway_attach_hal)
    add_executable(HalOtaOwner src/hal/bridge/owner.cpp)
    target_link_libraries(HalOtaOwner PRIVATE edge_gateway)
endif()

find_package(Threads REQUIRED)
add_library(edge_gateway_hal STATIC
    src/hal/resources.cpp
    src/hal/contracts.cpp
    src/hal/admission.cpp
    src/hal/profile.cpp
    src/hal/validate.cpp
    src/hal/detect.cpp
    src/hal/assemble.cpp
    src/hal/release_gate.cpp
)
target_include_directories(edge_gateway_hal PUBLIC include)
target_compile_features(edge_gateway_hal PUBLIC cxx_std_17)
target_link_libraries(edge_gateway_hal PUBLIC Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(edge_gateway_hal_linux STATIC
        src/hal/linux/locks.cpp
        src/hal/linux/digest.cpp
        src/hal/linux/persistence.cpp
        src/hal/linux/hardware.cpp
        src/hal/linux/v11.cpp
        src/hal/linux/storage.cpp
        src/hal/linux/system.cpp
        src/hal/linux/device.cpp
        src/hal/linux/serial.cpp
        src/hal/linux/can.cpp
        src/hal/linux/can_controller.cpp
        src/hal/linux/digital_io.cpp
        src/hal/linux/rtc.cpp
        src/hal/linux/watchdog.cpp
    )
    target_link_libraries(edge_gateway_hal_linux PUBLIC edge_gateway_hal)
    add_executable(edge_gateway_hal_probe tools/hal_probe.cpp src/maintenance_v2/v2_json.cpp)
    target_link_libraries(edge_gateway_hal_probe PRIVATE edge_gateway_hal_linux)
endif()
if(BUILD_TESTING)
    add_subdirectory(tests/hal)
    if(EDGE_GATEWAY_ENABLE_HAL_INTEGRATION)
        add_subdirectory(tests/hal/bridge)
    endif()
endif()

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
        src/hal/linux/storage.cpp
        src/hal/linux/system.cpp
        src/hal/linux/device.cpp
        src/hal/linux/serial.cpp
        src/hal/linux/can.cpp
        src/hal/linux/digital_io.cpp
        src/hal/linux/rtc.cpp
        src/hal/linux/watchdog.cpp
    )
    target_link_libraries(edge_gateway_hal_linux PUBLIC edge_gateway_hal)
endif()
if(BUILD_TESTING)
    add_subdirectory(tests/hal)
endif()

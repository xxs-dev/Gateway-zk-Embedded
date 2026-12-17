#pragma once
#include "../linux/transport_fixture.hpp"
#include "edge_gateway/hal/linux/digital_io.hpp"
#include <linux/gpio.h>
#include <cstring>
namespace hal_test {
struct Chip final : IoOps {
    mutable std::vector<bool> levels;
    int fault = 0;
    mutable int output = -1;
    int openDevice(const std::string&, int flags, const Keys&) const override { return open("/dev/null", flags); }
    int control(int fd, unsigned long command, void* arg) const override {
        if (command == GPIO_GET_CHIPINFO_IOCTL) {
            auto& info = *static_cast<gpiochip_info*>(arg);
            std::strcpy(info.label, "mock-chip");
            info.lines = 16;
        } else if (command == GPIO_GET_LINEHANDLE_IOCTL) {
            auto& request = *static_cast<gpiohandle_request*>(arg);
            request.fd = dup(fd);
            if (request.flags == GPIOHANDLE_REQUEST_OUTPUT) {
                output = request.fd;
                levels.push_back(request.default_values[0]);
            }
        } else if (command == GPIOHANDLE_GET_LINE_VALUES_IOCTL) {
            if (fd == output && fault == 1) { errno = EIO; return -1; }
            static_cast<gpiohandle_data*>(arg)->values[0] = fd == output ? (levels.back() != (fault == 2)) : true;
        }
        else if (command == GPIOHANDLE_SET_LINE_VALUES_IOCTL) {
            CHECK(fd == output);
            levels.push_back(static_cast<gpiohandle_data*>(arg)->values[0]);
        } else CHECK(command == GPIO_GET_LINEINFO_IOCTL);
        return 0;
    }
};

}

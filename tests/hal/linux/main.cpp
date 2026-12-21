#include "peripherals.hpp"

namespace hal_test { Cases networkTests(); }

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    if (std::string(argv[1]) == "real_mount" && !std::getenv("HAL_TEST_MOUNT")) {
        std::cerr << "缺少隔离的真实挂载夹具，跳过此项并保留未验状态" << std::endl;
        return 77;
    }
    for (const auto& cases : {hal_test::networkTests(), hal_test::processTests(), hal_test::hardwareTests(), hal_test::systemTests(),
                              hal_test::serialCanTests(), hal_test::reopenTests(), hal_test::digitalTests(), hal_test::timerTests()}) {
        if (!cases.count(argv[1])) continue;
        cases.at(argv[1])();
        return 0;
    }
    return 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
}

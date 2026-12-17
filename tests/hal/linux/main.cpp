#include "common.hpp"

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    for (const auto& cases : {hal_test::processTests(), hal_test::hardwareTests(), hal_test::systemTests()}) {
        if (!cases.count(argv[1])) continue;
        cases.at(argv[1])();
        return 0;
    }
    return 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
}

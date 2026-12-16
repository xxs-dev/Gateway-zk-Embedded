#include "test.hpp"

#include <iostream>

int main(int argc, char** argv) {
    try {
        CHECK(argc == 2);
        auto cases = hal_test::profileTests();
        cases.merge(hal_test::backendTests());
        cases.merge(hal_test::transportTests());
        cases.merge(hal_test::releaseTests());
        cases.at(argv[1])();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

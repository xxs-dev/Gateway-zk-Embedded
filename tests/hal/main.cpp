#include "deployment_fixture.hpp"
#include <sstream>

#include <iostream>

int main(int argc, char** argv) {
    try {
        CHECK(argc == 2);
        if (std::string(argv[1]) == "--profile") {
            std::ostringstream input;
            input << std::cin.rdbuf();
            auto parsed = hal_test::parseProfile(input.str(), hal_test::ValidationMode::Draft);
            std::cout << (parsed ? "accept" : "reject");
            return 0;
        }
        auto cases = hal_test::profileTests();
        cases.merge(hal_test::backendTests());
        cases.merge(hal_test::transportTests());
        cases.merge(hal_test::releaseTests());
        cases.merge(hal_test::admissionTests());
        cases.merge(hal_test::wiringTests());
        cases.at(argv[1])();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

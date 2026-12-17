#pragma once

#include "../deployment_fixture.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace hal_test {
namespace fs = std::filesystem;

struct Temporary {
    fs::path path;
    Temporary() {
        auto pattern = (fs::temp_directory_path() / "hal-XXXXXX").string();
        CHECK(mkdtemp(pattern.data()));
        path = pattern;
    }
    ~Temporary() {
        std::error_code error;
        fs::remove_all(path, error);
    }
    Temporary(const Temporary&) = delete;
};

inline void put(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output << bytes;
    output.close();
    CHECK(output);
}

inline std::string get(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    CHECK(input);
    return {std::istreambuf_iterator<char>(input), {}};
}

Cases processTests();
Cases hardwareTests();
Cases systemTests();
}

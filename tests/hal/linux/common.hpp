#pragma once

#include "../deployment_fixture.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <locale>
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

struct GroupedLocale {
    struct Thousands : std::numpunct<char> {
        char do_thousands_sep() const override { return ','; }
        std::string do_grouping() const override { return "\3"; }
    };
    std::locale original = std::locale::global(std::locale(std::locale::classic(), new Thousands));
    ~GroupedLocale() { std::locale::global(original); }
};

template<class F>
void rejects(F operation) {
    bool rejected = false;
    try { operation(); } catch (const std::runtime_error&) { rejected = true; }
    CHECK(rejected);
}

void failNextAllocation();
extern std::function<void()> beforeAttributeOpen;
extern int failMountRead, forkCalls, killCalls;
extern bool collectChild, collectOnFailure;
extern bool failSync, failOutput, failMountContents;
Cases processTests();
Cases hardwareTests();
Cases systemTests();
}

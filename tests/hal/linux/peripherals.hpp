#pragma once

#include "common.hpp"
#include "../resources_fixture.hpp"
#include "../../../src/hal/linux/file.hpp"
#include <sys/sysmacros.h>
#include <atomic>

namespace hal_test {
using linux_detail::File;

inline std::string deviceKey(int descriptor) {
    struct stat info{};
    CHECK(!fstat(descriptor, &info) && S_ISCHR(info.st_mode));
    return "dev:" + std::to_string(major(info.st_rdev)) + ":" + std::to_string(minor(info.st_rdev));
}

struct Rig : Startup {
    Profile& profile = record.profile;

    Rig() {
        plan.optional.clear();
        manager->revision = 1;
        manager->actions = {Action::Output, Action::FeedWatchdog, Action::Transmit, Action::Configure,
                            Action::RestoreClock};
    }
    void v11() {
        profile.board.carrierRevision = "V1.1";
        manager->board = binding.board = profile.board;
        evidence.manufacturer = profile.board;
        profile.digital.clear();
    }
    Result<Assembly> assembleOne(const std::string& terminal, BackendKind kind, Keys keys,
                                 std::shared_ptr<ResourceBackend> backend) {
        manager->positions[terminal] = std::move(keys);
        registry[kind] = std::move(backend);
        plan.required = plan.installed = plan.authorized = {terminal};
        return reload();
    }
    Lease take(const std::string& name, BackendKind kind, Keys keys, std::shared_ptr<ResourceBackend> backend) {
        auto assembly = assembleOne(name, kind, std::move(keys), std::move(backend));
        if (!assembly) throw std::runtime_error(assembly.error().reason + " " + assembly.error().resource);
        return std::move(assembly.value().leases.at(name));
    }
    WritePermit permit(Lease& lease, Action action) {
        return lease.request(action, state->time + 2s).value();
    }
};

extern int failClose, shortWrite, lateDrain, alternateDiscipline;
extern std::function<void()> afterShortWrite, beforeValueLock;
extern int levelWrites;
extern std::atomic<bool> enteredPoll;
Cases serialCanTests();
Cases reopenTests();
Cases digitalTests();
Cases timerTests();
}

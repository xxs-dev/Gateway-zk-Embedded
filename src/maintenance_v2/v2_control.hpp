#pragma once

#include <cmath>
#include <limits>

#include "edge_gateway/dio_command_executor.hpp"
#include "edge_gateway/system_monitor_direct_maintenance_bridge.hpp"
#include "edge_gateway/writeback_outcome.hpp"
#include "v2_files.hpp"
#include "v2_json.hpp"

namespace edge_gateway {
namespace maintenance_v2 {

// The feedback may be a separate contact, including one with inverted polarity.
inline double controlReadback(const PointStoreRouter& router, const PointStoreRoute& route,
                              std::int64_t writeStartMs, double& expected) {
    auto index = route.index;
    const auto& write = route.write;
    const auto& meter = write.dlt645;
    if (write.verifyIndex) {
        index = write.verifyIndex;
        PointDefinition point;
        point.write = write;
        expected = dioExpectedFeedback(point, expected);
    } else if (meter.verifyIndex || !meter.verifyPointCode.empty()) {
        index = meter.verifyIndex;
        if (!index) {
            for (const auto& entry : router.routes()) {
                const auto& candidate = entry.second;
                if (candidate.machineCode == route.machineCode && candidate.meterCode == route.meterCode &&
                    candidate.pointCode == meter.verifyPointCode) {
                    index = candidate.index;
                    break;
                }
            }
        }
        if (meter.verifyValue) expected = *meter.verifyValue;
    }
    const auto now = nowMs();
    const auto sample = router.getLatestByIndex(index, now);
    if (!sample || sample->quality <= 0 || sample->stale || sample->sourceStale || sample->ts < writeStartMs ||
        (sample->expireAt > 0 && sample->expireAt <= now)) return std::numeric_limits<double>::quiet_NaN();
    return sample->value;
}

inline std::string appendControlReceipt(Writer& results, const PointStoreRouter& router,
                                        const PendingWriteCommand& command, const CommandSubmitResult& submit,
                                        int waitMs) {
    auto receipt = submit.writeback;
    if (submit.accepted && (!receipt || isUnconfirmedWriteback(*receipt))) {
        // A replay must wait on the original reservation, never submit another command.
        const auto final = system_monitor_direct_maintenance::bridge::waitForWriteback(
            router, submit.route, command.cmdId, command.acceptedAt, waitMs);
        if (final) receipt = final;
    }
    const auto start = receipt && receipt->startedAt > 0 ? receipt->startedAt : command.acceptedAt;
    double expected = command.value;
    const double readback = submit.accepted ? controlReadback(router, submit.route, start, expected)
                                            : std::numeric_limits<double>::quiet_NaN();
    std::string outcome = "failed";
    if (submit.accepted) {
        if (!receipt || std::string(writebackOutcome(*receipt)) == "unknown") {
            outcome = "unconfirmed";
        } else if (receipt->success && receipt->stage == kWritebackSubmittedStage) {
            outcome = "submitted";
        } else if (receipt->success) {
            const bool confirmed = receipt->stage == "local-parameter-committed" ||
                (receipt->stage == kWritebackSucceededStage && receipt->verifyPassed);
            outcome = confirmed && std::fabs(readback - expected) <= 1e-9 ? "verified" : "unconfirmed";
        }
    }
    const bool verified = outcome == "verified";
    const std::string message = !submit.accepted ? submit.message : !receipt ? "writeback result timeout" : receipt->message;
    results.fieldBool("accepted", verified).field("outcome", outcome).fieldBool("verifyPassed", verified);
    if (verified) {
        results.fieldNum("adoptedValue", command.value);
    } else {
        results.key("adoptedValue").null().field("rejectReason", outcome == "submitted" ? "submitted without device feedback" :
            outcome == "unconfirmed" ? "write not confirmed; read back before resending" : message);
    }
    results.field("stage", !submit.accepted ? "rejected" : receipt ? receipt->stage : kWritebackTimeoutStage)
        .field("message", message)
        .fieldInt("writebackTs", receipt ? (receipt->completedAt > 0 ? receipt->completedAt : nowMs()) : 0)
        .fieldNum("readback", readback);
    return outcome;
}

}  // namespace maintenance_v2
}  // namespace edge_gateway

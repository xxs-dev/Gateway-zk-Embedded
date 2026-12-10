#pragma once

#include <algorithm>
#include <cmath>
#include <string>

namespace edge_gateway {

// Both the CAN executor and maintenance compare engineering values, not encoded bus words.
inline double canSignalStep(const std::string& dataType, double scale) {
    return dataType == "float32" || dataType == "float64" ? 0.0 : std::abs(scale);
}

inline double canFeedbackTolerance(double writeStep, double readStep) {
    return std::max(writeStep, readStep) / 2.0 + 1e-6;
}

}  // namespace edge_gateway

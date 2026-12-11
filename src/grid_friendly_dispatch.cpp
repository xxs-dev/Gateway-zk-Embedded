#include "grid_friendly_dispatch_kernel.hpp"
namespace edge_gateway {
std::vector<double> allocatePowerByCapacity(double total, const std::vector<double>& caps, const std::vector<double>& weights) {
    return dispatch_detail::allocatePowerByCapacity<DispatchVector>(total, caps, weights);
}
std::vector<double> allocatePowerWithMinimum(double total, const std::vector<double>& caps, const std::vector<double>& minimums, const std::vector<double>& weights) {
    return dispatch_detail::allocatePowerWithMinimum<DispatchVector>(total, caps, minimums, weights);
}
TieredPowerDispatchOutput dispatchTieredPower(const TieredPowerDispatchInput& input) {
    return dispatch_detail::dispatchTieredPower(input);
}
} // namespace edge_gateway

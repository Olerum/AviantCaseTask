#include "param_update.h"
#include "src_shared/snapshot_utils.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

// ##################################################
// ############### Local Parse Helpers    ############
// ##################################################

// --------------------------------------------------------------------
// ---------------------- LOCAL FUNCTIONS & MORE ----------------------
// --------------------------------------------------------------------

namespace {

constexpr double kFloatDiffEps = 1e-3;
constexpr double kIntParseEps = 1e-6;

bool should_block_param_update(
    const std::string& name,
    const std::unordered_set<std::string>& dangerous_params)
{   
    // ----------- Ignore/block functionality intentionally disabled -----------
    (void)name;
    (void)dangerous_params;
    return false;
}

bool try_parse_int_from_string(const std::string& value, int64_t& out)
{
    try {
        size_t idx = 0;
        const int64_t parsed = std::stoll(value, &idx, 10);
        if (idx == value.size()) {
            out = parsed;
            return true;
        }
    } catch (...) {
    }

    try {
        size_t idx = 0;
        const double as_double = std::stod(value, &idx);
        if (idx != value.size()) {
            return false;
        }
        const double rounded = std::round(as_double);
        if (std::fabs(as_double - rounded) > kIntParseEps) {
            return false;
        }
        out = static_cast<int64_t>(rounded);
        return true;
    } catch (...) {
        return false;
    }
}

bool try_parse_float_from_string(const std::string& value, double& out)
{
    try {
        size_t idx = 0;
        const double parsed = std::stod(value, &idx);
        if (idx != value.size()) {
            return false;
        }
        out = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

} // end local namespace


// --------------------------------------------------------------
// ---------------------- PUBLIC FUNCTIONS ----------------------
// --------------------------------------------------------------

// ##################################################
// ############### Public Apply API       ############
// ##################################################


bool initialize_last_applied_params(mavsdk::Param& param, AppliedParamMap& out_last_applied)
{
    // ----------- Public API: initialize baseline from live vehicle -----------
    out_last_applied.clear();
    const auto all = param.get_all_params();
    out_last_applied.reserve(all.int_params.size() + all.float_params.size());

    for (const auto& p : all.int_params) {
        out_last_applied[p.name] = AppliedParamValue{'I', p.value, 0.0};
    }
    for (const auto& p : all.float_params) {
        out_last_applied[p.name] = AppliedParamValue{'F', 0, p.value};
    }
    return true;
}

ApplyResult apply_snapshot_diffs(
    mavsdk::Param& param,
    const std::vector<SnapshotParam>& snapshot_params,
    const std::unordered_set<std::string>& reboot_params,
    const std::unordered_set<std::string>& dangerous_params,
    AppliedParamMap& last_applied)
{
    // ----------- Public API: apply snapshot differences only -----------
    ApplyResult result{};
    constexpr double eps = 1e-3;

    for (const auto& p : snapshot_params) {
        if (should_block_param_update(p.name, dangerous_params)) {
            ++result.skipped_ignored;
            result.ignored_names.push_back(p.name);
            continue;
        }

        const auto it = last_applied.find(p.name);
        if (it == last_applied.end()) {
            ++result.skipped_not_found;
            result.not_matched_names.push_back(p.name);
            continue;
        }

        const char live_type = it->second.type;

        if (live_type == 'I') {
            int64_t wanted = 0;
            if (!try_parse_int_from_string(p.value, wanted)) {
                ++result.skipped_type;
                result.type_mismatch_names.push_back(p.name);
                continue;
            }

            if (it != last_applied.end() && it->second.type == 'I' && it->second.int_value == wanted) {
                ++result.unchanged;
                result.unchanged_names.push_back(p.name);
                continue;
            }

            const auto set_res = param.set_param_int(p.name, static_cast<int32_t>(wanted));
            if (set_res == mavsdk::Param::Result::Success) {
                last_applied[p.name] = AppliedParamValue{'I', wanted, 0.0};
                ++result.changed;
                result.changed_names.push_back(p.name);
                if (reboot_params.find(p.name) != reboot_params.end()) {
                    result.requires_reboot = true;
                }
            } else if (set_res == mavsdk::Param::Result::WrongType) {
                ++result.skipped_type;
                result.type_mismatch_names.push_back(p.name);
            } else {
                ++result.failed;
                result.failed_names.push_back(p.name);
                std::cerr << "Failed int set for " << p.name << " -> " << set_res << '\n';
            }
            continue;
        }

        if (live_type == 'F') {
            double wanted = 0.0;
            if (!try_parse_float_from_string(p.value, wanted)) {
                ++result.skipped_type;
                result.type_mismatch_names.push_back(p.name);
                continue;
            }

            if (it != last_applied.end() && it->second.type == 'F' && std::fabs(it->second.float_value - wanted) <= eps) {
                ++result.unchanged;
                result.unchanged_names.push_back(p.name);
                continue;
            }

            const auto set_res = param.set_param_float(p.name, static_cast<float>(wanted));
            if (set_res == mavsdk::Param::Result::Success) {
                last_applied[p.name] = AppliedParamValue{'F', 0, wanted};
                ++result.changed;
                result.changed_names.push_back(p.name);
                if (reboot_params.find(p.name) != reboot_params.end()) {
                    result.requires_reboot = true;
                }
            } else if (set_res == mavsdk::Param::Result::WrongType) {
                ++result.skipped_type;
                result.type_mismatch_names.push_back(p.name);
            } else {
                ++result.failed;
                result.failed_names.push_back(p.name);
                std::cerr << "Failed float set for " << p.name << " -> " << set_res << '\n';
            }
            continue;
        }

        // Unknown live type in baseline map.
        ++result.skipped_type;
        result.type_mismatch_names.push_back(p.name);
    }

    return result;
}

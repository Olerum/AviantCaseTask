#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <mavsdk/plugins/param/param.h>

struct ParamInputRow {
    std::string name;
    std::string csv_value;
    char type{}; // 'I' for int (type 6), 'F' for float (type 9)
};

struct SnapshotParam;

struct AppliedParamValue {
    char type{};
    int64_t int_value{};
    double float_value{};
};

using AppliedParamMap = std::unordered_map<std::string, AppliedParamValue>;

struct ApplyResult {
    int changed{0};
    int unchanged{0};
    int skipped_ignored{0};
    int skipped_not_found{0};
    int skipped_type{0};
    int failed{0};
    bool requires_reboot{false};
    std::vector<std::string> changed_names;
    std::vector<std::string> unchanged_names;
    std::vector<std::string> ignored_names;
    std::vector<std::string> not_matched_names;
    std::vector<std::string> type_mismatch_names;
    std::vector<std::string> failed_names;
};

bool initialize_last_applied_params(mavsdk::Param& param, AppliedParamMap& out_last_applied);

ApplyResult apply_snapshot_diffs(
    mavsdk::Param& param,
    const std::vector<SnapshotParam>& snapshot_params,
    const std::unordered_set<std::string>& reboot_params,
    const std::unordered_set<std::string>& dangerous_params,
    AppliedParamMap& last_applied);

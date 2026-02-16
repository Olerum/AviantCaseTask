#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "src_controller/param_update.h"

struct SnapshotParam {
    std::string name;
    std::string type;
    std::string value;
};

struct ParamsSnapshot {
    int64_t version_ms{};
    std::string hash;
    std::vector<SnapshotParam> params;
};

int64_t unix_epoch_ms_now();

std::vector<SnapshotParam> to_snapshot_params(const std::vector<ParamInputRow>& rows);

std::string canonical_snapshot_payload(const std::vector<SnapshotParam>& params);

std::string build_snapshot_json(
    int64_t version_ms,
    const std::string& hash,
    const std::vector<SnapshotParam>& params);

bool atomic_write_file(const std::string& final_path, const std::string& content);

bool read_file_to_string(const std::string& path, std::string& out);

bool parse_snapshot_json(const std::string& json, ParamsSnapshot& snapshot, std::string& error_msg);

std::string compute_snapshot_hash_from_params(const std::vector<SnapshotParam>& params);

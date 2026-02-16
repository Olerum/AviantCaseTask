#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class Sync10sState {
    Synced,
    Failed,
    NotApplicable,
};

struct SyncRow {
    std::string name;
    std::string px4_value;
    std::string web_value;
    bool in_web{false};
    bool in_px4{false};
    bool same_value_now{false};
    Sync10sState sync10s_state{Sync10sState::NotApplicable};
    int64_t lag_ms{-1};
    int64_t active_age_ms{-1};
    int64_t first_sync_active_ms{-1};
    int matched_web_lag_s{-1};
};

struct SyncSummary {
    int total_web_params{0};
    int total_px4_params{0};
    int total_rows{0};
    int synced_10s_count{0};
    int failed_10s_count{0};
};

class ParamSyncMonitor {
public:
    static constexpr int64_t kDeadlineMs = 10'000;

    void set_tracked_names(const std::unordered_set<std::string>& names);

    void update_sync_candidates_from_breakdown(
        const std::unordered_set<std::string>& names,
        int64_t snapshot_version_ms,
        int64_t set_success_epoch_ms);

    SyncSummary evaluate(
        bool requirement_active,
        int64_t now_ms,
        std::vector<SyncRow>& all_rows);

private:
    struct WatchState {
        int64_t obligation_change_ms{-1};
        int64_t first_sync_ms{-1};
        bool synced_for_latest{false};
        int64_t last_breakdown_snapshot_ms{-1};
        int64_t grace_until_ms{-1};
    };

    std::unordered_map<std::string, WatchState> _watch_by_name{};
};

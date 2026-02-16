#include "src_tester/param_sync_monitor.h"

#include <algorithm>

// ##################################################
// ############### Track-Set Management #############
// ##################################################

void ParamSyncMonitor::set_tracked_names(const std::unordered_set<std::string>& names)
{
    // ----------- Drop removed parameter trackers -----------
    for (auto it = _watch_by_name.begin(); it != _watch_by_name.end();) {
        if (names.find(it->first) == names.end()) {
            it = _watch_by_name.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& name : names) {
        _watch_by_name.emplace(name, WatchState{});
    }
}

// ##################################################
// ############### Breakdown Ingestion    ############
// ##################################################

void ParamSyncMonitor::update_sync_candidates_from_breakdown(
    const std::unordered_set<std::string>& names,
    int64_t snapshot_version_ms,
    int64_t set_success_epoch_ms)
{
    for (const auto& name : names) {
        auto [it, inserted] = _watch_by_name.emplace(name, WatchState{});
        WatchState& watch = it->second;

        const bool snapshot_advanced = inserted || snapshot_version_ms > watch.last_breakdown_snapshot_ms;
        const bool had_valid_sync = watch.synced_for_latest && watch.first_sync_ms >= 0;

        if (snapshot_advanced) {
            watch.obligation_change_ms = snapshot_version_ms;
            watch.first_sync_ms = -1;
            watch.synced_for_latest = false;
            watch.grace_until_ms = had_valid_sync ? (snapshot_version_ms + kDeadlineMs) : -1;
            watch.last_breakdown_snapshot_ms = snapshot_version_ms;
        }

        if (watch.obligation_change_ms >= 0 && set_success_epoch_ms >= watch.obligation_change_ms) {
            watch.first_sync_ms = set_success_epoch_ms;
            watch.synced_for_latest = true;
            watch.grace_until_ms = -1;
        }
    }
}

// ##################################################
// ############### Requirement Evaluation ############
// ##################################################

SyncSummary ParamSyncMonitor::evaluate(
    bool requirement_active,
    int64_t now_ms,
    std::vector<SyncRow>& all_rows)
{
    all_rows.clear();

    SyncSummary summary{};
    summary.total_web_params = static_cast<int>(_watch_by_name.size());
    summary.total_px4_params = 0;

    for (auto& [name, watch] : _watch_by_name) {
        const int64_t active_age_ms =
            watch.obligation_change_ms >= 0 ? std::max<int64_t>(0, now_ms - watch.obligation_change_ms) : -1;

        int64_t lag_ms = -1;
        int matched_web_lag_s = -1;
        Sync10sState state = Sync10sState::NotApplicable;

        if (requirement_active) {
            if (watch.synced_for_latest && watch.first_sync_ms >= 0 && watch.obligation_change_ms >= 0) {
                const int64_t proof_lag_ms = watch.first_sync_ms - watch.obligation_change_ms;
                if (proof_lag_ms >= 0) {
                    lag_ms = proof_lag_ms;
                    matched_web_lag_s = static_cast<int>((proof_lag_ms + 500) / 1000);
                    state = (proof_lag_ms <= kDeadlineMs)
                                ? Sync10sState::Synced
                                : Sync10sState::Failed;
                } else {
                    state = Sync10sState::Failed;
                }
            } else if (watch.grace_until_ms > 0 && now_ms <= watch.grace_until_ms && watch.obligation_change_ms >= 0) {
                lag_ms = active_age_ms;
                matched_web_lag_s = static_cast<int>((active_age_ms + 500) / 1000);
                state = Sync10sState::Synced;
            } else if (watch.obligation_change_ms >= 0) {
                lag_ms = active_age_ms;
                matched_web_lag_s = static_cast<int>((active_age_ms + 500) / 1000);
                state = Sync10sState::Failed;
            } else {
                state = Sync10sState::Failed;
            }
        }

        all_rows.push_back(SyncRow{
            name,
            "--",
            "--",
            true,
            true,
            false,
            state,
            lag_ms,
            active_age_ms,
            watch.first_sync_ms,
            matched_web_lag_s,
        });

        if (state == Sync10sState::Synced) {
            ++summary.synced_10s_count;
        } else if (state == Sync10sState::Failed) {
            ++summary.failed_10s_count;
        }
    }

    summary.total_rows = static_cast<int>(all_rows.size());

    auto by_name = [](const SyncRow& a, const SyncRow& b) { return a.name < b.name; };
    std::sort(all_rows.begin(), all_rows.end(), by_name);

    return summary;
}

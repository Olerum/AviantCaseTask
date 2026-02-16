#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <deque>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

#include <mavsdk/mavsdk.h>
#include <mavsdk/plugins/mavlink_passthrough/mavlink_passthrough.h>
#include <mavsdk/plugins/param/param.h>
#include <mavsdk/plugins/telemetry/telemetry.h>

#include "src_controller/param_update.h"
#include "src_shared/snapshot_utils.h"

using namespace mavsdk;

namespace {

constexpr auto kLoopTick = std::chrono::milliseconds(50);
constexpr auto kInitializationFreshSnapshotMaxAge = std::chrono::seconds(3);
constexpr auto kSnapshotPollInterval = std::chrono::milliseconds(100);
constexpr auto kApplyMinGap = std::chrono::milliseconds(250);
constexpr auto kApplyBackoffMax = std::chrono::seconds(3);
constexpr auto kReconcileIntervalOnGround = std::chrono::seconds(4);
constexpr auto kReconcileIntervalArmed = std::chrono::seconds(30);
constexpr const char* kSnapshotPath = "./shared/params_snapshot.json";
constexpr const char* kUpdateBreakdownPath = "data/parameter_update_breakdown.json";
constexpr const char* kNonMatchedCachePath = "data/non_matched_params_cache.txt";
constexpr uint8_t kQgcStatusSeverity = MAV_SEVERITY_WARNING;

std::string now_local_time_hhmmss()
{
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm_local{};
    localtime_r(&t, &tm_local);

    std::ostringstream oss;
    oss << std::setw(2) << std::setfill('0') << tm_local.tm_hour << ':'
        << std::setw(2) << std::setfill('0') << tm_local.tm_min << ':'
        << std::setw(2) << std::setfill('0') << tm_local.tm_sec;
    return oss.str();
}

std::string json_escape(const std::string& in)
{
    std::string out;
    out.reserve(in.size() + 8);

    for (char c : in) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out.push_back(c);
            break;
        }
    }

    return out;
}

void write_json_string_array(std::ofstream& out, const std::vector<std::string>& values)
{
    out << '[';
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out << ',';
        }
        out << '"' << json_escape(values[i]) << '"';
    }
    out << ']';
}

std::vector<std::string> sorted_param_names_from_map(const AppliedParamMap& values)
{
    std::vector<std::string> names;
    names.reserve(values.size());

    for (const auto& [name, _] : values) {
        names.push_back(name);
    }

    std::sort(names.begin(), names.end());
    return names;
}

bool write_update_breakdown_json(
    const std::string& output_path,
    int64_t snapshot_version_ms,
    int64_t set_success_epoch_ms,
    const std::string& snapshot_hash,
    const std::vector<SnapshotParam>& snapshot_params,
    const AppliedParamMap& px4_params,
    const ApplyResult& result)
{
    std::filesystem::path p{output_path};
    if (!p.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    const std::filesystem::path target_path = p;
    const std::filesystem::path parent_dir =
        target_path.parent_path().empty() ? std::filesystem::current_path() : target_path.parent_path();
    const std::filesystem::path temp_path =
        parent_dir /
        (target_path.filename().string() + ".tmp." + std::to_string(::getpid()) + "." +
         std::to_string(unix_epoch_ms_now()));

    std::ofstream out{temp_path, std::ios::trunc};
    if (!out.is_open()) {
        std::cerr << "Failed to open temporary update breakdown JSON: " << temp_path.string() << '\n';
        return false;
    }

    out << "{\n";
    out << "  \"generated_at\":\"" << now_local_time_hhmmss() << "\",\n";
    out << "  \"snapshot_version_ms\":" << snapshot_version_ms << ",\n";
    out << "  \"set_success_epoch_ms\":" << set_success_epoch_ms << ",\n";
    out << "  \"snapshot_hash\":\"" << json_escape(snapshot_hash) << "\",\n";
    out << "  \"total_snapshot_params\":" << snapshot_params.size() << ",\n";
    out << "  \"total_px4_params\":" << px4_params.size() << ",\n";
    out << "  \"counts\":{\n";
    out << "    \"changed\":" << result.changed << ",\n";
    out << "    \"unchanged\":" << result.unchanged << ",\n";
    out << "    \"not_matched\":" << result.skipped_not_found << ",\n";
    out << "    \"ignored\":" << result.skipped_ignored << ",\n";
    out << "    \"type_mismatch\":" << result.skipped_type << ",\n";
    out << "    \"failed\":" << result.failed << "\n";
    out << "  },\n";
    out << "  \"changed\":";
    write_json_string_array(out, result.changed_names);
    out << ",\n";
    out << "  \"unchanged\":";
    write_json_string_array(out, result.unchanged_names);
    out << ",\n";
    out << "  \"not_matched\":";
    write_json_string_array(out, result.not_matched_names);
    out << ",\n";
    out << "  \"ignored\":";
    write_json_string_array(out, result.ignored_names);
    out << ",\n";
    out << "  \"type_mismatch\":";
    write_json_string_array(out, result.type_mismatch_names);
    out << ",\n";
    out << "  \"failed\":";
    write_json_string_array(out, result.failed_names);
    out << ",\n";
    out << "  \"px4_param_names\":";
    write_json_string_array(out, sorted_param_names_from_map(px4_params));
    out << "\n";
    out << "}\n";

    out.flush();
    if (!out.good()) {
        std::cerr << "Failed to flush temporary update breakdown JSON: " << temp_path.string() << '\n';
        std::error_code remove_ec;
        std::filesystem::remove(temp_path, remove_ec);
        return false;
    }
    out.close();

    std::error_code rename_ec;
    std::filesystem::rename(temp_path, target_path, rename_ec);
    if (rename_ec) {
        std::error_code remove_target_ec;
        std::filesystem::remove(target_path, remove_target_ec);

        rename_ec.clear();
        std::filesystem::rename(temp_path, target_path, rename_ec);
        if (rename_ec) {
            std::cerr << "Failed to atomically replace update breakdown JSON: "
                      << rename_ec.message() << '\n';
            std::error_code remove_tmp_ec;
            std::filesystem::remove(temp_path, remove_tmp_ec);
            return false;
        }
    }

    return true;
}

bool try_parse_int64_relaxed(const std::string& value, int64_t& out)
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
        const double parsed = std::stod(value, &idx);
        if (idx != value.size()) {
            return false;
        }

        const double rounded = std::round(parsed);
        if (std::fabs(parsed - rounded) > 1e-6) {
            return false;
        }

        out = static_cast<int64_t>(rounded);
        return true;
    } catch (...) {
        return false;
    }
}

bool try_parse_double_strict(const std::string& value, double& out)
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

std::string build_param_update_summary_for_qgc(
    Param& param,
    const std::vector<SnapshotParam>& snapshot_params,
    const ApplyResult& result,
    const std::string& snapshot_hash)
{
    (void)param;
    (void)snapshot_params;
    (void)snapshot_hash;

    if (result.changed <= 0) {
        return {};
    }

    return "Update: " + std::to_string(result.changed) + "changed.";
}

void usage(const std::string& bin_name)
{
    // ----------- Printing CLI usage help -----------
    std::cerr << "Usage: " << bin_name << " [--help]\n"
              << "Uses built-in MAVLink links:\n"
              << "  RX from PX4: udpin://0.0.0.0:14540\n"
              << "  TX to PX4:   udpout://127.0.0.1:14580\n";
}

bool send_statustext(
    MavlinkPassthrough& mavlink,
    const std::string& text,
    uint8_t severity = MAV_SEVERITY_NOTICE)
{
    // ----------- Sending MAVLink STATUSTEXT -----------
    const auto result = mavlink.queue_message([&text, severity](MavlinkAddress address, uint8_t channel) {
        mavlink_message_t message{};

        std::array<char, 50> payload{};
        const size_t n = std::min(payload.size() - 1, text.size());
        std::copy_n(text.data(), n, payload.data());

        mavlink_msg_statustext_pack_chan(
            address.system_id,
            address.component_id,
            channel,
            &message,
            severity,
            payload.data(),
            0,
            0);
        return message;
    });

    return result == MavlinkPassthrough::Result::Success;
}


bool wait_for_vehicle_ready(Telemetry& telemetry, std::chrono::seconds timeout)
{
    const auto start = std::chrono::steady_clock::now();

    while (true) {
        // We only need basic telemetry to enforce req (2) "do not change in air".
        // These calls will start returning meaningful values once telemetry is flowing.
        (void)telemetry.armed();
        (void)telemetry.in_air();

        // Heuristic: if we have received at least something plausible, call it ready.
        // relative_altitude_m is often 0 initially; just rely on time + no exceptions.
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2)) {
            return true;
        }

        if (std::chrono::steady_clock::now() - start > timeout) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}


bool load_snapshot_strict(ParamsSnapshot& out_snapshot, std::string& out_computed_hash)
{
    std::string json;
    if (!read_file_to_string(kSnapshotPath, json)) {
        return false;
    }

    std::string parse_error;
    if (!parse_snapshot_json(json, out_snapshot, parse_error)) {
        std::cerr << "Snapshot JSON invalid: " << parse_error << '\n';
        return false;
    }

    out_computed_hash = compute_snapshot_hash_from_params(out_snapshot.params);
    if (out_computed_hash != out_snapshot.hash) {
        std::cerr << "Snapshot hash mismatch: computed != json.hash\n";
        return false;
    }

    return true;
}

std::unordered_set<std::string> load_non_matched_cache_file(const std::string& cache_path)
{
    std::unordered_set<std::string> out;
    std::ifstream in{cache_path};
    if (!in.is_open()) {
        return out;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) {
            out.insert(line);
        }
    }

    std::cout << "[SYNC] Loaded non-matched cache entries: " << out.size()
              << " from " << cache_path << '\n';
    return out;
}

bool save_non_matched_cache_file(
    const std::string& cache_path,
    const std::unordered_set<std::string>& names)
{
    std::filesystem::path p{cache_path};
    if (!p.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    std::vector<std::string> sorted_names;
    sorted_names.reserve(names.size());
    for (const auto& n : names) {
        sorted_names.push_back(n);
    }
    std::sort(sorted_names.begin(), sorted_names.end());

    std::ostringstream oss;
    for (const auto& n : sorted_names) {
        oss << n << '\n';
    }

    if (!atomic_write_file(cache_path, oss.str())) {
        std::cerr << "[SYNC] Failed writing non-matched cache to " << cache_path << '\n';
        return false;
    }

    return true;
}

bool applied_values_equal(const AppliedParamValue& a, const AppliedParamValue& b)
{
    constexpr double kFloatEps = 1e-3;
    if (a.type != b.type) {
        return false;
    }
    if (a.type == 'I') {
        return a.int_value == b.int_value;
    }
    if (a.type == 'F') {
        return std::fabs(a.float_value - b.float_value) <= kFloatEps;
    }
    return false;
}

std::optional<char> parse_snapshot_param_type(const std::string& t)
{
    if (t == "I" || t == "i" || t == "6" || t == "int" || t == "INT") {
        return 'I';
    }
    if (t == "F" || t == "f" || t == "9" || t == "float" || t == "FLOAT") {
        return 'F';
    }
    return std::nullopt;
}

std::optional<AppliedParamValue> parse_snapshot_param_value(const SnapshotParam& p, const std::optional<char> preferred_type)
{
    if (preferred_type.has_value() && preferred_type.value() == 'I') {
        int64_t v = 0;
        if (try_parse_int64_relaxed(p.value, v)) {
            return AppliedParamValue{'I', v, 0.0};
        }
    }

    if (preferred_type.has_value() && preferred_type.value() == 'F') {
        double v = 0.0;
        if (try_parse_double_strict(p.value, v)) {
            return AppliedParamValue{'F', 0, v};
        }
    }

    const auto type_from_snapshot = parse_snapshot_param_type(p.type);
    if (type_from_snapshot.has_value()) {
        if (type_from_snapshot.value() == 'I') {
            int64_t v = 0;
            if (try_parse_int64_relaxed(p.value, v)) {
                return AppliedParamValue{'I', v, 0.0};
            }
            return std::nullopt;
        }

        double v = 0.0;
        if (try_parse_double_strict(p.value, v)) {
            return AppliedParamValue{'F', 0, v};
        }
        return std::nullopt;
    }

    int64_t maybe_i = 0;
    if (try_parse_int64_relaxed(p.value, maybe_i)) {
        return AppliedParamValue{'I', maybe_i, 0.0};
    }

    double maybe_f = 0.0;
    if (try_parse_double_strict(p.value, maybe_f)) {
        return AppliedParamValue{'F', 0, maybe_f};
    }

    return std::nullopt;
}

class PendingChangeQueue {
public:
    struct Item {
        AppliedParamValue desired{};
        int64_t latest_diff_epoch_ms{0};
    };

    void upsert(const std::string& name, const AppliedParamValue& desired, int64_t now_ms)
    {
        auto it = items_.find(name);
        if (it == items_.end()) {
            items_[name] = Item{desired, now_ms};
            if (queued_.insert(name).second) {
                order_.push_back(name);
            }
            return;
        }

        it->second.desired = desired;
        it->second.latest_diff_epoch_ms = now_ms;
    }

    void clear()
    {
        items_.clear();
        queued_.clear();
        order_.clear();
    }

    bool empty() const
    {
        return items_.empty();
    }

    size_t size() const
    {
        return items_.size();
    }

    int int_count() const
    {
        int count = 0;
        for (const auto& [_, item] : items_) {
            if (item.desired.type == 'I') {
                ++count;
            }
        }
        return count;
    }

    int float_count() const
    {
        int count = 0;
        for (const auto& [_, item] : items_) {
            if (item.desired.type == 'F') {
                ++count;
            }
        }
        return count;
    }

    int64_t latest_diff_epoch_ms() const
    {
        int64_t latest = -1;
        for (const auto& [_, item] : items_) {
            latest = std::max(latest, item.latest_diff_epoch_ms);
        }
        return latest;
    }

    std::vector<SnapshotParam> to_snapshot_params() const
    {
        std::vector<SnapshotParam> out;
        out.reserve(items_.size());

        for (const auto& name : order_) {
            const auto it = items_.find(name);
            if (it == items_.end()) {
                continue;
            }

            SnapshotParam p{};
            p.name = name;
            p.type = (it->second.desired.type == 'I') ? "I" : "F";
            if (it->second.desired.type == 'I') {
                p.value = std::to_string(it->second.desired.int_value);
            } else {
                std::ostringstream oss;
                oss << std::setprecision(9) << it->second.desired.float_value;
                p.value = oss.str();
            }
            out.push_back(std::move(p));
        }

        return out;
    }

private:
    std::unordered_map<std::string, Item> items_;
    std::unordered_set<std::string> queued_;
    std::deque<std::string> order_;
};

bool rebuild_needed_changes_from_cached(
    const ParamsSnapshot& snapshot,
    const AppliedParamMap& cached_map,
    const std::unordered_set<std::string>& non_matched_cache,
    PendingChangeQueue& queue,
    int& out_cycle_diff_count)
{
    out_cycle_diff_count = 0;
    queue.clear();

    const int64_t now_ms = unix_epoch_ms_now();

    for (const auto& p : snapshot.params) {
        if (non_matched_cache.find(p.name) != non_matched_cache.end()) {
            continue;
        }

        std::optional<char> preferred_type;
        const auto it_cached = cached_map.find(p.name);
        if (it_cached != cached_map.end()) {
            preferred_type = it_cached->second.type;
        }

        const auto desired = parse_snapshot_param_value(p, preferred_type);
        if (!desired.has_value()) {
            continue;
        }

        if (it_cached == cached_map.end() || !applied_values_equal(it_cached->second, desired.value())) {
            queue.upsert(p.name, desired.value(), now_ms);
            ++out_cycle_diff_count;
        }
    }

    return true;
}

ApplyResult apply_snapshot_direct(
    Param& param,
    const ParamsSnapshot& snapshot,
    const std::unordered_set<std::string>& dangerous_params,
    AppliedParamMap& io_live_map,
    std::unordered_set<std::string>& io_non_matched_cache,
    bool& out_non_matched_cache_changed)
{
    static const std::unordered_set<std::string> kNoSpecialHandlingParams;

    ApplyResult result =
        apply_snapshot_diffs(
            param,
            snapshot.params,
            kNoSpecialHandlingParams,
            dangerous_params,
            io_live_map);

    out_non_matched_cache_changed = false;

    for (const auto& n : result.not_matched_names) {
        if (io_non_matched_cache.insert(n).second) {
            out_non_matched_cache_changed = true;
        }
    }

    for (const auto& n : result.changed_names) {
        if (io_non_matched_cache.erase(n) > 0) {
            out_non_matched_cache_changed = true;
        }
    }

    for (const auto& n : result.unchanged_names) {
        if (io_non_matched_cache.erase(n) > 0) {
            out_non_matched_cache_changed = true;
        }
    }

    return result;
}

bool load_fresh_snapshot(
    ParamsSnapshot& out_snapshot,
    std::string& out_computed_hash,
    int64_t& out_age_ms)
{
    std::string json;
    if (!read_file_to_string(kSnapshotPath, json)) {
        return false;
    }

    std::string parse_error;
    if (!parse_snapshot_json(json, out_snapshot, parse_error)) {
        std::cerr << "Snapshot JSON invalid: " << parse_error << '\n';
        return false;
    }

    out_computed_hash = compute_snapshot_hash_from_params(out_snapshot.params);
    if (out_computed_hash != out_snapshot.hash) {
        std::cerr << "Snapshot hash mismatch: computed != json.hash\n";
        return false;
    }

    const int64_t now_ms = unix_epoch_ms_now();
    out_age_ms = now_ms - out_snapshot.version_ms;

    if (out_age_ms < 0) {
        return false;
    }

    const int64_t max_age_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(kInitializationFreshSnapshotMaxAge).count();
    return out_age_ms <= max_age_ms;
}

} // namespace




int main(int argc, char** argv)
{


    // ##################################################
    // ############### Initialization       ############# 
    // ##################################################

    // ----------- Optional help/usage check -----------
    if (argc > 1 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
        usage(argv[0]);
        return 0;
    }
    if (argc > 1) {
        std::cerr << "This binary now uses built-in MAVLink UDP addresses; no connection URL is required.\n";
        usage(argv[0]);
        return 1;
    }

    // ----------- Connecting to drone (built-in MAVLink endpoints) -----------
    Mavsdk mavsdk{Mavsdk::Configuration{ComponentType::CompanionComputer}};

    const auto rx_connection_result = mavsdk.add_any_connection("udpin://0.0.0.0:14540");
    if (rx_connection_result != ConnectionResult::Success) {
        std::cerr << "RX connection failed (udpin://0.0.0.0:14540): " << rx_connection_result << '\n';
        return 1;
    }

    const auto tx_connection_result = mavsdk.add_any_connection("udpout://127.0.0.1:14580");
    if (tx_connection_result != ConnectionResult::Success) {
        std::cerr << "TX connection failed (udpout://127.0.0.1:14580): " << tx_connection_result << '\n';
        return 1;
    }

    // ----------- Autopilot discovery -----------
    auto system = mavsdk.first_autopilot(5.0);
    if (!system.has_value()) {
        std::cerr << "Timed out waiting for system\n";
        return 1;
    }

    // ----------- Creating MAVSDK plugins -----------
    Param param{system.value()};
    Telemetry telemetry{system.value()};
    MavlinkPassthrough mavlink{system.value()};

    std::cout << "[SYS] Using autopilot-capable system: sysid="
              << static_cast<int>(system.value()->get_system_id())
              << ", has_autopilot=" << system.value()->has_autopilot() << '\n';

    telemetry.subscribe_status_text([](Telemetry::StatusText status_text) {
        std::cout << "[STATUSTEXT] type=" << static_cast<int>(status_text.type)
                  << ", text=" << status_text.text << '\n';
    });

    // ----------- Runtime baseline cache (initialized in INITIALIZATION state) -----------
    AppliedParamMap last_applied;

    const std::unordered_set<std::string> dangerous_params;
    std::unordered_set<std::string> non_matched_cache =
        load_non_matched_cache_file(kNonMatchedCachePath);

    std::string last_applied_snapshot_hash;
    PendingChangeQueue needed_changes_queue;
    int pending_diff_count = 0;

    auto last_snapshot_poll = std::chrono::steady_clock::now() - kSnapshotPollInterval;
    auto next_allowed_apply_time = std::chrono::steady_clock::now();
    auto next_reconcile_time = std::chrono::steady_clock::now();

    std::string last_seen_snapshot_hash;
    int64_t last_seen_snapshot_version_ms = -1;
    ParamsSnapshot latest_snapshot{};
    bool have_latest_snapshot = false;

    int consecutive_apply_failures = 0;

    // ----------- Initializing state machine runtime variables -----------
    auto last_loop_debug_print = std::chrono::steady_clock::now() - std::chrono::seconds(1);

    // ----------- Initializing debug counters -----------
    int successful_update_count = 0;
    int total_changed_params_applied = 0;

    int cycle_count = 0;




    // ##################################################
    // ############### Main Loop            ############# 
    // ##################################################


    // ----------- Running simplified ground-only state machine loop -----------
    enum class GroundState {
        INITIALIZATION,
        GROUND_WAIT,
        APPLY_PARAM_UPDATE,
        ARMED,
    };

    enum class UpdateState {
        IDLE,
        SNAPSHOT_CHANGED,
        QUEUED,
        READY_TO_APPLY,
        APPLYING,
        BACKOFF,
        RECONCILE,
    };

        auto ground_state_to_string = [](GroundState s) -> const char* {
            switch (s) {
            case GroundState::INITIALIZATION:
                return "INITIALIZATION";
            case GroundState::GROUND_WAIT:
                return "GROUND_WAIT";
            case GroundState::APPLY_PARAM_UPDATE:
                return "APPLY_PARAM_UPDATE";
            case GroundState::ARMED:
                return "ARMED";
            default:
                return "UNKNOWN";
            }
        };

        auto update_state_to_string = [](UpdateState s) -> const char* {
            switch (s) {
            case UpdateState::IDLE:
                return "IDLE";
            case UpdateState::SNAPSHOT_CHANGED:
                return "SNAPSHOT_CHANGED";
            case UpdateState::QUEUED:
                return "QUEUED";
            case UpdateState::READY_TO_APPLY:
                return "READY_TO_APPLY";
            case UpdateState::APPLYING:
                return "APPLYING";
            case UpdateState::BACKOFF:
                return "BACKOFF";
            case UpdateState::RECONCILE:
                return "RECONCILE";
            default:
                return "UNKNOWN";
            }
        };

        GroundState ground_state = GroundState::INITIALIZATION;
        UpdateState update_state = UpdateState::IDLE;
        while (true) {
            switch (ground_state) {
            case GroundState::INITIALIZATION:
            {
                // ----------- State: INITIALIZATION -----------
                static bool vehicle_ready = false;
                static bool baseline_ready = false;

                if (!vehicle_ready) {
                    if (!wait_for_vehicle_ready(telemetry, std::chrono::seconds(30))) {
                        std::cerr << "Vehicle health check timeout in INITIALIZATION\n";
                        break;
                    }
                    vehicle_ready = true;
                }

                if (!baseline_ready) {
                    if (!initialize_last_applied_params(param, last_applied)) {
                        std::cerr << "Failed to initialize baseline params in INITIALIZATION\n";
                        break;
                    }
                    baseline_ready = true;
                }

                if (telemetry.in_air() || telemetry.armed()) {
                    std::cout << "INITIALIZATION waiting: vehicle must be landed and disarmed\n";
                    break;
                }

                ParamsSnapshot snapshot;
                std::string computed_hash;
                int64_t age_ms = -1;
                if (!load_fresh_snapshot(snapshot, computed_hash, age_ms)) {
                    if (age_ms >= 0) {
                        std::cout << "INITIALIZATION waiting: snapshot too old (age_ms=" << age_ms
                                  << ", need <= "
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                                         kInitializationFreshSnapshotMaxAge)
                                         .count()
                                  << ")\n";
                    } else {
                        std::cout << "INITIALIZATION waiting: fresh snapshot not ready\n";
                    }
                    break;
                }

                bool cache_changed = false;
                const ApplyResult init_result =
                    apply_snapshot_direct(
                        param,
                        snapshot,
                        dangerous_params,
                        last_applied,
                        non_matched_cache,
                        cache_changed);

                if (cache_changed) {
                    (void)save_non_matched_cache_file(kNonMatchedCachePath, non_matched_cache);
                }

                const bool diagnostics_written =
                    write_update_breakdown_json(
                        kUpdateBreakdownPath,
                        snapshot.version_ms,
                        unix_epoch_ms_now(),
                        computed_hash,
                        snapshot.params,
                        last_applied,
                        init_result);
                if (!diagnostics_written) {
                    std::cerr << "Failed writing parameter diagnostics JSON to " << kUpdateBreakdownPath << '\n';
                }

                const bool init_ok =
                    (init_result.failed == 0) && (init_result.skipped_type == 0) &&
                    ((init_result.changed + init_result.unchanged) > 0);

                if (!init_ok) {
                    std::cerr << "INITIALIZATION apply failed/incomplete: changed=" << init_result.changed
                              << " unchanged=" << init_result.unchanged
                              << " type_mismatch=" << init_result.skipped_type
                              << " failed=" << init_result.failed << '\n';
                    break;
                }

                if (init_result.changed > 0) {
                    const std::string msg =
                        build_param_update_summary_for_qgc(param, snapshot.params, init_result, computed_hash);
                    if (!msg.empty()) {
                        const bool sent = send_statustext(mavlink, msg, kQgcStatusSeverity);
                        std::cout << "[QGC] Notification " << (sent ? "sent" : "failed") << ": " << msg << '\n';
                    }
                }

                last_applied_snapshot_hash = computed_hash;
                last_seen_snapshot_hash = computed_hash;
                last_seen_snapshot_version_ms = snapshot.version_ms;
                latest_snapshot = snapshot;
                have_latest_snapshot = true;
                ++successful_update_count;
                total_changed_params_applied += init_result.changed;
                ++cycle_count;
                next_allowed_apply_time = std::chrono::steady_clock::now() + kApplyMinGap;
                next_reconcile_time = std::chrono::steady_clock::now() + kReconcileIntervalOnGround;
                consecutive_apply_failures = 0;
                update_state = UpdateState::IDLE;

                std::cout << "[DEBUG] INITIALIZATION success: changed=" << init_result.changed
                          << ", unchanged=" << init_result.unchanged
                          << ", total_changed_applied=" << total_changed_params_applied << '\n';

                ground_state = GroundState::GROUND_WAIT;
                break;
            }

            case GroundState::GROUND_WAIT:
            {
                // ----------- State: GroundWait -----------
                const auto now = std::chrono::steady_clock::now();
                const bool on_ground = !telemetry.armed() && !telemetry.in_air();

                if (now - last_snapshot_poll >= kSnapshotPollInterval) {
                    last_snapshot_poll = now;
                    std::string computed_hash;
                    ParamsSnapshot polled_snapshot;
                    if (load_snapshot_strict(polled_snapshot, computed_hash)) {
                        const bool snapshot_changed =
                            (computed_hash != last_seen_snapshot_hash) ||
                            (polled_snapshot.version_ms != last_seen_snapshot_version_ms);
                        if (snapshot_changed) {
                            latest_snapshot = std::move(polled_snapshot);
                            have_latest_snapshot = true;
                            last_seen_snapshot_hash = computed_hash;
                            last_seen_snapshot_version_ms = latest_snapshot.version_ms;
                            update_state = UpdateState::SNAPSHOT_CHANGED;
                        }
                    }
                }

                if (telemetry.armed()) {
                    update_state = UpdateState::IDLE;
                    ground_state = GroundState::ARMED;
                    break;
                }

                if (now >= next_reconcile_time &&
                    update_state == UpdateState::IDLE &&
                    needed_changes_queue.empty()) {
                    update_state = UpdateState::RECONCILE;
                }

                switch (update_state) {
                case UpdateState::IDLE:
                    break;

                case UpdateState::SNAPSHOT_CHANGED:
                {
                    if (!have_latest_snapshot) {
                        update_state = UpdateState::IDLE;
                        break;
                    }

                    int cycle_diff_count = 0;
                    if (rebuild_needed_changes_from_cached(
                            latest_snapshot,
                            last_applied,
                            non_matched_cache,
                            needed_changes_queue,
                            cycle_diff_count)) {
                        pending_diff_count = static_cast<int>(needed_changes_queue.size());
                        if (cycle_diff_count > 0) {
                            std::cout << "[ACC] queued=" << cycle_diff_count
                                      << " pending_total=" << needed_changes_queue.size()
                                      << " ints=" << needed_changes_queue.int_count()
                                      << " floats=" << needed_changes_queue.float_count() << '\n';
                        }
                        if (!needed_changes_queue.empty() && on_ground && now >= next_allowed_apply_time) {
                            update_state = UpdateState::READY_TO_APPLY;
                        } else {
                            update_state = needed_changes_queue.empty() ? UpdateState::IDLE : UpdateState::QUEUED;
                        }
                    } else {
                        update_state = UpdateState::BACKOFF;
                    }
                    break;
                }

                case UpdateState::QUEUED:
                    if (needed_changes_queue.empty()) {
                        pending_diff_count = 0;
                        update_state = UpdateState::IDLE;
                    } else if (on_ground && now >= next_allowed_apply_time) {
                        update_state = UpdateState::READY_TO_APPLY;
                    }
                    break;

                case UpdateState::READY_TO_APPLY:
                    ground_state = GroundState::APPLY_PARAM_UPDATE;
                    update_state = UpdateState::APPLYING;
                    break;

                case UpdateState::APPLYING:
                    break;

                case UpdateState::BACKOFF:
                    if (now >= next_allowed_apply_time) {
                        update_state = have_latest_snapshot ? UpdateState::SNAPSHOT_CHANGED : UpdateState::IDLE;
                    }
                    break;

                case UpdateState::RECONCILE:
                {
                    if (on_ground) {
                        AppliedParamMap refreshed;
                        if (initialize_last_applied_params(param, refreshed)) {
                            last_applied.swap(refreshed);
                        }
                        next_reconcile_time = now + kReconcileIntervalOnGround;
                    } else {
                        next_reconcile_time = now + kReconcileIntervalArmed;
                    }

                    update_state = UpdateState::IDLE;
                    break;
                }
                }
                break;
            }

            case GroundState::APPLY_PARAM_UPDATE:
            {
                // ----------- State: ApplyParamUpdate -----------
                if (telemetry.in_air() || telemetry.armed()) {
                    ground_state = GroundState::GROUND_WAIT;
                    break;
                }

                if (needed_changes_queue.empty()) {
                    ground_state = GroundState::GROUND_WAIT;
                    break;
                }

                ParamsSnapshot apply_snapshot;
                apply_snapshot.version_ms = unix_epoch_ms_now();
                apply_snapshot.params = needed_changes_queue.to_snapshot_params();
                apply_snapshot.hash = compute_snapshot_hash_from_params(apply_snapshot.params);

                bool cache_changed = false;
                ApplyResult result =
                    apply_snapshot_direct(
                        param,
                        apply_snapshot,
                        dangerous_params,
                        last_applied,
                        non_matched_cache,
                        cache_changed);

                if (cache_changed) {
                    (void)save_non_matched_cache_file(kNonMatchedCachePath, non_matched_cache);
                }

                const bool diagnostics_written =
                    write_update_breakdown_json(
                        kUpdateBreakdownPath,
                        apply_snapshot.version_ms,
                        unix_epoch_ms_now(),
                        apply_snapshot.hash,
                        apply_snapshot.params,
                        last_applied,
                        result);
                if (!diagnostics_written) {
                    std::cerr << "Failed writing parameter diagnostics JSON to " << kUpdateBreakdownPath << '\n';
                }

                if (result.changed > 0) {
                    const std::string msg =
                        build_param_update_summary_for_qgc(param, apply_snapshot.params, result, apply_snapshot.hash);
                    if (!msg.empty()) {
                        const bool sent = send_statustext(mavlink, msg, kQgcStatusSeverity);
                        std::cout << "[QGC] Notification " << (sent ? "sent" : "failed") << ": " << msg << '\n';
                    }
                }

                std::cout << "Apply summary: changed=" << result.changed
                          << " unchanged=" << result.unchanged
                          << " not_matched=" << result.skipped_not_found
                          << " ignored=" << result.skipped_ignored
                          << " skipped_type=" << result.skipped_type
                          << " failed=" << result.failed << '\n';

                last_applied_snapshot_hash = apply_snapshot.hash;
                const auto now = std::chrono::steady_clock::now();
                const bool apply_ok = (result.failed == 0) && (result.skipped_type == 0);

                if (apply_ok) {
                    consecutive_apply_failures = 0;
                    next_allowed_apply_time = now + kApplyMinGap;
                    needed_changes_queue.clear();
                    pending_diff_count = 0;
                    update_state = have_latest_snapshot ? UpdateState::SNAPSHOT_CHANGED : UpdateState::IDLE;
                } else {
                    ++consecutive_apply_failures;
                    int backoff_factor = (1 << std::min(consecutive_apply_failures, 4));
                    auto backoff = kApplyMinGap * backoff_factor;
                    if (backoff > kApplyBackoffMax) {
                        backoff = kApplyBackoffMax;
                    }
                    next_allowed_apply_time = now + backoff;
                    next_reconcile_time = now;
                    update_state = UpdateState::BACKOFF;
                }

                if (apply_ok && (result.changed + result.unchanged) > 0) {
                    ++successful_update_count;
                    total_changed_params_applied += result.changed;
                    ++cycle_count;
                    std::cout << "[DEBUG] Param update success #" << successful_update_count
                              << ": changed_in_update=" << result.changed
                              << ", total_changed_applied=" << total_changed_params_applied << '\n';
                }

                ground_state = GroundState::GROUND_WAIT;
                break;
            }

            case GroundState::ARMED:
                // ----------- State: Armed (wait until drone is no longer armed) -----------
                if (!telemetry.armed()) {
                    next_reconcile_time = std::chrono::steady_clock::now() + kReconcileIntervalOnGround;
                    update_state = have_latest_snapshot ? UpdateState::SNAPSHOT_CHANGED : UpdateState::IDLE;
                    ground_state = GroundState::GROUND_WAIT;
                }
                break;
            }

            // ----------- Printing periodic loop status once per second -----------
            const auto now = std::chrono::steady_clock::now();
            if (now - last_loop_debug_print >= std::chrono::seconds(1)) {
                last_loop_debug_print = now;

                std::cout << std::fixed << std::setprecision(2)
                          << '[' << now_local_time_hhmmss() << "|Loop] State=" << ground_state_to_string(ground_state)
                          << ", UpdateState=" << update_state_to_string(update_state)
                          << ", PendingDiffs=" << pending_diff_count
                          << ", PendingInts=" << needed_changes_queue.int_count()
                          << ", PendingFloats=" << needed_changes_queue.float_count()
                          << ", Cycle=" << cycle_count << '\n';
            }

            std::this_thread::sleep_for(kLoopTick);
        }
}

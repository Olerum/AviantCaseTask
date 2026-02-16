#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <ctime>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <netinet/in.h>
#include <deque>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#include <vector>

#include <mavsdk/mavsdk.h>
#include <mavsdk/plugins/telemetry/telemetry.h>

#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/Xutil.h>

#ifdef Success
#undef Success
#endif

#include "src_shared/snapshot_utils.h"
#include "src_tester/param_sync_monitor.h"

using namespace mavsdk;

namespace {

constexpr const char* kUpdateBreakdownPath = "data/parameter_update_breakdown.json";
constexpr const char* kWebSnapshotPath = "shared/params_snapshot.json";
constexpr const char* kSyncDebugLogPath = "data/param_sync_debug.ndjson";
constexpr const char* kPrintedResultsJsonPath = "data/main_tester_results.json";
constexpr const char* kControllerRxHost = "127.0.0.1";
constexpr uint16_t kControllerRxPort = 14540;
constexpr auto kLoopSleep = std::chrono::milliseconds(100);
constexpr auto kBreakdownPollPeriod = std::chrono::milliseconds(100);
constexpr auto kConsoleLogPeriod = std::chrono::seconds(1);
constexpr int64_t kBreakdownFreshnessMs = 15'000;
constexpr int kMaxTableColumns = 24;
constexpr int kWindowWidth = 1920;
constexpr int kWindowHeight = 1040;
constexpr int kLineHeight = 9;
constexpr int kMinPanelPaddingPx = 2;
constexpr int kRowTextChars = 43;
constexpr int kPanelGapPx = 2;
constexpr int kOuterMarginPx = 6;

std::string now_local_time_hhmmss()
{
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm_local{};
    localtime_r(&t, &tm_local);

    std::ostringstream oss;
    oss << std::setw(2) << std::setfill('0') << tm_local.tm_hour << ':' << std::setw(2)
        << std::setfill('0') << tm_local.tm_min << ':' << std::setw(2) << std::setfill('0')
        << tm_local.tm_sec;
    return oss.str();
}

std::string clip_right(const std::string& text, size_t width)
{
    if (text.size() <= width) {
        return text;
    }

    if (width <= 3) {
        return text.substr(0, width);
    }

    return text.substr(0, width - 3) + "...";
}

std::string fixed_col(const std::string& text, size_t width)
{
    std::ostringstream oss;
    oss << std::left << std::setw(static_cast<int>(width)) << clip_right(text, width);
    return oss.str();
}

std::string sync10s_text(Sync10sState state)
{
    switch (state) {
    case Sync10sState::Synced:
        return "SYNCED";
    case Sync10sState::Failed:
        return "UNSYNC";
    case Sync10sState::NotApplicable:
        return "N/A";
    }
    return "N/A";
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


bool send_udp_probe(const std::string& host, uint16_t port)
{
    const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return false;
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &dst.sin_addr) != 1) {
        ::close(sock);
        return false;
    }

    const char payload = '\0';
    const ssize_t sent = ::sendto(
        sock,
        &payload,
        1,
        0,
        reinterpret_cast<const sockaddr*>(&dst),
        sizeof(dst));
    ::close(sock);
    return sent == 1;
}

bool is_local_udp_port_bound(uint16_t port)
{
    const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return false;
    }

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(port);

    const int rc = ::bind(sock, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr));
    if (rc == 0) {
        ::close(sock);
        return false;
    }

    const bool already_bound = (errno == EADDRINUSE);
    ::close(sock);
    return already_bound;
}

bool cleanup_stale_breakdown_if_controller_offline(
    const std::string& breakdown_path,
    const std::string& controller_host,
    uint16_t controller_port)
{
    (void)send_udp_probe(controller_host, controller_port);

    if (is_local_udp_port_bound(controller_port)) {
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(breakdown_path, ec) || ec) {
        return false;
    }

    if (!std::filesystem::remove(breakdown_path, ec) || ec) {
        return false;
    }

    std::cout << "[SYNC] Removed stale breakdown file because controller appears offline: "
              << breakdown_path << '\n';
    return true;
}

std::string format_unified_row(const SyncRow& row)
{
    const auto lag_text = [lag_ms = row.lag_ms]() {
        if (lag_ms < 0) {
            return std::string{"-"};
        }
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << (static_cast<double>(lag_ms) / 1000.0);
        return oss.str();
    };

        return fixed_col(row.name, 26) + "|" + fixed_col(sync10s_text(row.sync10s_state), 7) + "|" +
            fixed_col(lag_text(), 6);
}

struct BreakdownSyncUpdate {
    int64_t snapshot_version_ms{-1};
    int64_t set_success_epoch_ms{-1};
    std::unordered_set<std::string> changed_names;
    std::unordered_set<std::string> unchanged_names;
    std::unordered_set<std::string> not_matched_names;
    std::unordered_set<std::string> ignored_names;
    std::unordered_set<std::string> type_mismatch_names;
    std::unordered_set<std::string> failed_names;
    std::unordered_set<std::string> px4_names;
    std::unordered_set<std::string> names;
};

class ParamSyncJsonLogger {
public:
    explicit ParamSyncJsonLogger(const std::string& path)
    {
        std::filesystem::path p{path};
        if (!p.parent_path().empty()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
        }

        _out.open(path, std::ios::app);
    }

    bool is_open() const { return _out.is_open(); }

    void log_session_start()
    {
        if (!is_open()) {
            return;
        }
        _out << "{\"event\":\"session_start\",\"at\":\"" << now_local_time_hhmmss() << "\"}\n";
        _out.flush();
    }

    void log_breakdown_poll(
        int64_t now_ms,
        const BreakdownSyncUpdate& update,
        bool applied,
        int64_t previous_snapshot_ms)
    {
        if (!is_open()) {
            return;
        }

        _out << "{"
             << "\"event\":\"breakdown_poll\"," 
             << "\"now_ms\":" << now_ms << ','
             << "\"snapshot_version_ms\":" << update.snapshot_version_ms << ','
             << "\"previous_snapshot_ms\":" << previous_snapshot_ms << ','
             << "\"applied\":" << (applied ? "true" : "false") << ','
             << "\"changed_count\":" << update.changed_names.size() << ','
             << "\"unchanged_count\":" << update.unchanged_names.size() << ','
             << "\"union_count\":" << update.names.size() << ','
             << "\"changed\":";
        write_string_set(update.changed_names);
        _out << ",\"unchanged\":";
        write_string_set(update.unchanged_names);
        _out << "}\n";
        _out.flush();
    }

    void log_full_state(
        uint64_t loop_idx,
        int64_t now_ms,
        bool on_ground,
        int64_t last_apply_ok_ms,
        int64_t last_breakdown_snapshot_ms,
        int ignored_count,
        int both_count,
        const SyncSummary& summary,
        const SyncSummary& shown_summary,
        const std::string& last_error,
        const std::vector<SyncRow>& all_rows)
    {
        if (!is_open()) {
            return;
        }

        std::unordered_map<std::string, RowState> current;
        current.reserve(all_rows.size());
        for (const auto& row : all_rows) {
            current.emplace(
                row.name,
                RowState{row.sync10s_state, row.lag_ms});
        }

        _out << "{"
             << "\"event\":\"full_state\"," 
             << "\"loop\":" << loop_idx << ','
             << "\"now_ms\":" << now_ms << ','
             << "\"on_ground\":" << (on_ground ? "true" : "false") << ','
             << "\"last_apply_ok_ms\":" << last_apply_ok_ms << ','
             << "\"last_breakdown_snapshot_ms\":" << last_breakdown_snapshot_ms << ','
             << "\"ignored_count\":" << ignored_count << ','
             << "\"both_count\":" << both_count << ','
             << "\"total_web_params\":" << summary.total_web_params << ','
             << "\"total_px4_params\":" << summary.total_px4_params << ','
             << "\"total_rows\":" << summary.total_rows << ','
             << "\"shown_rows\":" << shown_summary.total_rows << ','
             << "\"synced_count\":" << shown_summary.synced_10s_count << ','
             << "\"unsync_count\":" << shown_summary.failed_10s_count << ','
             << "\"last_error\":\"" << json_escape(last_error) << "\",";

        _out << "\"rows\":[";
        bool first_row = true;
        for (const auto& row : all_rows) {
            if (!first_row) {
                _out << ',';
            }
            first_row = false;
            _out << "{";
            _out << "\"name\":\"" << json_escape(row.name) << "\",";
            _out << "\"in_web\":" << (row.in_web ? "true" : "false") << ',';
            _out << "\"sync\":\"" << sync10s_text(row.sync10s_state) << "\",";
            _out << "\"lag_ms\":" << row.lag_ms << ',';
            _out << "\"active_age_ms\":" << row.active_age_ms << ',';
            _out << "\"first_sync_active_ms\":" << row.first_sync_active_ms << ',';
            _out << "\"matched_web_lag_s\":" << row.matched_web_lag_s;
            _out << "}";
        }
        _out << "],";

        _out << "\"delta\":{";
        _out << "\"changed\":[";
        bool first_delta = true;
        for (const auto& [name, state] : current) {
            const auto it_prev = _prev_rows.find(name);
            if (it_prev != _prev_rows.end() &&
                it_prev->second.sync_state == state.sync_state &&
                it_prev->second.lag_ms == state.lag_ms) {
                continue;
            }

            if (!first_delta) {
                _out << ',';
            }
            first_delta = false;

            _out << "{";
            _out << "\"name\":\"" << json_escape(name) << "\",";
            if (it_prev != _prev_rows.end()) {
                _out << "\"prev_sync\":\"" << sync10s_text(it_prev->second.sync_state) << "\",";
                _out << "\"prev_lag_ms\":" << it_prev->second.lag_ms << ',';
            } else {
                _out << "\"prev_sync\":null,\"prev_lag_ms\":null,";
            }
            _out << "\"new_sync\":\"" << sync10s_text(state.sync_state) << "\",";
            _out << "\"new_lag_ms\":" << state.lag_ms;
            _out << "}";
        }
        _out << "],";

        _out << "\"removed\":[";
        bool first_removed = true;
        for (const auto& [name, _] : _prev_rows) {
            if (current.find(name) != current.end()) {
                continue;
            }
            if (!first_removed) {
                _out << ',';
            }
            first_removed = false;
            _out << '"' << json_escape(name) << '"';
        }
        _out << "]}";
        _out << "}\n";

        _out.flush();
        _prev_rows = std::move(current);
    }

private:
    struct RowState {
        Sync10sState sync_state{Sync10sState::NotApplicable};
        int64_t lag_ms{-1};
    };

    void write_string_set(const std::unordered_set<std::string>& values)
    {
        _out << '[';
        bool first = true;
        for (const auto& value : values) {
            if (!first) {
                _out << ',';
            }
            first = false;
            _out << '"' << json_escape(value) << '"';
        }
        _out << ']';
    }

    std::ofstream _out;
    std::unordered_map<std::string, RowState> _prev_rows;
};

bool parse_json_int64_field(const std::string& json, const std::string& key, int64_t& out)
{
    const std::string quoted_key = "\"" + key + "\"";
    const size_t key_pos = json.find(quoted_key);
    if (key_pos == std::string::npos) {
        return false;
    }

    size_t colon = json.find(':', key_pos + quoted_key.size());
    if (colon == std::string::npos) {
        return false;
    }

    ++colon;
    while (colon < json.size() && std::isspace(static_cast<unsigned char>(json[colon])) != 0) {
        ++colon;
    }

    size_t end = colon;
    if (end < json.size() && (json[end] == '-' || json[end] == '+')) {
        ++end;
    }
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end])) != 0) {
        ++end;
    }

    if (end <= colon) {
        return false;
    }

    try {
        out = std::stoll(json.substr(colon, end - colon));
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_json_string_array_field(
    const std::string& json,
    const std::string& key,
    std::unordered_set<std::string>& out)
{
    const std::string quoted_key = "\"" + key + "\"";
    size_t search_from = 0;

    while (true) {
        const size_t key_pos = json.find(quoted_key, search_from);
        if (key_pos == std::string::npos) {
            return false;
        }

        const size_t colon = json.find(':', key_pos + quoted_key.size());
        if (colon == std::string::npos) {
            return false;
        }

        size_t value_pos = colon + 1;
        while (value_pos < json.size() && std::isspace(static_cast<unsigned char>(json[value_pos])) != 0) {
            ++value_pos;
        }

        if (value_pos >= json.size()) {
            return false;
        }

        if (json[value_pos] != '[') {
            search_from = key_pos + 1;
            continue;
        }

        size_t i = value_pos + 1;
        bool in_string = false;
        bool escaped = false;
        std::string current;

        while (i < json.size()) {
            const char ch = json[i++];

            if (!in_string) {
                if (ch == ']') {
                    return true;
                }
                if (ch == '"') {
                    in_string = true;
                    escaped = false;
                    current.clear();
                }
                continue;
            }

            if (escaped) {
                current.push_back(ch);
                escaped = false;
                continue;
            }

            if (ch == '\\') {
                escaped = true;
                continue;
            }

            if (ch == '"') {
                in_string = false;
                if (!current.empty()) {
                    out.insert(current);
                }
                continue;
            }

            current.push_back(ch);
        }

        return false;
    }
}

bool load_breakdown_sync_update(const std::string& file_path, BreakdownSyncUpdate& update)
{
    std::ifstream in(file_path);
    if (!in) {
        return false;
    }

    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    int64_t snapshot_version_ms = -1;
    if (!parse_json_int64_field(content, "snapshot_version_ms", snapshot_version_ms)) {
        return false;
    }
    int64_t set_success_epoch_ms = snapshot_version_ms;
    (void)parse_json_int64_field(content, "set_success_epoch_ms", set_success_epoch_ms);

    std::unordered_set<std::string> changed_names;
    std::unordered_set<std::string> unchanged_names;
    std::unordered_set<std::string> not_matched_names;
    std::unordered_set<std::string> ignored_names;
    std::unordered_set<std::string> type_mismatch_names;
    std::unordered_set<std::string> failed_names;
    std::unordered_set<std::string> px4_names;
    const bool has_changed = parse_json_string_array_field(content, "changed", changed_names);
    const bool has_unchanged = parse_json_string_array_field(content, "unchanged", unchanged_names);
    const bool has_not_matched = parse_json_string_array_field(content, "not_matched", not_matched_names);
    const bool has_ignored = parse_json_string_array_field(content, "ignored", ignored_names);
    const bool has_type_mismatch = parse_json_string_array_field(content, "type_mismatch", type_mismatch_names);
    const bool has_failed = parse_json_string_array_field(content, "failed", failed_names);
    (void)parse_json_string_array_field(content, "px4_param_names", px4_names);

    if (!has_changed && !has_unchanged && !has_not_matched && !has_ignored && !has_type_mismatch &&
        !has_failed) {
        return false;
    }

    std::unordered_set<std::string> names = changed_names;
    names.insert(unchanged_names.begin(), unchanged_names.end());
    names.insert(not_matched_names.begin(), not_matched_names.end());
    names.insert(ignored_names.begin(), ignored_names.end());
    names.insert(type_mismatch_names.begin(), type_mismatch_names.end());
    names.insert(failed_names.begin(), failed_names.end());

    update.snapshot_version_ms = snapshot_version_ms;
    update.set_success_epoch_ms = set_success_epoch_ms;
    update.changed_names = std::move(changed_names);
    update.unchanged_names = std::move(unchanged_names);
    update.not_matched_names = std::move(not_matched_names);
    update.ignored_names = std::move(ignored_names);
    update.type_mismatch_names = std::move(type_mismatch_names);
    update.failed_names = std::move(failed_names);
    update.px4_names = std::move(px4_names);
    update.names = std::move(names);
    return true;
}

bool load_web_snapshot_names(const std::string& file_path, std::unordered_set<std::string>& names)
{
    std::string json;
    if (!read_file_to_string(file_path, json)) {
        return false;
    }

    ParamsSnapshot snapshot;
    std::string parse_error;
    if (!parse_snapshot_json(json, snapshot, parse_error)) {
        return false;
    }

    std::unordered_set<std::string> parsed;
    parsed.reserve(snapshot.params.size());
    for (const auto& p : snapshot.params) {
        parsed.insert(p.name);
    }

    names = std::move(parsed);
    return true;
}

bool write_results_snapshot_json(
    const std::string& file_path,
    uint64_t loop_idx,
    int64_t now_ms,
    bool on_ground,
    int ignored_count,
    int both_count,
    int64_t last_apply_ok_ms,
    const SyncSummary& shown_summary,
    const std::vector<SyncRow>& shown_rows,
    const std::string& last_error)
{
    std::filesystem::path path{file_path};
    if (!path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    const std::filesystem::path tmp_path = path.string() + ".tmp";
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out) {
        return false;
    }

    out << "{\n";
    out << "  \"event\": \"render_snapshot\",\n";
    out << "  \"loop\": " << loop_idx << ",\n";
    out << "  \"now_ms\": " << now_ms << ",\n";
    out << "  \"on_ground\": " << (on_ground ? "true" : "false") << ",\n";
    out << "  \"last_apply_ok_ms\": " << last_apply_ok_ms << ",\n";
    out << "  \"ignored_count\": " << ignored_count << ",\n";
    out << "  \"both_count\": " << both_count << ",\n";
    out << "  \"shown_summary\": {\n";
    out << "    \"total_web_params\": " << shown_summary.total_web_params << ",\n";
    out << "    \"total_px4_params\": " << shown_summary.total_px4_params << ",\n";
    out << "    \"total_rows\": " << shown_summary.total_rows << ",\n";
    out << "    \"synced_10s_count\": " << shown_summary.synced_10s_count << ",\n";
    out << "    \"failed_10s_count\": " << shown_summary.failed_10s_count << "\n";
    out << "  },\n";
    out << "  \"last_error\": \"" << json_escape(last_error) << "\",\n";
    out << "  \"rows\": [\n";

    bool first = true;
    for (const auto& row : shown_rows) {
        if (!first) {
            out << ",\n";
        }
        first = false;
        out << "    {\n";
        out << "      \"name\": \"" << json_escape(row.name) << "\",\n";
        out << "      \"in_web\": " << (row.in_web ? "true" : "false") << ",\n";
        out << "      \"sync10s\": \"" << sync10s_text(row.sync10s_state) << "\",\n";
        out << "      \"lag_ms\": " << row.lag_ms << ",\n";
        out << "      \"active_age_ms\": " << row.active_age_ms << ",\n";
        out << "      \"first_sync_active_ms\": " << row.first_sync_active_ms << ",\n";
        out << "      \"matched_web_lag_s\": " << row.matched_web_lag_s << "\n";
        out << "    }";
    }

    out << "\n  ]\n";
    out << "}\n";
    out.close();

    std::error_code ec;
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
        if (ec) {
            return false;
        }
    }

    return true;
}


class X11Dashboard {
public:
    ~X11Dashboard()
    {
        if (_gc != 0) {
            XFreeGC(_display, _gc);
        }
        if (_font != nullptr) {
            XFreeFont(_display, _font);
        }
        if (_font_header != nullptr && _font_header != _font) {
            XFreeFont(_display, _font_header);
        }
        if (_window != 0) {
            XDestroyWindow(_display, _window);
        }
        if (_display != nullptr) {
            XCloseDisplay(_display);
        }
    }

    bool initialize()
    {
        _display = XOpenDisplay(nullptr);
        if (_display == nullptr) {
            return false;
        }

        _screen = DefaultScreen(_display);
        _window = XCreateSimpleWindow(
            _display,
            RootWindow(_display, _screen),
            20,
            20,
            kWindowWidth,
            kWindowHeight,
            1,
            WhitePixel(_display, _screen),
            BlackPixel(_display, _screen));

        XStoreName(_display, _window, "PX4 Param Sync Tester");
        XSelectInput(
            _display,
            _window,
            ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask);
        XMapWindow(_display, _window);

        _wm_delete = XInternAtom(_display, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(_display, _window, &_wm_delete, 1);

        _gc = XCreateGC(_display, _window, 0, nullptr);

        _font = XLoadQueryFont(_display, "5x8");
        if (_font == nullptr) {
            _font = XLoadQueryFont(_display, "6x10");
        }
        if (_font == nullptr) {
            _font = XLoadQueryFont(_display, "8x13");
        }
        if (_font == nullptr) {
            _font = XLoadQueryFont(_display, "fixed");
        }
        if (_font != nullptr) {
            XSetFont(_display, _gc, _font->fid);
        }

        _font_header = XLoadQueryFont(_display, "8x13");
        if (_font_header == nullptr) {
            _font_header = XLoadQueryFont(_display, "7x13");
        }
        if (_font_header == nullptr) {
            _font_header = _font;
        }

        _color_black = BlackPixel(_display, _screen);
        _color_white = WhitePixel(_display, _screen);
        _color_red = _color_white;
        _color_green = _color_white;
        _color_gray = _color_white;
        _color_blue = _color_white;

        Colormap cmap = DefaultColormap(_display, _screen);
        XColor exact{};
        XColor screen{};
        if (XAllocNamedColor(_display, cmap, "tomato", &screen, &exact) != 0) {
            _color_red = screen.pixel;
        }
        if (XAllocNamedColor(_display, cmap, "pale green", &screen, &exact) != 0) {
            _color_green = screen.pixel;
        }
        if (XAllocNamedColor(_display, cmap, "gray75", &screen, &exact) != 0) {
            _color_gray = screen.pixel;
        }
        if (XAllocNamedColor(_display, cmap, "deep sky blue", &screen, &exact) != 0) {
            _color_blue = screen.pixel;
        }

        return true;
    }

    bool handle_events()
    {
        while (XPending(_display) > 0) {
            XEvent ev{};
            XNextEvent(_display, &ev);

            if (ev.type == ClientMessage) {
                if (static_cast<Atom>(ev.xclient.data.l[0]) == _wm_delete) {
                    return false;
                }
            }

            if (ev.type == ConfigureNotify) {
                _window_width = std::max(320, ev.xconfigure.width);
                _window_height = std::max(240, ev.xconfigure.height);
            }

            if (ev.type == ButtonPress) {
                if (ev.xbutton.button == Button1) {
                    const int mx = ev.xbutton.x;
                    const int my = ev.xbutton.y;
                    if (point_in_rect(mx, my, _prev_btn_x, _pager_y - kLineHeight, _prev_btn_w, kLineHeight + 4)) {
                        _page_index = std::max(0, _page_index - 1);
                    } else if (point_in_rect(
                                   mx,
                                   my,
                                   _next_btn_x,
                                   _pager_y - kLineHeight,
                                   _next_btn_w,
                                   kLineHeight + 4)) {
                        _page_index += 1;
                    }
                }
            }

            if (ev.type == KeyPress) {
                KeySym key = XLookupKeysym(&ev.xkey, 0);
                if (key == XK_Left || key == XK_Page_Up) {
                    _page_index = std::max(0, _page_index - 1);
                } else if (key == XK_Right || key == XK_Page_Down) {
                    _page_index += 1;
                } else if (key == XK_Home) {
                    _page_index = 0;
                }
            }

            if (ev.type == DestroyNotify) {
                return false;
            }
        }

        return true;
    }

    void draw_text(int x, int y, const std::string& text, unsigned long color)
    {
        XSetForeground(_display, _gc, color);
        XDrawString(_display, _window, _gc, x, y, text.c_str(), static_cast<int>(text.size()));
    }

    void draw_text_header(int x, int y, const std::string& text, unsigned long color)
    {
        if (_font_header != nullptr) {
            XSetFont(_display, _gc, _font_header->fid);
        }
        draw_text(x, y, text, color);
        if (_font != nullptr) {
            XSetFont(_display, _gc, _font->fid);
        }
    }

    int char_width() const
    {
        if (_font != nullptr) {
            return std::max(1, static_cast<int>(_font->max_bounds.width));
        }
        return 8;
    }

    int header_char_width() const
    {
        if (_font_header != nullptr) {
            return std::max(1, static_cast<int>(_font_header->max_bounds.width));
        }
        return char_width();
    }

    int draw_header_segment(int x, int y, const std::string& text, unsigned long color)
    {
        draw_text_header(x, y, text, color);
        return x + static_cast<int>(text.size()) * header_char_width();
    }

    bool point_in_rect(int px, int py, int rx, int ry, int rw, int rh) const
    {
        return px >= rx && px < (rx + rw) && py >= ry && py < (ry + rh);
    }

    unsigned long sync10_color(Sync10sState state) const
    {
        if (state == Sync10sState::Synced) {
            return _color_green;
        }
        if (state == Sync10sState::Failed) {
            return _color_red;
        }
        return _color_gray;
    }

    void draw_row_with_highlights(int x, int y, const SyncRow& row)
    {
        const std::string row_text = format_unified_row(row);
        const unsigned long base_color = row.sync10s_state == Sync10sState::NotApplicable ? _color_gray : _color_white;
        draw_text(x, y, row_text, base_color);

        const int cw = char_width();
        const std::string sync_text = fixed_col(sync10s_text(row.sync10s_state), 7);
        std::ostringstream lag_oss;
        if (row.lag_ms < 0) {
            lag_oss << '-';
        } else {
            lag_oss << std::fixed << std::setprecision(1) << (static_cast<double>(row.lag_ms) / 1000.0);
        }
        const std::string lag_text = fixed_col(lag_oss.str(), 6);

        draw_text(x + 27 * cw, y, sync_text, sync10_color(row.sync10s_state));
        draw_text(x + 35 * cw, y, lag_text, sync10_color(row.sync10s_state));
    }

    void render(
        bool requirement_active,
        const SyncSummary& summary,
        const std::vector<SyncRow>& rows,
        int ignored_count,
        int both_count,
        int64_t last_apply_ok_ms,
        const std::string& last_error)
    {
        XClearWindow(_display, _window);

        const int64_t now_ms = unix_epoch_ms_now();
        const auto age_s_or_dash = [now_ms](int64_t ts_ms) {
            if (ts_ms <= 0) {
                return std::string{"-"};
            }
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1)
                << (static_cast<double>(std::max<int64_t>(0, now_ms - ts_ms)) / 1000.0);
            return oss.str();
        };

        int64_t current_proof_lag_ms = -1;
        int64_t active_age_ms = -1;
        for (const auto& row : rows) {
            if (row.sync10s_state == Sync10sState::Synced && row.lag_ms >= 0) {
                current_proof_lag_ms = std::max(current_proof_lag_ms, row.lag_ms);
            }
            if (row.sync10s_state != Sync10sState::Synced && row.active_age_ms >= 0) {
                active_age_ms = std::max(active_age_ms, row.active_age_ms);
            }
        }

        int y = 14;
        int x = 10;
        x = draw_header_segment(x, y, now_local_time_hhmmss(), _color_white);
        x = draw_header_segment(
            x,
            y,
            std::string{" | state="} +
                (requirement_active ? "ON_GROUND(active)" : "NOT_GROUND(paused)"),
            _color_white);

        x = draw_header_segment(x, y, " | web=" + std::to_string(summary.total_web_params), _color_white);
        x = draw_header_segment(x, y, " px4=" + std::to_string(summary.total_px4_params), _color_white);
        x = draw_header_segment(x, y, " match=" + std::to_string(both_count), _color_white);
        x = draw_header_segment(x, y, " ignored=" + std::to_string(ignored_count), _color_white);

        x = draw_header_segment(x, y, " | synced=", _color_green);
        x = draw_header_segment(x, y, std::to_string(summary.synced_10s_count), _color_green);
        x = draw_header_segment(x, y, " unsync=", _color_red);
        x = draw_header_segment(x, y, std::to_string(summary.failed_10s_count), _color_red);

        x = draw_header_segment(x, y, " | Time since PX4 update =" + age_s_or_dash(last_apply_ok_ms) + "s", _color_white);

        x = draw_header_segment(
            x,
            y,
            " | Time between reference and PX4 update (ms) =" +
                (current_proof_lag_ms >= 0 ? std::to_string(current_proof_lag_ms) : std::string{"-"}),
            _color_white);

        x = draw_header_segment(
            x,
            y,
            " | Time since reference list change (ms) =" +
                (active_age_ms >= 0 ? std::to_string(active_age_ms) : std::string{"-"}),
            _color_white);

        if (!last_error.empty()) {
            (void)draw_header_segment(x, y, " | warn=" + clip_right(last_error, 70), _color_red);
        }

        const int cw = char_width();
        const int panel_w = (kRowTextChars * cw) + kMinPanelPaddingPx;
        const int available_w = std::max(1, _window_width - (2 * kOuterMarginPx));
        const int columns_fit = std::max(1, (available_w + kPanelGapPx) / (panel_w + kPanelGapPx));
        const int columns = std::max(1, std::min(kMaxTableColumns, columns_fit));

        const int usable_h = _window_height - (y + kLineHeight + 4) - 20;
        const int rows_per_col = std::max(1, (usable_h / kLineHeight) - 2);
        const int visible_capacity = std::max(1, columns * rows_per_col);
        const int total_pages = std::max(1, (static_cast<int>(rows.size()) + visible_capacity - 1) / visible_capacity);
        _page_index = std::max(0, std::min(_page_index, total_pages - 1));

        const std::string prev_label = "[<]";
        const std::string next_label = "[>]";
        std::ostringstream page_label;
        page_label << "page " << (_page_index + 1) << "/" << total_pages;
        const int next_w = static_cast<int>(next_label.size()) * cw;
        const int prev_w = static_cast<int>(prev_label.size()) * cw;
        const int page_w = static_cast<int>(page_label.str().size()) * cw;

        _next_btn_x = _window_width - kOuterMarginPx - next_w;
        _next_btn_w = next_w;
        _prev_btn_x = _next_btn_x - cw - prev_w;
        _prev_btn_w = prev_w;
        _pager_y = y;

        draw_text(
            _prev_btn_x,
            y,
            prev_label,
            (_page_index > 0) ? _color_blue : _color_gray);
        draw_text(_next_btn_x, y, next_label, (_page_index < (total_pages - 1)) ? _color_blue : _color_gray);
        draw_text(_prev_btn_x - cw - page_w, y, page_label.str(), _color_gray);

        y += (kLineHeight * 2) + 4;
        const size_t page_start = static_cast<size_t>(_page_index * visible_capacity);

        for (int col = 0; col < columns; ++col) {
            const int panel_x = kOuterMarginPx + col * (panel_w + kPanelGapPx);
            draw_text(panel_x, y, "NAME                      |SYNC10 |LAG_s ", _color_gray);
        }
        y += kLineHeight;

        for (int col = 0; col < columns; ++col) {
            const int panel_x = kOuterMarginPx + col * (panel_w + kPanelGapPx);
            const size_t start = page_start + static_cast<size_t>(col * rows_per_col);

            for (int r = 0; r < rows_per_col; ++r) {
                const size_t idx = start + static_cast<size_t>(r);
                if (idx >= rows.size()) {
                    break;
                }

                const auto& row = rows[idx];
                draw_row_with_highlights(panel_x, y + r * kLineHeight, row);
            }
        }

        XFlush(_display);
    }

private:
    Display* _display{nullptr};
    int _screen{0};
    Window _window{0};
    int _window_width{kWindowWidth};
    int _window_height{kWindowHeight};
    int _page_index{0};
    int _prev_btn_x{0};
    int _prev_btn_w{0};
    int _next_btn_x{0};
    int _next_btn_w{0};
    int _pager_y{0};
    GC _gc{0};
    XFontStruct* _font{nullptr};
    XFontStruct* _font_header{nullptr};
    Atom _wm_delete{0};
    unsigned long _color_white{0};
    unsigned long _color_black{0};
    unsigned long _color_red{0};
    unsigned long _color_green{0};
    unsigned long _color_gray{0};
    unsigned long _color_blue{0};
};

void usage(const std::string& bin_name)
{
    std::cerr << "Usage: " << bin_name << " [--help]\n"
              << "Uses built-in MAVLink links:\n"
              << "  RX from PX4: udpin://0.0.0.0:14560\n"
              << "  TX to PX4:   udpout://127.0.0.1:14610\n";
}

} // namespace

int main(int argc, char** argv)
{
    // ##################################################
    // ############### Initialization       #############
    // ##################################################

    if (argc > 1 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
        usage(argv[0]);
        return 0;
    }

    if (argc > 1) {
        std::cerr << "This binary now uses built-in MAVLink UDP addresses; no connection URL is required.\n";
        usage(argv[0]);
        return 1;
    }

    Mavsdk mavsdk{Mavsdk::Configuration{ComponentType::GroundStation}};
    const auto rx_connection_result = mavsdk.add_any_connection("udpin://0.0.0.0:14560");
    if (rx_connection_result != ConnectionResult::Success) {
        std::cerr << "RX connection failed (udpin://0.0.0.0:14560): " << rx_connection_result << '\n';
        return 1;
    }

    const auto tx_connection_result = mavsdk.add_any_connection("udpout://127.0.0.1:14610");
    if (tx_connection_result != ConnectionResult::Success) {
        std::cerr << "TX connection failed (udpout://127.0.0.1:14610): " << tx_connection_result << '\n';
        return 1;
    }

    auto system = mavsdk.first_autopilot(5.0);
    if (!system.has_value()) {
        std::cerr << "Timed out waiting for autopilot system\n";
        return 1;
    }

    Telemetry telemetry{system.value()};

    X11Dashboard gui;
    if (!gui.initialize()) {
        std::cerr << "Failed to initialize X11 GUI window\n";
        return 1;
    }

    ParamSyncMonitor monitor;
    ParamSyncJsonLogger debug_logger{kSyncDebugLogPath};
    debug_logger.log_session_start();

    auto next_breakdown_poll = std::chrono::steady_clock::now();
    auto next_console_log = std::chrono::steady_clock::now();
    int64_t last_apply_ok_ms = 0;
    int64_t last_breakdown_snapshot_ms = -1;
    std::string last_error;
    std::deque<std::pair<int64_t, int64_t>> proof_lag_samples_ms;

    std::vector<SyncRow> all_rows;
    std::vector<SyncRow> display_rows;
    std::unordered_set<std::string> web_names;
    std::unordered_set<std::string> px4_names;
    uint64_t loop_counter = 0;


    (void)cleanup_stale_breakdown_if_controller_offline(
        kUpdateBreakdownPath,
        kControllerRxHost,
        kControllerRxPort);
    

    bool running = true;

    // ##################################################
    // ############### Main Loop            #############
    // ##################################################

    while (running) {
        ++loop_counter;
        running = gui.handle_events();

        const auto now_steady = std::chrono::steady_clock::now();
        const bool on_ground = !telemetry.armed() && !telemetry.in_air() &&
                               telemetry.landed_state() == Telemetry::LandedState::OnGround;

        if (now_steady >= next_breakdown_poll) {
            std::unordered_set<std::string> latest_web_names;
            if (load_web_snapshot_names(kWebSnapshotPath, latest_web_names)) {
                web_names = std::move(latest_web_names);
                monitor.set_tracked_names(web_names);
            }

            BreakdownSyncUpdate update{};
            if (load_breakdown_sync_update(kUpdateBreakdownPath, update)) {
                const int64_t prev_snapshot_ms = last_breakdown_snapshot_ms;
                const int64_t now_ms = unix_epoch_ms_now();
                const bool fresh =
                    update.set_success_epoch_ms > 0 &&
                    (now_ms >= update.set_success_epoch_ms) &&
                    (now_ms - update.set_success_epoch_ms <= kBreakdownFreshnessMs);
                const bool snapshot_advanced = update.snapshot_version_ms > last_breakdown_snapshot_ms;
                const bool proof_advanced_same_snapshot =
                    update.snapshot_version_ms == last_breakdown_snapshot_ms &&
                    update.set_success_epoch_ms > last_apply_ok_ms;
                const bool applied = fresh && (snapshot_advanced || proof_advanced_same_snapshot);

                if (!update.px4_names.empty()) {
                    px4_names = update.px4_names;
                }

                if (applied) {
                    monitor.update_sync_candidates_from_breakdown(
                        web_names,
                        update.snapshot_version_ms,
                        update.set_success_epoch_ms);
                    last_breakdown_snapshot_ms = std::max(last_breakdown_snapshot_ms, update.snapshot_version_ms);
                    last_apply_ok_ms = std::max(last_apply_ok_ms, update.set_success_epoch_ms);
                }
                debug_logger.log_breakdown_poll(now_ms, update, applied, prev_snapshot_ms);
            }
            next_breakdown_poll = now_steady + kBreakdownPollPeriod;
        }

        const int64_t now_ms_for_eval = unix_epoch_ms_now();
        const SyncSummary summary = monitor.evaluate(on_ground, now_ms_for_eval, all_rows);

        display_rows.clear();
        display_rows.reserve(all_rows.size());

        int ignored_count = 0;
        int both_count = 0;
        SyncSummary shown_summary{};
        shown_summary.total_web_params = static_cast<int>(web_names.size());
        shown_summary.total_px4_params = static_cast<int>(px4_names.size());



        for (const auto& row : all_rows) {
            if (web_names.find(row.name) == web_names.end() || px4_names.find(row.name) == px4_names.end()) {
                continue;
            }

            ++both_count;

            display_rows.push_back(row);
            if (row.sync10s_state == Sync10sState::Synced) {
                ++shown_summary.synced_10s_count;
            } else if (row.sync10s_state == Sync10sState::Failed) {
                ++shown_summary.failed_10s_count;
            }
        }
        shown_summary.total_rows = static_cast<int>(display_rows.size());

        int64_t current_proof_lag_ms = -1;
        for (const auto& row : display_rows) {
            if (row.sync10s_state == Sync10sState::Synced && row.lag_ms >= 0) {
                current_proof_lag_ms = std::max(current_proof_lag_ms, row.lag_ms);
            }
        }

        const double percentage_synced =
            (shown_summary.total_rows > 0)
                ? (100.0 * static_cast<double>(shown_summary.synced_10s_count) /
                static_cast<double>(shown_summary.total_rows))
                : 0.0;

        if (now_steady >= next_console_log) {
            const int64_t now_ms = unix_epoch_ms_now();
            const std::string px4_update_age_ms_text =
                (last_apply_ok_ms > 0)
                    ? std::to_string(std::max<int64_t>(0, now_ms - last_apply_ok_ms))
                    : std::string{"-"};

            if (current_proof_lag_ms >= 0) {
                proof_lag_samples_ms.emplace_back(now_ms, current_proof_lag_ms);
            }
            while (!proof_lag_samples_ms.empty() &&
                   (now_ms - proof_lag_samples_ms.front().first) > 60'000) {
                proof_lag_samples_ms.pop_front();
            }

            int64_t avg_proof_lag_60s_ms = -1;
            if (!proof_lag_samples_ms.empty()) {
                int64_t sum_ms = 0;
                for (const auto& sample : proof_lag_samples_ms) {
                    sum_ms += sample.second;
                }
                avg_proof_lag_60s_ms = sum_ms / static_cast<int64_t>(proof_lag_samples_ms.size());
            }

            std::cout << '[' << now_local_time_hhmmss()
                    << " | Log] Parameters synced (&)=" << std::fixed << std::setprecision(1)
                    << percentage_synced
                    << ", Time between reference and PX4 update (ms) ="
                    << (current_proof_lag_ms >= 0 ? std::to_string(current_proof_lag_ms) : std::string{"-"})
                    << ", Average time between reference and PX4 update (ms) ="
                    << (avg_proof_lag_60s_ms >= 0 ? std::to_string(avg_proof_lag_60s_ms) : std::string{"-"})
                    << ", Time since PX4 update (ms) =" << px4_update_age_ms_text
                    << "\n";
            next_console_log = now_steady + kConsoleLogPeriod;
        }

        const bool snapshot_ok = write_results_snapshot_json(
            kPrintedResultsJsonPath,
            loop_counter,
            unix_epoch_ms_now(),
            on_ground,
            ignored_count,
            both_count,
            last_apply_ok_ms,
            shown_summary,
            display_rows,
            last_error);
        if (!snapshot_ok) {
            last_error = "failed to write render snapshot json";
        }

        debug_logger.log_full_state(
            loop_counter,
            unix_epoch_ms_now(),
            on_ground,
            last_apply_ok_ms,
            last_breakdown_snapshot_ms,
            ignored_count,
            both_count,
            summary,
            shown_summary,
            last_error,
            all_rows);

        gui.render(
            on_ground,
            shown_summary,
            display_rows,
            ignored_count,
            both_count,
            last_apply_ok_ms,
            last_error);

        std::this_thread::sleep_for(kLoopSleep);
    }

    return 0;
}

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

#include <mavsdk/plugins/mavlink_passthrough/mavlink_passthrough.h>

#include "src_shared/snapshot_utils.h"
#include "src_scraper/web_scraper.h"

namespace {

constexpr auto kPollPeriod = std::chrono::milliseconds(500);
constexpr auto kHashRebroadcastPeriod = std::chrono::seconds(1);
constexpr const char* kReferenceUrl = "https://caseparams.sandbox.aviant.no/reference.params";
constexpr const char* kSnapshotPath = "./shared/params_snapshot.json";
constexpr const char* kRebootParamsPath = "data/reboot_params.json";
constexpr const char* kHashPrefix = "PSH:";
constexpr const char* kHashTargetHost = "127.0.0.1";
constexpr uint16_t kHashTargetPort = 14600;

using ParamValueKey = std::pair<std::string, std::string>; // <type, value>
using ParamValueMap = std::unordered_map<std::string, ParamValueKey>;

std::string now_local_time_string()
{
    const auto now = std::chrono::system_clock::now();
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) %
                        std::chrono::milliseconds(1000);

    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
    localtime_r(&t, &tm_local);

    std::ostringstream oss;
    oss << std::put_time(&tm_local, "%H:%M:%S") << '.' << std::setw(3) << std::setfill('0')
        << now_ms.count();
    return oss.str();
}

void log_info(const std::string& msg)
{
    std::cout << '[' << now_local_time_string() << "] " << msg << '\n';
}

ParamValueMap build_value_map(const std::vector<SnapshotParam>& params)
{
    ParamValueMap map;
    map.reserve(params.size());
    for (const auto& p : params) {
        map[p.name] = {p.type, p.value};
    }
    return map;
}

std::pair<int, int> compute_changed_and_reboot_needed(
    const ParamValueMap& previous,
    const ParamValueMap& current,
    const std::unordered_set<std::string>& reboot_params)
{
    int changed = 0;
    int reboot_needed = 0;

    for (const auto& [name, type_value] : current) {
        const auto it = previous.find(name);
        if (it == previous.end() || it->second != type_value) {
            ++changed;
            if (reboot_params.find(name) != reboot_params.end()) {
                ++reboot_needed;
            }
        }
    }

    for (const auto& [name, _] : previous) {
        if (current.find(name) == current.end()) {
            ++changed;
            if (reboot_params.find(name) != reboot_params.end()) {
                ++reboot_needed;
            }
        }
    }

    return {changed, reboot_needed};
}

std::unordered_set<std::string> load_reboot_params_local(const std::string& reboot_params_path)
{
    std::ifstream file{reboot_params_path};
    if (!file.is_open()) {
        return {};
    }

    const std::string content{
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>()};

    std::unordered_set<std::string> params;
    params.reserve(256);

    bool in_string = false;
    bool escaping = false;
    std::string current;

    for (char c : content) {
        if (!in_string) {
            if (c == '"') {
                in_string = true;
                current.clear();
            }
            continue;
        }

        if (escaping) {
            current.push_back(c);
            escaping = false;
            continue;
        }

        if (c == '\\') {
            escaping = true;
            continue;
        }

        if (c == '"') {
            if (!current.empty()) {
                params.emplace(current);
            }
            in_string = false;
            continue;
        }

        current.push_back(c);
    }

    return params;
}

void usage(const std::string& bin_name)
{
    // ----------- Printing CLI usage help -----------
    std::cerr << "Usage: " << bin_name << "\n"
              << "This program sends hash MAVLink STATUSTEXT to " << kHashTargetHost << ':'
              << kHashTargetPort << " via UDP.\n";
}

int create_udp_sender_socket()
{
    // ----------- Creating UDP socket for hash message -----------
    return ::socket(AF_INET, SOCK_DGRAM, 0);
}

bool send_hash_statustext_udp(int sock, const std::string& hash)
{
    // ----------- Sending direct MAVLink STATUSTEXT to flight controller -----------
    if (sock < 0) {
        return false;
    }

    std::array<char, 50> text_buf{};
    const std::string payload = std::string{kHashPrefix} + hash;
    const size_t n = std::min(text_buf.size() - 1, payload.size());
    std::copy_n(payload.data(), n, text_buf.data());

    mavlink_message_t message{};
    mavlink_msg_statustext_pack(
        245,
        190,
        &message,
        MAV_SEVERITY_INFO,
        text_buf.data(),
        0,
        0);

    std::array<uint8_t, MAVLINK_MAX_PACKET_LEN> packet{};
    const uint16_t packet_len = mavlink_msg_to_send_buffer(packet.data(), &message);

    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(kHashTargetPort);
    if (::inet_pton(AF_INET, kHashTargetHost, &target.sin_addr) != 1) {
        return false;
    }

    const ssize_t sent = ::sendto(
        sock,
        packet.data(),
        packet_len,
        0,
        reinterpret_cast<const sockaddr*>(&target),
        sizeof(target));

    return sent == static_cast<ssize_t>(packet_len);
}

} // namespace



// ##################################################
// ############### MAIN SCRAPER         ############# 
// ##################################################


int main(int argc, char** argv)
{
    // ----------- Safety Usage check -----------
    if (argc != 1) {
        usage(argv[0]);
        return 1;
    }

    // ----------- Preparing direct hash UDP sender -----------
    const int hash_sock = create_udp_sender_socket();
    if (hash_sock < 0) {
        std::cerr << "Failed to create hash sender socket\n";
        return 1;
    }

    // ----------- Initializing snapshot hash memory -----------
    std::string last_written_hash;
    std::string last_sent_hash;
    auto last_hash_broadcast = std::chrono::steady_clock::now() - kHashRebroadcastPeriod;
    auto next_poll_deadline = std::chrono::steady_clock::now();
    ParamValueMap last_published_params;
    const auto reboot_params = load_reboot_params_local(kRebootParamsPath);

    // ----------- Running polling/publish loop -----------
    while (true) {
        next_poll_deadline += kPollPeriod;

        try {
            // ----------- Pulling and parsing reference params -----------
            const auto t_scrape_begin = std::chrono::steady_clock::now();
            int64_t fetch_completed_ms = 0;
            const auto rows = load_input_rows_from_web(kReferenceUrl, &fetch_completed_ms);
            const auto t_after_fetch = std::chrono::steady_clock::now();
            const auto params = to_snapshot_params(rows);
            const auto t_after_convert = std::chrono::steady_clock::now();
            const std::string hash = compute_snapshot_hash_from_params(params);
            const auto t_after_hash = std::chrono::steady_clock::now();

            // ----------- Publishing only when hash changed -----------
            if (hash != last_written_hash) {
                const auto current_params_map = build_value_map(params);
                const auto [changed_count, reboot_needed_count] = compute_changed_and_reboot_needed(
                    last_published_params,
                    current_params_map,
                    reboot_params);

                // ----------- version_ms anchors when web fetch completed (closest to scrape moment) -----------
                const int64_t version_ms = (fetch_completed_ms > 0) ? fetch_completed_ms : unix_epoch_ms_now();
                const std::string json = build_snapshot_json(version_ms, hash, params);
                const auto t_before_write = std::chrono::steady_clock::now();

                // ----------- Atomic snapshot write and MAVLink broadcast -----------
                if (!atomic_write_file(kSnapshotPath, json)) {
                } else {
                    const auto t_after_write = std::chrono::steady_clock::now();
                    last_written_hash = hash;
                    last_published_params = std::move(current_params_map);

                    std::string mavlink_status = "not_sent";
                    if (send_hash_statustext_udp(hash_sock, hash)) {
                        last_sent_hash = hash;
                        mavlink_status = "sent";
                    }

                    const int64_t now_ms = unix_epoch_ms_now();
                    const int64_t now_minus_version_ms =
                        std::max<int64_t>(0, now_ms - version_ms);

                    const auto fetch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              t_after_fetch - t_scrape_begin)
                                              .count();
                    const auto convert_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                t_after_convert - t_after_fetch)
                                                .count();
                    const auto hash_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             t_after_hash - t_after_convert)
                                             .count();
                    const auto write_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              t_after_write - t_before_write)
                                              .count();

                    log_info(
                        "Published JSON snapshot: scraped=" + std::to_string(params.size()) +
                        ", changed since last scrape=" + std::to_string(changed_count) +
                        ", reboot_needed=" + std::to_string(reboot_needed_count) +
                        ", mavlink=" + mavlink_status +
                        ", now_minus_version_ms=" + std::to_string(now_minus_version_ms) +
                        ", t_fetch_ms=" + std::to_string(fetch_ms) +
                        ", t_convert_ms=" + std::to_string(convert_ms) +
                        ", t_hash_ms=" + std::to_string(hash_ms) +
                        ", t_write_ms=" + std::to_string(write_ms) +
                        ", hash=" + hash.substr(0, 10) + "...");
                }
            }

            // ----------- Re-broadcasting latest hash once per second -----------
            const auto now = std::chrono::steady_clock::now();
            if (!last_written_hash.empty() && now - last_hash_broadcast >= kHashRebroadcastPeriod) {
                if (send_hash_statustext_udp(hash_sock, last_written_hash)) {
                    last_sent_hash = last_written_hash;
                }
                last_hash_broadcast = now;
            }
        } catch (const std::exception& e) {
            // ----------- Handling poll/parse errors -----------
            (void)e;
        }

        // ----------- Waiting for next fixed-rate poll tick -----------
        std::this_thread::sleep_until(next_poll_deadline);
    }
}

#include "snapshot_utils.h"

#include "src_shared/hash_utils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

namespace {

std::string json_escape(const std::string& input)
{
    // ----------- Escaping JSON string content -----------
    std::string out;
    out.reserve(input.size() + 8);

    for (const char c : input) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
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

std::string json_unescape(const std::string& input)
{
    // ----------- Unescaping JSON string content -----------
    std::string out;
    out.reserve(input.size());

    bool escaped = false;
    for (const char c : input) {
        if (!escaped) {
            if (c == '\\') {
                escaped = true;
            } else {
                out.push_back(c);
            }
            continue;
        }

        switch (c) {
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        case '\\':
            out.push_back('\\');
            break;
        case '"':
            out.push_back('"');
            break;
        default:
            out.push_back(c);
            break;
        }
        escaped = false;
    }

    return out;
}

} // namespace

int64_t unix_epoch_ms_now()
{
    // ----------- Reading current UNIX epoch in milliseconds -----------
    const auto now = std::chrono::system_clock::now();
    const auto epoch = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(epoch).count();
}

std::vector<SnapshotParam> to_snapshot_params(const std::vector<ParamInputRow>& rows)
{
    // ----------- Converting parser rows to snapshot params -----------
    std::vector<SnapshotParam> params;
    params.reserve(rows.size());

    for (const auto& row : rows) {
        params.push_back(SnapshotParam{
            row.name,
            std::string(1, row.type),
            row.csv_value,
        });
    }

    std::sort(params.begin(), params.end(), [](const SnapshotParam& a, const SnapshotParam& b) {
        if (a.name != b.name) {
            return a.name < b.name;
        }
        if (a.type != b.type) {
            return a.type < b.type;
        }
        return a.value < b.value;
    });

    return params;
}

std::string canonical_snapshot_payload(const std::vector<SnapshotParam>& params)
{
    // ----------- Building canonical payload for hashing -----------
    std::ostringstream oss;
    for (const auto& p : params) {
        oss << p.name << '\t' << p.type << '\t' << p.value << '\n';
    }
    return oss.str();
}

std::string build_snapshot_json(
    int64_t version_ms,
    const std::string& hash,
    const std::vector<SnapshotParam>& params)
{
    // ----------- Rendering snapshot JSON document -----------
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"version_ms\": " << version_ms << ",\n";
    oss << "  \"hash\": \"" << json_escape(hash) << "\",\n";
    oss << "  \"params\": [\n";

    for (size_t i = 0; i < params.size(); ++i) {
        const auto& p = params[i];
        oss << "    {\"name\":\"" << json_escape(p.name) << "\",\"type\":\""
            << json_escape(p.type) << "\",\"value\":\"" << json_escape(p.value) << "\"}";

        if (i + 1 != params.size()) {
            oss << ',';
        }
        oss << "\n";
    }

    oss << "  ]\n";
    oss << "}\n";
    return oss.str();
}

bool atomic_write_file(const std::string& final_path, const std::string& content)
{
    // ----------- Writing temp file then renaming atomically -----------
    const std::filesystem::path final_p{final_path};
    const auto dir = final_p.parent_path();
    const std::filesystem::path tmp_p = dir / "params_snapshot.tmp";

    std::error_code ec;
    if (!dir.empty()) {
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return false;
        }
    }

    {
        std::ofstream out{tmp_p, std::ios::binary | std::ios::trunc};
        if (!out.is_open()) {
            return false;
        }
        out << content;
        if (!out.good()) {
            return false;
        }
    }

    std::filesystem::rename(tmp_p, final_p, ec);
    if (ec) {
        std::filesystem::remove(final_p, ec);
        ec.clear();
        std::filesystem::rename(tmp_p, final_p, ec);
        if (ec) {
            return false;
        }
    }

    return true;
}

bool read_file_to_string(const std::string& path, std::string& out)
{
    // ----------- Reading full file contents into string -----------
    std::ifstream file{path, std::ios::binary};
    if (!file.is_open()) {
        return false;
    }

    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

bool parse_snapshot_json(const std::string& json, ParamsSnapshot& snapshot, std::string& error_msg)
{
    // ----------- Parsing and validating snapshot JSON fields -----------
    std::smatch match;

    const std::regex version_re("\\\"version_ms\\\"\\s*:\\s*([0-9]+)");
    if (!std::regex_search(json, match, version_re)) {
        error_msg = "Missing version_ms";
        return false;
    }

    try {
        snapshot.version_ms = std::stoll(match[1].str());
    } catch (...) {
        error_msg = "Invalid version_ms";
        return false;
    }

    const std::regex hash_re("\\\"hash\\\"\\s*:\\s*\\\"([0-9a-f]{32})\\\"");
    if (!std::regex_search(json, match, hash_re)) {
        error_msg = "Missing or invalid hash field";
        return false;
    }
    snapshot.hash = match[1].str();

    snapshot.params.clear();
    const std::regex param_re(
        "\\{\\s*\\\"name\\\"\\s*:\\s*\\\"((?:\\\\.|[^\\\"])*)\\\"\\s*,\\s*"
        "\\\"type\\\"\\s*:\\s*\\\"((?:\\\\.|[^\\\"])*)\\\"\\s*,\\s*"
        "\\\"value\\\"\\s*:\\s*\\\"((?:\\\\.|[^\\\"])*)\\\"\\s*\\}");

    auto begin = std::sregex_iterator(json.begin(), json.end(), param_re);
    auto end = std::sregex_iterator();

    for (auto it = begin; it != end; ++it) {
        const auto& m = *it;
        snapshot.params.push_back(SnapshotParam{
            json_unescape(m[1].str()),
            json_unescape(m[2].str()),
            json_unescape(m[3].str()),
        });
    }

    if (snapshot.params.empty()) {
        error_msg = "No params parsed";
        return false;
    }

    return true;
}

std::string compute_snapshot_hash_from_params(const std::vector<SnapshotParam>& params)
{
    // ----------- Sorting params and computing SHA-256 hash -----------
    std::vector<SnapshotParam> sorted = params;
    std::sort(sorted.begin(), sorted.end(), [](const SnapshotParam& a, const SnapshotParam& b) {
        if (a.name != b.name) {
            return a.name < b.name;
        }
        if (a.type != b.type) {
            return a.type < b.type;
        }
        return a.value < b.value;
    });

    // ----------- Using first 32 hex chars as compact hash code -----------
    return sha256_hex(canonical_snapshot_payload(sorted)).substr(0, 32);
}

#include "src_scraper/web_scraper.h"

#include <curl/curl.h>

#include <chrono>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int64_t unix_epoch_ms_now_local()
{
    const auto now = std::chrono::system_clock::now();
    const auto epoch = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(epoch).count();
}

size_t write_callback(void* contents, size_t size, size_t nmemb, void* userp)
{
    // ----------- Appending HTTP response chunks -----------
    const size_t bytes = size * nmemb;
    auto* response = static_cast<std::string*>(userp);
    response->append(static_cast<char*>(contents), bytes);
    return bytes;
}

std::vector<std::string> split_csv_line(const std::string& line)
{
    // ----------- Splitting CSV line with quote support -----------
    std::vector<std::string> cols;
    std::string current;
    bool in_quotes = false;

    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];

        if (c == '"') {
            if (in_quotes && i + 1 < line.size() && line[i + 1] == '"') {
                current.push_back('"');
                ++i;
            } else {
                in_quotes = !in_quotes;
            }
        } else if (c == ',' && !in_quotes) {
            cols.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }

    cols.push_back(current);
    return cols;
}

std::vector<std::string> split_param_line(const std::string& line)
{
    // ----------- Splitting params line (whitespace/csv fallback) -----------
    // The reference.params payload is typically tab/whitespace-separated:
    // Vehicle-Id Component-Id Name Value Type
    // 1	1	ASPD_BETA_GATE	1	6
    // but we still support comma-separated rows as a fallback.
    if (line.find(',') != std::string::npos) {
        return split_csv_line(line);
    }

    std::vector<std::string> cols;
    std::istringstream iss{line};
    std::string token;
    while (iss >> token) {
        cols.push_back(token);
    }
    return cols;
}

std::string http_get(const std::string& url, int64_t* out_fetch_completed_ms)
{
    // ----------- Downloading reference file over HTTP -----------
    (void)url;

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        throw std::runtime_error("Failed to initialize libcurl");
    }

    std::string response;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 250L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 1000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

    const CURLcode result = curl_easy_perform(curl);

    long status_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status_code);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK) {
        throw std::runtime_error(
            std::string("Failed to download params from URL: ") + curl_easy_strerror(result));
    }

    if (status_code < 200 || status_code >= 300) {
        throw std::runtime_error("Unexpected HTTP status code: " + std::to_string(status_code));
    }

    if (out_fetch_completed_ms != nullptr) {
        *out_fetch_completed_ms = unix_epoch_ms_now_local();
    }

    return response;
}

} // namespace

std::vector<ParamInputRow> load_input_rows_from_web(
    const std::string& url,
    int64_t* out_fetch_completed_ms)
{
    // ----------- Parsing downloaded params into input rows -----------
    const std::string content = http_get(url, out_fetch_completed_ms);

    std::vector<ParamInputRow> rows;
    std::stringstream ss{content};
    std::string line;

    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        if (line.empty() || line[0] == '#') {
            continue;
        }

        const auto cols = split_param_line(line);

        // Expected source format:
        // Vehicle-Id,Component-Id,Name,Value,Type
        if (cols.size() < 5) {
            continue;
        }

        char mapped_type = '\0';
        if (cols[4] == "6") {
            mapped_type = 'I';
        } else if (cols[4] == "9") {
            mapped_type = 'F';
        } else {
            continue;
        }

        rows.push_back(ParamInputRow{cols[2], cols[3], mapped_type});
    }

    return rows;
}

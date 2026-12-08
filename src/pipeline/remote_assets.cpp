#include "pipeline/remote_assets.hpp"

#include "core/http_download.hpp"
#include "core/logger.hpp"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

namespace wowee::pipeline {

namespace fs = std::filesystem;

namespace {

std::string trim(std::string text) {
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
    text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(), text.end());
    return text;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

/// Paths in the manifest are already lowercase ASCII with forward slashes, but
/// a stray space or a non-ASCII character in an archive would otherwise split
/// the request line and take the whole transfer with it.
std::string encodePath(const std::string& path) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size() + 16);
    for (const unsigned char c : path) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                           c == '.' || c == '~' || c == '/';
        if (plain) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string readSmallFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    std::ostringstream out;
    out << file.rdbuf();
    return out.str();
}

bool writeSmallFile(const std::string& path, const std::string& body) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string partial = path + ".part";
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!file.good()) return false;
    }
    fs::remove(path, ec);
    fs::rename(partial, path, ec);
    if (ec) {
        fs::remove(partial, ec);
        return false;
    }
    return true;
}

uint32_t crcOfFile(const std::string& path, uint64_t cap) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return 0;
    uLong crc = crc32(0L, Z_NULL, 0);
    std::vector<char> buffer(1u << 20);
    uint64_t total = 0;
    while (file && total < cap) {
        const std::streamsize want = static_cast<std::streamsize>(
            std::min<uint64_t>(buffer.size(), cap - total));
        file.read(buffer.data(), want);
        const std::streamsize got = file.gcount();
        if (got <= 0) break;
        crc = crc32(crc, reinterpret_cast<const Bytef*>(buffer.data()),
                    static_cast<uInt>(got));
        total += static_cast<uint64_t>(got);
    }
    return static_cast<uint32_t>(crc & 0xFFFFFFFFu);
}

uint64_t fileSizeOf(const std::string& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    return ec ? 0 : static_cast<uint64_t>(size);
}

}  // namespace

bool RemoteAssets::configure(const std::string& dataPath, Config& out) {
    out = Config{};
    out.dataPath = dataPath;

    const char* url = std::getenv("WOWEE_DATA_URL");
    if (url && *url) out.baseUrl = trim(url);

    const char* token = std::getenv("WOWEE_DATA_TOKEN");
    if (token && *token) out.token = trim(token);

    const char* concurrency = std::getenv("WOWEE_DATA_CONCURRENCY");
    if (concurrency && *concurrency) {
        const int value = std::atoi(concurrency);
        if (value > 0) out.concurrency = std::min(value, 32);
    }

    // A phone has no environment to set, so the same three keys are also read
    // from a file beside the data. Dropping this file in place is how a fresh
    // install is aimed at a bridge without a rebuild.
    if (out.baseUrl.empty() || out.token.empty()) {
        std::ifstream file(fs::path(dataPath) / "remote.cfg");
        std::string line;
        while (std::getline(file, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            const auto equals = line.find('=');
            if (equals == std::string::npos) continue;
            const std::string key = lower(trim(line.substr(0, equals)));
            const std::string value = trim(line.substr(equals + 1));
            if (value.empty()) continue;
            if (key == "url" && out.baseUrl.empty()) out.baseUrl = value;
            else if (key == "token" && out.token.empty()) out.token = value;
            else if (key == "concurrency") {
                const int parsed = std::atoi(value.c_str());
                if (parsed > 0) out.concurrency = std::min(parsed, 32);
            }
        }
    }

    while (!out.baseUrl.empty() && out.baseUrl.back() == '/') out.baseUrl.pop_back();
    if (out.baseUrl.empty()) return false;
    return out.baseUrl.rfind("http://", 0) == 0 || out.baseUrl.rfind("https://", 0) == 0;
}

RemoteAssets::RemoteAssets(Config config) : config_(std::move(config)) {
    manifestPath_ = config_.dataPath + "/manifest.json";
    etagPath_ = config_.dataPath + "/.wowee-remote-etag";
    originPath_ = config_.dataPath + "/.wowee-remote-origin";

    std::error_code ec;
    fs::create_directories(config_.dataPath, ec);

    // The moment this tree became a sparse one. Anything older was here before
    // the bridge and is never evicted, so pointing the client at a bridge does
    // not put an existing full install on the chopping block.
    if (!fs::exists(originPath_, ec)) {
        std::ofstream stamp(originPath_, std::ios::binary | std::ios::trunc);
        stamp << "wowee remote cache\n";
    }
}

RemoteAssets::~RemoteAssets() = default;

std::string RemoteAssets::assetUrl(const std::string& relativePath) const {
    std::string path = relativePath;
    std::replace(path.begin(), path.end(), '\\', '/');
    return config_.baseUrl + "/" + encodePath(path);
}

bool RemoteAssets::refreshManifest() {
    const std::string etag = readSmallFile(etagPath_);

    core::HeaderList headers;
    if (!config_.token.empty()) headers.emplace_back("Authorization", "Bearer " + config_.token);
    if (!etag.empty()) headers.emplace_back("If-None-Match", etag);

    std::string body;
    const auto transfer = core::httpGetText(config_.baseUrl + "/manifest.json", body,
                                            512ull * 1024ull * 1024ull,
                                            config_.timeoutSeconds, 5, headers);
    if (!transfer.ok) {
        const bool have = fs::exists(manifestPath_);
        LOG_WARNING("Asset bridge unreachable (", transfer.error, "); ",
                    have ? "using the manifest already on disk"
                         : "and there is no manifest on disk yet");
        return have;
    }
    if (transfer.notModified) {
        LOG_INFO("Asset manifest unchanged (ETag match)");
        return fs::exists(manifestPath_);
    }
    // A truncated or proxied-to-an-HTML error page parses as "zero entries",
    // which looks exactly like an empty install. Refuse it here instead.
    if (body.find("\"entries\"") == std::string::npos) {
        LOG_ERROR("Asset bridge returned something that is not a manifest (",
                  body.size(), " bytes)");
        return fs::exists(manifestPath_);
    }

    if (!writeSmallFile(manifestPath_, body)) {
        LOG_ERROR("Could not write the asset manifest to ", manifestPath_);
        return fs::exists(manifestPath_);
    }
    if (!transfer.etag.empty()) writeSmallFile(etagPath_, transfer.etag);
    LOG_INFO("Asset manifest fetched from ", config_.baseUrl, " (", body.size() / 1024, " KB)");
    return true;
}

bool RemoteAssets::bridgeReachable() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return std::chrono::steady_clock::now() >= quietUntil_;
}

void RemoteAssets::noteFailure(const std::string& why) {
    failedDownloads_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(stateMutex_);
    ++consecutiveFailures_;
    if (consecutiveFailures_ >= 6 && std::chrono::steady_clock::now() >= quietUntil_) {
        // Not a per-file problem: the bridge, the tunnel or the network is
        // gone. Stop asking for a while so a cold world does not spend the
        // frame budget on socket timeouts.
        quietUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        consecutiveFailures_ = 0;
        LOG_WARNING("Asset bridge failing repeatedly (last: ", why,
                    "); pausing fetches for 20s");
    }
}

void RemoteAssets::noteSuccess() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    consecutiveFailures_ = 0;
}

bool RemoteAssets::ensureFile(const std::string& relativePath, const std::string& fsPath,
                              uint64_t expectedSize, uint32_t expectedCrc) {
    std::error_code ec;
    if (fs::exists(fsPath, ec)) {
        // A file that is the wrong size is a leftover from a killed process;
        // the .part rename is atomic, so this is only a stale extract.
        if (expectedSize == 0 || fileSizeOf(fsPath) == expectedSize) return true;
        LOG_WARNING("Cached asset has the wrong size, refetching: ", fsPath);
        fs::remove(fsPath, ec);
    }

    {
        std::lock_guard<std::mutex> lock(missingMutex_);
        if (missing_.find(relativePath) != missing_.end()) return false;
    }
    if (!bridgeReachable()) return false;

    std::shared_ptr<Gate> gate;
    bool owner = false;
    {
        std::lock_guard<std::mutex> lock(gatesMutex_);
        auto it = gates_.find(relativePath);
        if (it == gates_.end()) {
            gate = std::make_shared<Gate>();
            gates_.emplace(relativePath, gate);
            owner = true;
        } else {
            gate = it->second;
        }
    }

    if (!owner) {
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->cv.wait(lock, [&gate] { return gate->done; });
        return gate->ok;
    }

    bool ok = false;
    try {
        Slot slot(*this);
        ok = fetchOne(relativePath, fsPath, expectedSize, expectedCrc);
    } catch (...) {
        // A gate that never resolves hangs every thread waiting on this path,
        // so even an allocation failure has to answer.
        LOG_WARNING("Asset fetch threw for ", relativePath);
        ok = false;
    }

    {
        std::lock_guard<std::mutex> lock(gatesMutex_);
        gates_.erase(relativePath);
    }
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        gate->done = true;
        gate->ok = ok;
    }
    gate->cv.notify_all();
    return ok;
}

bool RemoteAssets::fetchOne(const std::string& relativePath, const std::string& fsPath,
                            uint64_t expectedSize, uint32_t expectedCrc) {
    core::HeaderList headers;
    if (!config_.token.empty()) headers.emplace_back("Authorization", "Bearer " + config_.token);

    const std::string url = assetUrl(relativePath);
    const auto transfer = core::httpDownloadFile(url, fsPath, config_.timeoutSeconds, 5, headers);
    if (!transfer.ok) {
        if (transfer.status == 404 || transfer.status == 403) {
            std::lock_guard<std::mutex> lock(missingMutex_);
            if (missing_.size() < 20000) missing_.insert(relativePath);
        }
        noteFailure(transfer.error.empty() ? ("HTTP " + std::to_string(transfer.status))
                                           : transfer.error);
        LOG_WARNING("Asset fetch failed: ", relativePath, " (", transfer.error, ")");
        return false;
    }

    if (expectedSize != 0 && transfer.bytes != expectedSize) {
        std::error_code ec;
        fs::remove(fsPath, ec);
        noteFailure("size mismatch");
        LOG_WARNING("Asset fetch size mismatch: ", relativePath, " got ", transfer.bytes,
                    " expected ", expectedSize);
        return false;
    }

    // The manifest carries the extractor's CRC. Checking it here turns a
    // half-torn transfer or a caching proxy that answers with the wrong body
    // into one warning instead of a texture that decodes to noise.
    if (expectedCrc != 0 && transfer.bytes < (512ull << 20)) {
        const uint32_t actual = crcOfFile(fsPath, transfer.bytes);
        if (actual != expectedCrc) {
            std::error_code ec;
            fs::remove(fsPath, ec);
            noteFailure("crc mismatch");
            LOG_WARNING("Asset fetch failed its CRC: ", relativePath, " (expected ",
                        expectedCrc, ", got ", actual, ")");
            return false;
        }
    }

    bytesDownloaded_.fetch_add(transfer.bytes, std::memory_order_relaxed);
    filesDownloaded_.fetch_add(1, std::memory_order_relaxed);
    noteSuccess();
    LOG_DEBUG("Fetched asset: ", relativePath, " (", transfer.bytes, " bytes)");

    maybeReclaimSpace();
    return true;
}

void RemoteAssets::maybeReclaimSpace() {
    std::error_code ec;
    const auto space = fs::space(config_.dataPath, ec);
    if (ec) return;
    const uint64_t lowWater = 512ull * 1024ull * 1024ull;
    if (space.available >= lowWater) return;
    if (reclaiming_.exchange(true)) return;

    struct Candidate {
        fs::path path;
        fs::file_time_type written;
        uint64_t size;
    };
    std::vector<Candidate> candidates;

    std::error_code stampError;
    const auto stamp = fs::last_write_time(originPath_, stampError);
    const bool haveStamp = !stampError;

    std::error_code walkError;
    fs::recursive_directory_iterator it(config_.dataPath,
                                        fs::directory_options::skip_permission_denied,
                                        walkError);
    const fs::recursive_directory_iterator end;
    for (; !walkError && it != end; it.increment(walkError)) {
        const auto& entry = *it;
        if (!entry.is_regular_file(walkError)) continue;
        const std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        if (name == "manifest.json") continue;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".part") == 0) {
            std::error_code removeError;
            fs::remove(entry.path(), removeError);
            continue;
        }
        std::error_code timeError;
        const auto written = entry.last_write_time(timeError);
        if (timeError) continue;
        // Only what the bridge put here. An extracted tree that predates the
        // first remote start is the player's, not the cache's.
        if (haveStamp && written < stamp) continue;
        std::error_code sizeError;
        const auto size = entry.file_size(sizeError);
        if (sizeError) continue;
        candidates.push_back({entry.path(), written, static_cast<uint64_t>(size)});
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.written < b.written; });

    uint64_t removed = 0;
    const uint64_t target = 2ull * 1024ull * 1024ull * 1024ull;
    for (const auto& candidate : candidates) {
        if (space.available + removed >= target) break;
        std::error_code removeError;
        fs::remove(candidate.path, removeError);
        if (!removeError) removed += candidate.size;
    }
    reclaiming_.store(false);

    if (removed > 0) {
        LOG_INFO("Storage low: evicted ", removed / (1024 * 1024),
                 " MB of downloaded assets (", candidates.size(), " files tracked)");
    }
}

std::string RemoteAssets::describe() const {
    std::ostringstream out;
    out << "bridge " << config_.baseUrl << ": "
        << filesDownloaded_.load(std::memory_order_relaxed) << " files, "
        << bytesDownloaded_.load(std::memory_order_relaxed) / (1024 * 1024) << " MB fetched, "
        << failedDownloads_.load(std::memory_order_relaxed) << " failed";
    return out.str();
}

}  // namespace wowee::pipeline

#pragma once

/// The thin client's half of the bridge: fetch an asset the moment the client
/// opens it, keep it on disk, and never download the same file twice at once.
///
/// WoWee reads a loose tree indexed by manifest.json. Pointed at a bridge, the
/// tree is allowed to be incomplete: a read for a file that is not on disk yet
/// blocks until the file arrives, and from then on it is an ordinary loose
/// file. The install stays small because nothing downloads until something
/// asks for it, and the tree stays compatible with everything else in the
/// codebase because a downloaded file lands exactly where the extractor would
/// have put it.
///
/// Configuration, first match wins:
///   WOWEE_DATA_URL        e.g. http://192.168.0.10:8787 or https://host/wowee
///   <dataPath>/remote.cfg   one `url=`, `token=` or `concurrency=` per line
///
/// Every method is safe to call from any thread. ensureFile blocks; it is for
/// the asset threads, not the render thread.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wowee::pipeline {

class RemoteAssets {
public:
    struct Config {
        std::string baseUrl;   ///< no trailing slash
        std::string dataPath;  ///< where manifest.json and the assets live
        std::string token;     ///< optional bearer token
        int concurrency = 6;   ///< simultaneous fetches
        int timeoutSeconds = 60;
    };

    /// Builds a Config from the environment and then `<dataPath>/remote.cfg`.
    /// Returns false when no URL is configured anywhere, which is the normal
    /// case for a local install.
    static bool configure(const std::string& dataPath, Config& out);

    explicit RemoteAssets(Config config);
    ~RemoteAssets();

    RemoteAssets(const RemoteAssets&) = delete;
    RemoteAssets& operator=(const RemoteAssets&) = delete;

    [[nodiscard]] const Config& config() const { return config_; }

    /// Downloads manifest.json into `<dataPath>/manifest.json` unless the
    /// stored ETag says the copy on disk is current. Returns whether a
    /// manifest is usable afterwards - a bridge that is down while a previous
    /// manifest exists still counts, so an offline launch works.
    bool refreshManifest();

    /// Makes `fsPath` exist. `relativePath` is the archive path the bridge
    /// serves; several threads asking for the same one produce one fetch and
    /// the same answer for all of them.
    bool ensureFile(const std::string& relativePath, const std::string& fsPath,
                    uint64_t expectedSize, uint32_t expectedCrc);

    [[nodiscard]] uint64_t bytesDownloaded() const {
        return bytesDownloaded_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t filesDownloaded() const {
        return filesDownloaded_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t failedDownloads() const {
        return failedDownloads_.load(std::memory_order_relaxed);
    }

    /// One line for the shutdown log: what the bridge cost this session.
    [[nodiscard]] std::string describe() const;

private:
    struct Gate {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool ok = false;
    };

    class Slot {
    public:
        explicit Slot(RemoteAssets& owner) : owner_(owner) {
            std::unique_lock<std::mutex> lock(owner_.slotsMutex_);
            owner_.slotsCv_.wait(lock, [this] {
                return owner_.activeSlots_ < owner_.config_.concurrency;
            });
            ++owner_.activeSlots_;
        }
        ~Slot() {
            {
                std::lock_guard<std::mutex> lock(owner_.slotsMutex_);
                --owner_.activeSlots_;
            }
            owner_.slotsCv_.notify_one();
        }
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;

    private:
        RemoteAssets& owner_;
    };

    bool fetchOne(const std::string& relativePath, const std::string& fsPath,
                  uint64_t expectedSize, uint32_t expectedCrc);
    [[nodiscard]] bool bridgeReachable();
    void noteFailure(const std::string& why);
    void noteSuccess();
    void maybeReclaimSpace();
    [[nodiscard]] std::string assetUrl(const std::string& relativePath) const;

    Config config_;
    std::string manifestPath_;
    std::string etagPath_;
    std::string originPath_;

    std::mutex gatesMutex_;
    std::unordered_map<std::string, std::shared_ptr<Gate>> gates_;

    std::mutex slotsMutex_;
    std::condition_variable slotsCv_;
    int activeSlots_ = 0;

    // A dead bridge must not cost one timeout per texture for a whole frame,
    // so failures are counted and the client stops asking for a while.
    std::mutex stateMutex_;
    int consecutiveFailures_ = 0;
    std::chrono::steady_clock::time_point quietUntil_{};

    // Files the bridge itself refused. A 404 will not become a 200 by asking
    // again thirty times per minute.
    std::mutex missingMutex_;
    std::unordered_set<std::string> missing_;

    std::atomic<uint64_t> bytesDownloaded_{0};
    std::atomic<uint64_t> filesDownloaded_{0};
    std::atomic<uint64_t> failedDownloads_{0};
    std::atomic<bool> reclaiming_{false};
};

}  // namespace wowee::pipeline

// SPDX-License-Identifier: Apache-2.0
#pragma once

// Background asset cooking service (RFC 0006 §3.5, §4 ED2). Runs cooker::Cooker asynchronously on
// the engine JobSystem (or a worker thread when jobs is null), coalesces dirty requests, and
// reports per-asset errors without discarding the last good cooked output.

#include "asset_browser.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/jobs.hpp>

#include <cooker.hpp>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace kagami::editor {

struct CookSummary {
    cooker::CookStats stats; ///< With the sources that failed.
    /// All of the source root. One that failed to cook has the error.
    std::vector<SourceAsset> sources;
    std::optional<Error> fatalError;
    bool manifestUpdated = false; ///< Since the summary that was taken last.
};

class CookService {
public:
    explicit CookService(cooker::CookOptions options);
    ~CookService();

    CookService(const CookService&) = delete;
    CookService& operator=(const CookService&) = delete;
    CookService(CookService&&) = delete;
    CookService& operator=(CookService&&) = delete;

    /// Schedules a cook pass; coalesces repeated calls while a cook is already running.
    void requestCook();

    /// Non-blocking poll for the most recently finished cook summary.
    [[nodiscard]] std::optional<CookSummary> pollCompletion();

    /// Whether a cook pass is running or queued, or pollCompletion() has one to give.
    [[nodiscard]] bool busy() const noexcept;

    /// Blocks until all queued cook work finishes (for shutdown and deterministic tests).
    void waitIdle();

private:
    void launchLocked();
    void runLoop();
    [[nodiscard]] CookSummary runOnce();

    cooker::CookOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable idleCv_;
    bool running_ = false;
    bool dirty_ = false;
    bool stopping_ = false;
    std::optional<CookSummary> latest_;
    JobCounter counter_;
    std::thread worker_;
};

} // namespace kagami::editor

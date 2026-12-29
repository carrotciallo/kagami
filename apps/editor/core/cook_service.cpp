// SPDX-License-Identifier: Apache-2.0
#include "cook_service.hpp"

#include <algorithm>
#include <utility>

namespace kagami::editor {
CookService::CookService(cooker::CookOptions options) : options_(std::move(options)) {
    // Always defer GC while serving live readers in the editor.
    options_.deferGarbageCollection = true;
}

CookService::~CookService() {
    {
        const std::scoped_lock lock(mutex_);
        stopping_ = true;
        dirty_ = false;
    }
    waitIdle();
}

void CookService::requestCook() {
    std::thread oldWorker;
    {
        const std::scoped_lock lock(mutex_);
        if (stopping_) {
            return;
        }
        dirty_ = true;
        if (running_) {
            return;
        }
        if (worker_.joinable()) {
            oldWorker = std::move(worker_);
        }
        running_ = true;
        launchLocked();
    }
    if (oldWorker.joinable()) {
        oldWorker.join();
    }
}

std::optional<CookSummary> CookService::pollCompletion() {
    const std::scoped_lock lock(mutex_);
    if (!latest_) {
        return std::nullopt;
    }
    return std::exchange(latest_, std::nullopt);
}

bool CookService::busy() const noexcept {
    const std::scoped_lock lock(mutex_);
    return running_ || dirty_ || latest_.has_value();
}

void CookService::waitIdle() {
    std::thread toJoin;
    {
        std::unique_lock lock(mutex_);
        idleCv_.wait(lock, [this] { return !running_ && !dirty_; });
        if (worker_.joinable()) {
            toJoin = std::move(worker_);
        }
    }
    if (options_.jobs != nullptr) {
        options_.jobs->wait(counter_);
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

void CookService::launchLocked() {
    if (options_.jobs != nullptr) {
        const Job job{
            .function = [](void* data) { static_cast<CookService*>(data)->runLoop(); },
            .userData = this,
        };
        options_.jobs->submitBackground(job, counter_);
    } else {
        worker_ = std::thread([this] { runLoop(); });
    }
}

void CookService::runLoop() {
    for (;;) {
        {
            const std::scoped_lock lock(mutex_);
            if (stopping_ || !dirty_) {
                running_ = false;
                idleCv_.notify_all();
                return;
            }
            dirty_ = false;
        }

        CookSummary summary = runOnce();

        {
            const std::scoped_lock lock(mutex_);
            // The pass before may be one that nobody has taken yet.
            summary.manifestUpdated |= latest_ && latest_->manifestUpdated;
            latest_ = std::move(summary);
            if (stopping_ || !dirty_) {
                running_ = false;
                idleCv_.notify_all();
                return;
            }
        }
    }
}

CookSummary CookService::runOnce() {
    CookSummary summary;
    auto cooker = cooker::Cooker::open(options_);
    if (!cooker) {
        summary.fatalError = cooker.error();
        return summary;
    }
    auto stats = cooker->cookAll();
    if (!stats) {
        summary.fatalError = stats.error();
        return summary;
    }
    summary.stats = *stats;
    summary.manifestUpdated = (stats->misses + stats->removed) > 0;
    summary.sources = scanSourceAssets(options_.sourceRoot, options_.searchPaths);
    for (SourceAsset& source : summary.sources) {
        const std::string meta =
            source.metaPath.lexically_relative(options_.sourceRoot).generic_string();
        if (const auto failure =
                std::ranges::find(stats->failures, meta, &cooker::CookFailure::meta);
            failure != stats->failures.end()) {
            source.error = failure->message;
        }
    }
    return summary;
}

} // namespace kagami::editor

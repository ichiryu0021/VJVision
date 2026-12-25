#pragma once

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "LifecycleListener.hpp"

namespace beatlink {

class LifecycleParticipant {
public:
    virtual ~LifecycleParticipant() = default;

    void addLifecycleListener(const LifecycleListenerPtr& listener) {
        if (!listener) {
            return;
        }
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        lifecycleListeners_.push_back(listener);
    }

    void addLifecycleListener(LifecycleCallback started, LifecycleCallback stopped) {
        addLifecycleListener(std::make_shared<LifecycleCallbacks>(std::move(started), std::move(stopped)));
    }

    void removeLifecycleListener(const LifecycleListenerPtr& listener) {
        if (!listener) {
            return;
        }
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        lifecycleListeners_.erase(
            std::remove(lifecycleListeners_.begin(), lifecycleListeners_.end(), listener),
            lifecycleListeners_.end());
    }

    std::vector<LifecycleListenerPtr> getLifecycleListeners() const {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        return lifecycleListeners_;
    }

    virtual bool isRunning() const = 0;

protected:
    // VJVision macOS fix: deliver lifecycle notifications synchronously on the
    // calling thread.  Upstream 0405b47 detached a fire-and-forget thread, so
    // DeviceFinder::stop()/VirtualCdj::stop() returned before
    // ConnectionManager::stop() (and BeatGridFinder::stop()) had run; the
    // detached callback then raced static destruction at process exit and
    // ~ConnectionManager aborted with std::terminate because its joinable
    // idleCloserThread_ had never been joined.  Synchronous delivery makes the
    // stop()/join chain deterministic, which vj_link_stop() relies on.
    // Listener errors are still swallowed, and the listener list is iterated
    // over a snapshot copy (so a callback may add/remove listeners safely).
    void deliverLifecycleAnnouncement(bool starting) {
        const auto listeners = getLifecycleListeners();
        for (const auto& listener : listeners) {
            if (!listener) {
                continue;
            }
            try {
                if (starting) {
                    listener->started(*this);
                } else {
                    listener->stopped(*this);
                }
            } catch (...) {
                // Swallow listener errors to avoid destabilizing lifecycle delivery.
            }
        }
    }

    void ensureRunning() const {
        if (!isRunning()) {
            throw std::runtime_error("LifecycleParticipant is not running");
        }
    }

private:
    mutable std::mutex lifecycleMutex_;
    std::vector<LifecycleListenerPtr> lifecycleListeners_;
};

} // namespace beatlink

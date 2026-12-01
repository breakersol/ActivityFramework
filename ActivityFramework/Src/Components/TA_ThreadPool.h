/*
 * Copyright [2025] [Shuang Zhu / Sol]
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef TA_THREADPOOL_H
#define TA_THREADPOOL_H

#include "TA_ActivityQueue.h"
#include "TA_ActivityProxy.h"
#include "TA_CommonTools.h"
#include "TA_MetaStringView.h"
#include "TA_ActivityFramework_global.h"

#include <thread>
#include <deque>
#include <semaphore>
#include <memory>
#include <atomic>
#include <shared_mutex>
#include <optional>

namespace CoreAsync {

class ACTIVITY_FRAMEWORK_EXPORT TA_ThreadPool {
  public:
    struct AndroidPlatformTag {};
    struct DefaultPlatformTag {};

#if defined(__ANDROID__)
    struct PlatformSelector {
        using Tag = AndroidPlatformTag;
        using ThreadModel = std::thread;
        using ActivityQueue = TA_ActivityQueue<std::shared_ptr<TA_ActivityProxy>, 10240>;

        struct ThreadState {
            ThreadState() = default;

            std::counting_semaphore<ActivityQueue::capacity()> resource{0};
            std::atomic_bool isBusy{false};
            std::atomic_bool stopRequested{false};
        };
    };
#else
    struct PlatformSelector {
        using Tag = DefaultPlatformTag;
        using ThreadModel = std::jthread;
        using ActivityQueue = TA_ActivityQueue<std::shared_ptr<TA_ActivityProxy>, 10240>;

        struct ThreadState {
            ThreadState() = default;

            std::counting_semaphore<ActivityQueue::capacity()> resource{0};
            std::atomic_bool isBusy{false};
        };
    };
#endif
    using QueueType = typename PlatformSelector::ActivityQueue;
    using LocalThread = typename PlatformSelector::ThreadModel;

    using LocalThreadHandle = TA_LocalThreadHandle;

    explicit TA_ThreadPool(std::size_t size = std::thread::hardware_concurrency())
        : m_workers(size), m_size(size) {
        init();
    }

    ~TA_ThreadPool() { shutDown(); }

    TA_ThreadPool(const TA_ThreadPool &pool) = delete;
    TA_ThreadPool(TA_ThreadPool &&pool) = delete;

    TA_ThreadPool &operator=(const TA_ThreadPool &pool) = delete;
    TA_ThreadPool &operator=(TA_ThreadPool &&pool) = delete;

    void shutDown();

    // Cooperative pause: already admitted activities may finish. Does not wait
    // for running activities; submissions remain allowed while paused.
    void pause();

    // Resume the existing workers. Does not restart a shut-down pool.
    void restore();

    LocalThreadHandle topPriorityThread(std::thread::id depencyThread) const {
        return selectTopPriorityThread(&depencyThread);
    }

    LocalThreadHandle topPriorityThread() const {
        return selectTopPriorityThread(nullptr);
    }

    std::optional<LocalThreadHandle> addThread();

    template <ActivityType Activity>
    [[nodiscard]] auto postActivity(Activity *pActivity, bool autoDelete = false) -> TA_ActivityResultFetcher {
        if (!pActivity)
            throw std::invalid_argument("Activity is null");
        std::shared_ptr<TA_ActivityProxy> pProxy{std::make_shared<TA_ActivityProxy>(pActivity, autoDelete)};
        return enqueueProxy(pProxy);
    }

    [[nodiscard]] auto postActivity(TA_ActivityProxy *&pActivity) -> TA_ActivityResultFetcher {
        if (!pActivity)
            throw std::invalid_argument("Activity proxy is null");
        auto weakRef = pActivity->weakRef();
        std::shared_ptr<TA_ActivityProxy> pProxy =
            weakRef.expired() ? std::shared_ptr<TA_ActivityProxy>(pActivity) : weakRef.lock();
        pActivity = nullptr;
        return enqueueProxy(pProxy);
    }

    [[nodiscard]] auto postActivity(const std::shared_ptr<TA_ActivityProxy> &pActivity) -> TA_ActivityResultFetcher {
        if (!pActivity)
            throw std::invalid_argument("Activity proxy is null");
        return enqueueProxy(pActivity);
    }

    std::size_t size() const { return m_size.load(std::memory_order_relaxed); }

    std::thread::id threadId(std::size_t idx) const {
        if (idx >= size()) {
            throw std::invalid_argument("Idx is out of the range of thread size");
        }
        return getWorker(idx)->m_thread.get_id();
    }

    LocalThreadHandle threadHandle(std::size_t idx) const {
        return {threadId(idx), idx};
    }

    bool contains(LocalThreadHandle handle) const {
        return handle.isValid() && handle.index() < size()
            && getWorker(handle.index())->m_thread.get_id() == handle.threadId();
    }

    void setThreadDetached(LocalThreadHandle handle) {
        if (!contains(handle)) {
            throw std::invalid_argument("Thread handle does not belong to this thread pool");
        }
        getWorker(handle.index())->m_thread.detach();
    }

  private:
    TA_ActivityResultFetcher enqueueProxy(const std::shared_ptr<TA_ActivityProxy> &activity) {
        auto submission = activity->prepareSubmission();
        if (!submission.has_value()) {
            throw std::runtime_error("Activity is not ready for submission");
        }

        const auto affinity = activity->affinityThread();
        if (affinity != LocalThreadHandle{} && !contains(affinity)) {
            throw std::invalid_argument("Affinity handle does not belong to this thread pool");
        }
        const auto dependencyThreadId = activity->dependencyThreadId();
        const auto threadHandle = affinity.isValid() ? affinity : topPriorityThread(dependencyThreadId);
        const std::size_t idx = threadHandle.index();
        auto worker = getWorker(idx);
        if (!worker->m_activityQueue.push(activity, std::move(*submission))) {
            throw std::runtime_error("Failed to push activity to queue");
        }

        worker->m_state.resource.release();
        return {activity};
    }

    struct Worker {
        PlatformSelector::ThreadState m_state;
        LocalThread m_thread;
        QueueType m_activityQueue;
        std::size_t m_stealIdx;
    };

    struct ThreadSnapshot {
        std::size_t index;
        Worker *worker {nullptr};
    };

    static bool betterThreadSnapshot(const ThreadSnapshot &lhs, const ThreadSnapshot &rhs) noexcept {
        std::size_t lhsQueueSize = lhs.worker ? lhs.worker->m_activityQueue.size() : 0;
        std::size_t rhsQueueSize = rhs.worker ? rhs.worker->m_activityQueue.size() : 0;
        if (lhsQueueSize != rhsQueueSize) {
            return lhsQueueSize < rhsQueueSize;
        }
        if (lhs.worker && rhs.worker) {
            if (lhs.worker->m_state.isBusy.load(std::memory_order_acquire) != rhs.worker->m_state.isBusy.load(std::memory_order_acquire)) {
                return !lhs.worker->m_state.isBusy.load(std::memory_order_acquire);
            }
        }
        return lhs.index < rhs.index;
    }

    LocalThreadHandle selectTopPriorityThread(const std::thread::id *dependencyThread) const {
        ThreadSnapshot bestThread{};
        std::size_t threadCount = size();
        for (std::size_t idx = 0; idx < threadCount; ++idx) {
            auto worker = getWorker(idx);
            if (dependencyThread && worker->m_thread.get_id() == *dependencyThread) {
                continue;
            }
            const ThreadSnapshot candidate = {
                idx,
                worker,
            };
            if (!bestThread.worker || betterThreadSnapshot(candidate, bestThread)) {
                bestThread = candidate;
            }
        }

        if (!bestThread.worker) {
            throw std::runtime_error("No available thread found in the thread pool.");
        }
        return LocalThreadHandle{getWorker(bestThread.index)->m_thread.get_id(), bestThread.index};
    }

    [[deprecated("Use the version with const std::thread::id * instead")]] LocalThreadHandle selectTopPriorityThread(std::optional<std::thread::id> dependencyThread) const {
        auto indices = std::views::iota(std::size_t{0}, size());

        auto validIndices = indices | std::views::filter([&](std::size_t idx) {
            return !(dependencyThread.has_value() && getWorker(idx)->m_thread.get_id() == dependencyThread.value());
        });

        auto bestIter = std::ranges::min_element(validIndices, [&](std::size_t lhs, std::size_t rhs) {
            auto lWorker = getWorker(lhs);
            auto rWorker = getWorker(rhs);
            ThreadSnapshot snapL = { lhs, lWorker };
            ThreadSnapshot snapR = { rhs, rWorker };
            
            return betterThreadSnapshot(snapL, snapR);
        });

        if (bestIter == validIndices.end()) {
            throw std::runtime_error("No available thread found in the thread pool.");
        }

        return LocalThreadHandle{getWorker(*bestIter)->m_thread.get_id(), *bestIter};
    }

    void init();
    bool trySteal(std::shared_ptr<TA_ActivityProxy> &stolenActivity, std::size_t excludedIdx);

    enum class RunState { Running, Paused, Stopping };

    void waitIfPaused();

    void releasePauseForShutdown();

    auto emplace() -> std::tuple<Worker*, std::size_t> {
        std::size_t idx {};
        auto workerPtr = std::make_unique<Worker>(PlatformSelector::ThreadState{}, LocalThread{}, QueueType{}, 0);
        Worker* rawPtr = workerPtr.get();
        {
            std::unique_lock lock(m_operationMutex);
            idx = size();
            auto runningExp = [&, idx]() {
                auto worker = getWorker(idx);
                while(!worker->m_state.stopRequested.load(std::memory_order_acquire)) {
                    worker->m_state.resource.acquire();
                    worker->m_state.isBusy.store(true, std::memory_order_release);
                    while (!worker->m_activityQueue.isEmpty()) {
                        waitIfPaused();
                        if (auto pActivity = worker->m_activityQueue.pop(); pActivity && pActivity.value()) {
                            (*pActivity.value())();
                        }
                    }
                    std::shared_ptr<TA_ActivityProxy> pStealActivity{nullptr};
                    waitIfPaused();
                    if (trySteal(pStealActivity, idx)) {
                        (*pStealActivity)();
                    }
                    worker->m_state.isBusy.store(false, std::memory_order_release);
                }
                TA_CommonTools::debugInfo(META_STRING("Shut down successuflly!\n"));
            };
            m_workers.emplace_back(std::move(workerPtr));
            rawPtr->m_stealIdx = (idx + 1) % (idx + 1);
            rawPtr->m_thread = LocalThread(std::move(runningExp));
            m_size.fetch_add(1, std::memory_order_release);
        }
        return {rawPtr, idx};
    }

    Worker* getWorker(std::size_t idx) const {
        std::shared_lock lock(m_operationMutex);
        if (idx >= m_workers.size()) {
            throw std::out_of_range("Worker index is out of range");
        }
        return m_workers[idx].get();
    }

  private:
    std::deque<std::unique_ptr<Worker>> m_workers;
    std::atomic<RunState> m_runState{RunState::Running};
    std::atomic<std::size_t> m_size;
    mutable std::shared_mutex m_operationMutex{};
};

struct ACTIVITY_FRAMEWORK_EXPORT TA_ThreadHolder {
    static void create(std::size_t size = std::thread::hardware_concurrency());
    static TA_ThreadPool &get();

    static std::optional<TA_ThreadPool::LocalThreadHandle> addThread();

  private:
    static TA_ThreadPool *m_pThreadPool;
};
} // namespace CoreAsync

#endif // TA_THREADPOOL_H

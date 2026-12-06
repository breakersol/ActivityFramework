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

#include "TA_ThreadPool.h"

namespace CoreAsync {
void TA_ThreadPool::pause() {
    auto expected = RunState::Running;
    m_runState.compare_exchange_strong(expected, RunState::Paused, std::memory_order_release);
}

void TA_ThreadPool::restore() {
    auto expected = RunState::Paused;
    if (m_runState.compare_exchange_strong(expected, RunState::Running, std::memory_order_release)) {
        m_runState.notify_all();
    }
}

void TA_ThreadPool::waitIfPaused() {
    m_runState.wait(RunState::Paused, std::memory_order_acquire);
}

void TA_ThreadPool::releasePauseForShutdown() {
    m_runState.store(RunState::Stopping, std::memory_order_release);
    m_runState.notify_all();
}

void TA_ThreadPool::setThreadDetached(LocalThreadHandle handle) {
    std::unique_lock lock(m_operationMutex);
    if (!handle.isValid() || handle.index() >= size()) {
        throw std::invalid_argument("Thread handle does not belong to this thread pool");
    }
    auto &worker = *m_workers[handle.index()];
    if (worker.m_thread.get_id() != handle.threadId()) {
        throw std::invalid_argument("Thread handle does not belong to this thread pool");
    }
    worker.m_detached.store(true, std::memory_order_relaxed);
} 

void TA_ThreadPool::init() {
    const auto threadCount = m_workers.size();
    // All worker queues must exist before the first thread can steal.
    for (std::size_t idx = 0; idx < threadCount; ++idx) {
        m_workers[idx] = std::make_unique<Worker>(LocalThread{}, (idx + 1) % threadCount);
    }

    std::size_t started = 0;
    try {
        for (; started < threadCount; ++started) {
            auto *worker = m_workers[started].get();
#if defined(__ANDROID__)
            worker->m_thread = LocalThread([this, worker, idx = started]() {
                while (!worker->m_state.stopRequested.load(std::memory_order_acquire)) {
#else
            worker->m_thread = LocalThread([this, worker, idx = started](const std::stop_token &stop) {
                while (!stop.stop_requested()) {
#endif
                    worker->m_state.resource.acquire();
                    worker->m_state.isBusy.store(true, std::memory_order_release);
                    while (!worker->m_activityQueue.isEmpty()) {
                        waitIfPaused();
                        if (auto activity = worker->m_activityQueue.pop(); activity && activity.value()) {
                            (*activity.value())();
                        }
                    }
                    std::shared_ptr<TA_ActivityProxy> stolenActivity;
                    waitIfPaused();
                    if (trySteal(stolenActivity, idx)) {
                        (*stolenActivity)();
                    }
                    worker->m_state.isBusy.store(false, std::memory_order_release);
                }
                TA_CommonTools::debugInfo(META_STRING("Shut down successfully!\n"));
            });
        }
    } catch (...) {
        for (std::size_t idx = 0; idx < started; ++idx) {
            auto *worker = m_workers[idx].get();
#if defined(__ANDROID__)
            worker->m_state.stopRequested.store(true, std::memory_order_release);
#else
            worker->m_thread.request_stop();
#endif
            worker->m_state.resource.release();
            worker->m_thread.join();
        }
        throw;
    }
}

#if defined(__ANDROID__)
void TA_ThreadPool::shutDown() {
    releasePauseForShutdown();
    std::size_t threadSize = size();
    std::shared_lock lock(m_operationMutex);
    for (std::size_t idx = 0; idx < threadSize; ++idx) {
        auto worker = m_workers[idx].get();
        worker->m_state.stopRequested.store(true, std::memory_order_release);
        worker->m_state.resource.release();
        worker->m_state.isBusy.store(false, std::memory_order_release);
    }
    std::ranges::for_each(m_workers, [](std::unique_ptr<Worker> &worker) {
        if (!worker->m_detached.load(std::memory_order_relaxed) && worker->m_thread.joinable()) {
            worker->m_thread.join();
        }
    });
    m_size.store(0, std::memory_order_release);
    m_workers.clear();
}

bool TA_ThreadPool::trySteal(std::shared_ptr<TA_ActivityProxy> &stolenActivity, std::size_t excludedIdx) {
    auto excludeWorker = getWorker(excludedIdx);
    std::size_t startIdx{excludeWorker->m_stealIdx};
    std::size_t idx{startIdx};
    std::size_t threadSize = size();
    do {
        if (idx != excludedIdx) {
            auto worker = getWorker(idx);
            auto activity = worker->m_activityQueue.tryPopStealable();
            if (activity && activity.value()) {
                stolenActivity = std::move(activity.value());
                return true;
            }
        }
        idx = (idx + 1) % threadSize;
    } while (idx != startIdx);
    stolenActivity = nullptr;
    return false;
}

std::optional<TA_ThreadPool::LocalThreadHandle> TA_ThreadPool::emplace() {
    std::size_t idx {};
    auto workerPtr = std::make_unique<Worker>(LocalThread{}, 0);
    Worker* rawPtr = workerPtr.get();
    {
        std::unique_lock lock(m_operationMutex);
        if (m_runState.load(std::memory_order_acquire) == RunState::Stopping) {
            return std::nullopt;
        }   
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
    return std::make_optional(TA_ThreadPool::LocalThreadHandle{rawPtr->m_thread.get_id(), idx});
}

#else
void TA_ThreadPool::shutDown() {
    releasePauseForShutdown();
    std::shared_lock lock(m_operationMutex);
    std::size_t threadSize = size();
    for (std::size_t idx = 0; idx < threadSize; ++idx) {
        auto worker = m_workers[idx].get();
        worker->m_thread.request_stop();
        worker->m_state.resource.release();
        worker->m_state.isBusy.store(false, std::memory_order_release);
    }
    std::ranges::for_each(m_workers, [](std::unique_ptr<Worker> &worker) {
        if (!worker->m_detached.load(std::memory_order_relaxed) && worker->m_thread.joinable()) {
            worker->m_thread.join();
        }
    });
    m_size.store(0, std::memory_order_release);
    m_workers.clear();
}

bool TA_ThreadPool::trySteal(std::shared_ptr<TA_ActivityProxy> &stolenActivity, std::size_t excludedIdx) {
    auto excludeWorker = getWorker(excludedIdx);
    std::size_t startIdx{excludeWorker->m_stealIdx};
    std::size_t idx{startIdx};
    std::size_t threadSize = size();
    do {
        if (idx != excludedIdx) {
            auto worker = getWorker(idx);
            auto activity = worker->m_activityQueue.tryPopStealable();
            if (activity && activity.value()) {
                stolenActivity = std::move(activity.value());
                return true;
            }
        }
        idx = (idx + 1) % threadSize;
    } while (idx != startIdx);
    stolenActivity = nullptr;
    return false;
}

std::optional<TA_ThreadPool::LocalThreadHandle> TA_ThreadPool::emplace() {
    std::size_t idx {};
    auto workerPtr = std::make_unique<Worker>(LocalThread{}, 0);
    Worker* rawPtr = workerPtr.get();
    {
        std::unique_lock lock(m_operationMutex);
        if (m_runState.load(std::memory_order_acquire) == RunState::Stopping) {
            return std::nullopt;
        }
        idx = size();
        auto runningExp = [&, idx](const std::stop_token &st) {
            while (!st.stop_requested()) {
                auto worker = getWorker(idx);
                worker->m_state.resource.acquire();
                worker->m_state.isBusy.store(true, std::memory_order_release);
                while (!worker->m_activityQueue.isEmpty()) {
                    waitIfPaused();
                    if (auto pActivity = worker->m_activityQueue.pop(); pActivity && pActivity.value()) {
                        pActivity.value()->operator()();
                    }
                }
                std::shared_ptr<TA_ActivityProxy> pStolenActivity{nullptr};
                waitIfPaused();
                if (trySteal(pStolenActivity, idx)) {
                    (*pStolenActivity)();
                }
                worker->m_state.isBusy.store(false, std::memory_order_release);
            }
            TA_CommonTools::debugInfo(META_STRING("Shut down successuflly!\n"));
        };
        rawPtr->m_thread = LocalThread(std::move(runningExp));
        m_workers.emplace_back(std::move(workerPtr));
        rawPtr->m_stealIdx = (idx + 1) % (idx + 1);
        m_size.fetch_add(1, std::memory_order_release);
    }
    return std::make_optional(TA_ThreadPool::LocalThreadHandle{rawPtr->m_thread.get_id(), idx});
}
#endif

std::optional<TA_ThreadPool::LocalThreadHandle> TA_ThreadPool::addThread() {
    return emplace();
}

TA_ThreadPool* TA_ThreadHolder::m_pThreadPool = nullptr;

void TA_ThreadHolder::create(std::size_t size) {
    static std::once_flag flag;
    std::call_once(flag, [size]() {
        m_pThreadPool = new TA_ThreadPool(size);
    });
}

TA_ThreadPool &TA_ThreadHolder::get() {
    if(!m_pThreadPool)
        create(std::thread::hardware_concurrency());
    return *m_pThreadPool;
}

std::optional<TA_ThreadPool::LocalThreadHandle> TA_ThreadHolder::addThread() {
    if(!m_pThreadPool)
        create(std::thread::hardware_concurrency());
    return m_pThreadPool->addThread();
}

}

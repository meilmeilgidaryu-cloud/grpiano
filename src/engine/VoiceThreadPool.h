// Fixed-size, allocation-free voice worker pool for real-time rendering.
// Threads are created during engine preparation, never from the audio callback.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
 #include <intrin.h>
#elif defined(__i386__) || defined(__x86_64__)
 #include <immintrin.h>
#endif

namespace fmvst {

class VoiceThreadPool {
public:
    using Job = void (*)(void*, unsigned, unsigned) noexcept;
    static constexpr unsigned kMaxBackgroundWorkers = 3;

    VoiceThreadPool() = default;
    ~VoiceThreadPool() { shutdown(); }

    VoiceThreadPool(const VoiceThreadPool&) = delete;
    VoiceThreadPool& operator=(const VoiceThreadPool&) = delete;

    // Call only while the renderer is stopped or inactive. A four-core host
    // uses one caller plus three persistent workers; smaller hosts scale down.
    void prepare() noexcept {
        shutdown();
        const unsigned available = std::thread::hardware_concurrency();
        const unsigned wanted = available > 1
            ? std::min(kMaxBackgroundWorkers, available - 1) : 0;
        try {
            workers_.reserve(wanted);
            for (unsigned index = 0; index < wanted; ++index)
                workers_.emplace_back([this, index] { workerLoop(index + 1); });
        } catch (...) {
            shutdown();
            return;
        }
        workerCount_ = static_cast<unsigned>(workers_.size()) + 1;
    }

    void shutdown() noexcept {
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            stopping_ = true;
            generation_.fetch_add(1, std::memory_order_release);
        }
        workAvailable_.notify_all();
        for (auto& worker : workers_) {
            if (worker.joinable())
                worker.join();
        }
        workers_.clear();
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            stopping_ = false;
            job_ = nullptr;
            context_ = nullptr;
        }
        workerCount_ = 1;
        finishedWorkers_.store(0, std::memory_order_relaxed);
    }

    unsigned workerCount() const noexcept { return workerCount_; }
    bool hasBackgroundWorkers() const noexcept { return workerCount_ > 1; }

    // No mutex, allocation, or thread creation occurs on the dispatch path.
    // The caller executes worker 0 while the persistent workers process their
    // own jobs. Completion is joined before the caller can reuse job storage.
    void run(Job job, void* context) noexcept {
        if (job == nullptr)
            return;
        const unsigned count = workerCount_;
        if (count <= 1) {
            job(context, 0, 1);
            return;
        }

        job_ = job;
        context_ = context;
        finishedWorkers_.store(0, std::memory_order_relaxed);
        generation_.fetch_add(1, std::memory_order_release);
        workAvailable_.notify_all();

        job(context, 0, count);
        unsigned spins = 0;
        while (finishedWorkers_.load(std::memory_order_acquire) < count - 1) {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
            _mm_pause();
#elif defined(__i386__) || defined(__x86_64__)
            _mm_pause();
#else
            if ((++spins & 0xffu) == 0u)
                std::this_thread::yield();
#endif
#if defined(_MSC_VER) || defined(__i386__) || defined(__x86_64__)
            if ((++spins & 0x3ffu) == 0u)
                std::this_thread::yield();
#endif
        }
    }

private:
    void workerLoop(unsigned workerIndex) noexcept {
        // Ignore the generation increment used to stop a previous pool
        // incarnation. A new worker waits for its first real render job.
        std::uint64_t observedGeneration = generation_.load(std::memory_order_acquire);
        for (;;) {
            std::unique_lock<std::mutex> lock(waitMutex_);
            workAvailable_.wait(lock, [this, observedGeneration] {
                return stopping_ ||
                    generation_.load(std::memory_order_acquire) != observedGeneration;
            });
            if (stopping_)
                return;

            observedGeneration = generation_.load(std::memory_order_acquire);
            const Job job = job_;
            void* const context = context_;
            const unsigned count = workerCount_;
            lock.unlock();

            if (job != nullptr)
                job(context, workerIndex, count);
            finishedWorkers_.fetch_add(1, std::memory_order_release);
        }
    }

    std::vector<std::thread> workers_;
    std::mutex waitMutex_;
    std::condition_variable workAvailable_;
    std::atomic<std::uint64_t> generation_ {0};
    std::atomic<unsigned> finishedWorkers_ {0};
    Job job_ = nullptr;
    void* context_ = nullptr;
    bool stopping_ = false;
    unsigned workerCount_ = 1;
};

} // namespace fmvst

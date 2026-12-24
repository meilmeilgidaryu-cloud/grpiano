// Fixed-size, allocation-free voice worker pool for real-time rendering.
// Windows workers use auto-reset kernel events: no callback-side mutex and no
// condition-variable lost-wakeup window. Other platforms use a guarded CV.
#pragma once

#include <algorithm>
#include <array>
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

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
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

    // Start workers during prepare/deactivation, never inside process().
    // The caller plus at most three background workers fit a 4-core CPU.
    void prepare() noexcept {
        shutdown();
        const unsigned available = std::thread::hardware_concurrency();
        const unsigned wanted = available > 1
            ? std::min(kMaxBackgroundWorkers, available - 1) : 0;
        try {
            workers_.reserve(wanted);
            for (unsigned index = 0; index < wanted; ++index) {
#if defined(_WIN32)
                workerEvents_[index] = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (workerEvents_[index] == nullptr) {
                    shutdown();
                    return;
                }
#endif
                workers_.emplace_back([this, index] { workerLoop(index + 1); });
            }
        } catch (...) {
            shutdown();
            return;
        }
        workerCount_ = static_cast<unsigned>(workers_.size()) + 1;
    }

    void shutdown() noexcept {
#if defined(_WIN32)
        stopping_.store(true, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
        for (HANDLE event : workerEvents_) {
            if (event != nullptr)
                SetEvent(event);
        }
#else
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            stopping_.store(true, std::memory_order_release);
            generation_.fetch_add(1, std::memory_order_release);
        }
        workAvailable_.notify_all();
#endif
        for (auto& worker : workers_) {
            if (worker.joinable())
                worker.join();
        }
        workers_.clear();
#if defined(_WIN32)
        for (auto& event : workerEvents_) {
            if (event != nullptr) {
                CloseHandle(event);
                event = nullptr;
            }
        }
#endif
#if !defined(_WIN32)
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            context_.store(nullptr, std::memory_order_relaxed);
            job_.store(nullptr, std::memory_order_release);
            stopping_.store(false, std::memory_order_release);
        }
#else
        context_.store(nullptr, std::memory_order_relaxed);
        job_.store(nullptr, std::memory_order_release);
        stopping_.store(false, std::memory_order_release);
#endif
        workerCount_ = 1;
        finishedWorkers_.store(0, std::memory_order_relaxed);
    }

    unsigned workerCount() const noexcept { return workerCount_; }
    bool hasBackgroundWorkers() const noexcept { return workerCount_ > 1; }

    // No allocation, thread creation, or mutex acquisition occurs in the
    // Windows audio dispatch path. Each worker has a persistent auto-reset
    // event; a signal remains pending even if it has not reached Wait yet.
    void run(Job job, void* context) noexcept {
        if (job == nullptr)
            return;
        const unsigned count = workerCount_;
        if (count <= 1) {
            job(context, 0, 1);
            return;
        }

#if defined(_WIN32)
        context_.store(context, std::memory_order_relaxed);
        job_.store(job, std::memory_order_release);
        finishedWorkers_.store(0, std::memory_order_relaxed);
        generation_.fetch_add(1, std::memory_order_release);
        for (unsigned index = 0; index < count - 1; ++index)
            SetEvent(workerEvents_[index]);
#else
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            context_.store(context, std::memory_order_relaxed);
            job_.store(job, std::memory_order_release);
            finishedWorkers_.store(0, std::memory_order_relaxed);
            generation_.fetch_add(1, std::memory_order_release);
        }
        workAvailable_.notify_all();
#endif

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
#if defined(_WIN32)
    class MmcssThreadRegistration {
    public:
        using SetCharacteristicsFn = HANDLE (WINAPI*)(LPCWSTR, LPDWORD);
        using SetPriorityFn = BOOL (WINAPI*)(HANDLE, int);
        using RevertFn = BOOL (WINAPI*)(HANDLE);
        static constexpr int AVRT_PRIORITY_HIGH = 1;

        MmcssThreadRegistration() noexcept {
            module_ = LoadLibraryW(L"avrt.dll");
            if (module_ == nullptr) {
                (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                return;
            }

            const auto setCharacteristics = reinterpret_cast<SetCharacteristicsFn>(
                GetProcAddress(module_, "AvSetMmThreadCharacteristicsW"));
            setPriority_ = reinterpret_cast<SetPriorityFn>(
                GetProcAddress(module_, "AvSetMmThreadPriority"));
            revert_ = reinterpret_cast<RevertFn>(
                GetProcAddress(module_, "AvRevertMmThreadCharacteristics"));

            DWORD taskIndex = 0;
            if (setCharacteristics != nullptr) {
                // Pro Audio is intended for low-latency audio processing.
                // Fall back to the general Audio profile on restricted hosts.
                taskHandle_ = setCharacteristics(L"Pro Audio", &taskIndex);
                if (taskHandle_ == nullptr)
                    taskHandle_ = setCharacteristics(L"Audio", &taskIndex);
            }

            if (taskHandle_ != nullptr && setPriority_ != nullptr) {
                if (setPriority_(taskHandle_, AVRT_PRIORITY_HIGH))
                    return;
            }

            // MMCSS is optional. Retain the bounded fallback used on hosts
            // where the service or task profile is unavailable.
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        }

        ~MmcssThreadRegistration() {
            if (taskHandle_ != nullptr && revert_ != nullptr)
                (void)revert_(taskHandle_);
            if (module_ != nullptr)
                (void)FreeLibrary(module_);
        }

        MmcssThreadRegistration(const MmcssThreadRegistration&) = delete;
        MmcssThreadRegistration& operator=(const MmcssThreadRegistration&) = delete;

    private:
        HMODULE module_ = nullptr;
        HANDLE taskHandle_ = nullptr;
        SetPriorityFn setPriority_ = nullptr;
        RevertFn revert_ = nullptr;
    };
#endif

    void workerLoop(unsigned workerIndex) noexcept {
#if defined(_WIN32)
        // Register once at worker startup, outside the real-time dispatch path.
        const MmcssThreadRegistration mmcssRegistration;
        const HANDLE event = workerEvents_[workerIndex - 1];
        for (;;) {
            const DWORD waitResult = WaitForSingleObject(event, INFINITE);
            if (stopping_.load(std::memory_order_acquire))
                break;
            if (waitResult != WAIT_OBJECT_0)
                continue;

            // SetEvent/WaitForSingleObject and the generation acquire establish
            // publication of the callback's job/context fields.
            (void)generation_.load(std::memory_order_acquire);
            const Job job = job_.load(std::memory_order_acquire);
            void* const context = context_.load(std::memory_order_relaxed);
            const unsigned count = workerCount_;
            if (job != nullptr)
                job(context, workerIndex, count);
            finishedWorkers_.fetch_add(1, std::memory_order_release);
        }
#else
        std::uint64_t observedGeneration = generation_.load(std::memory_order_acquire);
        for (;;) {
            std::unique_lock<std::mutex> lock(waitMutex_);
            workAvailable_.wait(lock, [this, observedGeneration] {
                return stopping_.load(std::memory_order_acquire) ||
                    generation_.load(std::memory_order_acquire) != observedGeneration;
            });
            if (stopping_.load(std::memory_order_acquire))
                return;

            observedGeneration = generation_.load(std::memory_order_acquire);
            const Job job = job_.load(std::memory_order_acquire);
            void* const context = context_.load(std::memory_order_relaxed);
            const unsigned count = workerCount_;
            lock.unlock();

            if (job != nullptr)
                job(context, workerIndex, count);
            finishedWorkers_.fetch_add(1, std::memory_order_release);
        }
#endif
    }

    std::vector<std::thread> workers_;
#if defined(_WIN32)
    std::array<HANDLE, kMaxBackgroundWorkers> workerEvents_ {};
#else
    std::mutex waitMutex_;
    std::condition_variable workAvailable_;
#endif
    std::atomic<std::uint64_t> generation_ {0};
    std::atomic<unsigned> finishedWorkers_ {0};
    std::atomic<bool> stopping_ {false};
    std::atomic<Job> job_ {nullptr};
    std::atomic<void*> context_ {nullptr};
    unsigned workerCount_ = 1;
};

} // namespace fmvst

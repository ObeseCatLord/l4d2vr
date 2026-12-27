#pragma once

// 2.0.11 (review B05): config hot reload used to rewrite the VR settings
// (unordered_maps, strings, vectors) on the watcher thread while the game and
// render threads read them. ParseConfigFile now holds this lock exclusively,
// and the per-frame entry points (VR::Update, RenderView, CreateMove,
// DrawModelExecute) hold it shared for their whole run.
//
// Deadlock rules:
// - The writer never waits for readers: it only polls try_lock(), so a
//   pending writer never makes a new reader block (SRW locks would otherwise
//   queue readers behind it, and a reader that re-enters would deadlock).
// - A thread that already reads keeps its read (depth counter), so nested
//   entry points never lock twice.
// - A parse requested from inside a read (self-test step, overlay code
//   running in a frame) cannot take the write lock on that thread: the caller
//   gets false and hands the parse to the watcher thread.
// The reader blocks only while a parse is actually running (a few ms), with
// one bounded exception (2.0.16, review 2.0.15 C9): in multicore rendering the
// game and render threads can overlap their reads for good. A writer that has
// waited 100 ms asks for a gap, and a new outermost reader then waits for it a
// few ms (50 at most in every 250 ms). Bounded, so a reader that
// another reader waits for still gets in.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <thread>

namespace l4d2vr_config_lock
{
    class ConfigLock
    {
    public:
        class ReadScope
        {
        public:
            explicit ReadScope(ConfigLock& lock) : m_Lock(lock)
            {
                // The writing thread already has exclusive access.
                if (Depth()++ == 0 && WriteDepth() == 0)
                {
                    m_Lock.GiveWaitingWriterAGap();
                    m_Lock.m_Mutex.lock_shared();
                    m_Owns = true;
                }
            }
            ~ReadScope()
            {
                --Depth();
                if (m_Owns)
                    m_Lock.m_Mutex.unlock_shared();
            }
            ReadScope(const ReadScope&) = delete;
            ReadScope& operator=(const ReadScope&) = delete;

        private:
            ConfigLock& m_Lock;
            bool m_Owns = false;
        };

        class WriteScope
        {
        public:
            // timeout < 0: wait until the lock is free. A thread that holds
            // another lock a reader may wait for (the config overlay's state
            // mutex) must pass a timeout and handle Owns() == false.
            explicit WriteScope(ConfigLock& lock, std::chrono::milliseconds timeout = std::chrono::milliseconds(-1))
                : m_Lock(lock)
            {
                if (Depth() != 0 || WriteDepth() != 0)
                    return;   // the caller reads (cannot upgrade) or already writes
                const auto deadline = std::chrono::steady_clock::now() + (timeout.count() > 0 ? timeout : std::chrono::milliseconds(0));
                const std::int64_t startMs = NowMs();
                bool asked = false;
                while (!m_Lock.m_Mutex.try_lock())
                {
                    if (timeout.count() >= 0 && std::chrono::steady_clock::now() >= deadline)
                    {
                        if (asked) m_Lock.m_WritersWaiting.fetch_sub(1, std::memory_order_acq_rel);
                        return;
                    }
                    if (!asked && NowMs() - startMs >= kWriterPatienceMs)
                    {
                        asked = true;
                        m_Lock.m_WaitingSinceMs.store(startMs, std::memory_order_release);
                        m_Lock.m_WritersWaiting.fetch_add(1, std::memory_order_acq_rel);
                    }
                    // A 1 ms sleep can be 15 ms on Windows: longer than a gap.
                    if (asked)
                        std::this_thread::yield();
                    else
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (asked) m_Lock.m_WritersWaiting.fetch_sub(1, std::memory_order_acq_rel);
                m_Owns = true;
                ++WriteDepth();
            }
            ~WriteScope()
            {
                if (m_Owns)
                {
                    --WriteDepth();
                    m_Lock.m_Mutex.unlock();
                }
            }
            // False when the calling thread reads (the write must be deferred)
            // or the timeout passed.
            // True when it holds the lock, or an outer WriteScope on this thread does.
            bool Owns() const { return m_Owns || WriteDepth() != 0; }
            WriteScope(const WriteScope&) = delete;
            WriteScope& operator=(const WriteScope&) = delete;

        private:
            ConfigLock& m_Lock;
            bool m_Owns = false;
        };

        // A ReadScope when the lock exists (hooks that may run before VR does).
        class MaybeReadScope
        {
        public:
            explicit MaybeReadScope(ConfigLock* lock)
            {
                if (lock)
                    m_Scope.emplace(*lock);
            }

        private:
            std::optional<ReadScope> m_Scope;
        };

        // True on a thread inside a ReadScope (a parse must be deferred).
        static bool CurrentThreadReads() { return Depth() != 0; }

        static constexpr std::int64_t kWriterPatienceMs = 100;
        static constexpr std::int64_t kWindowMs = 250;
        // The gaps are the same moments for every thread (one thread's gap alone
        // is filled by the other's read): the first ms of each 250 ms of the
        // writer's wait, longer the longer it waited. How long a reader that
        // enters now stays out; 0 = not in a gap.
        static constexpr std::int64_t GapLeftMs(std::int64_t writerWaitedMs)
        {
            if (writerWaitedMs < kWindowMs) return 0;
            const std::int64_t windowStart = writerWaitedMs / kWindowMs * kWindowMs;
            const std::int64_t gap = windowStart / 20 < 50 ? windowStart / 20 : 50;
            const std::int64_t left = windowStart + gap - writerWaitedMs;
            return left > 0 ? left : 0;
        }

    private:
        static std::int64_t NowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        void GiveWaitingWriterAGap()
        {
            if (m_WritersWaiting.load(std::memory_order_acquire) == 0)
                return;
            const std::int64_t start = NowMs();
            const std::int64_t left = GapLeftMs(start - m_WaitingSinceMs.load(std::memory_order_acquire));
            while (m_WritersWaiting.load(std::memory_order_acquire) != 0 && NowMs() - start < left)
                std::this_thread::yield();
        }
        static int& Depth()
        {
            thread_local int depth = 0;
            return depth;
        }
        static int& WriteDepth()
        {
            thread_local int depth = 0;
            return depth;
        }

        std::shared_mutex m_Mutex;
        std::atomic<int> m_WritersWaiting{ 0 };
        std::atomic<std::int64_t> m_WaitingSinceMs{ 0 };
    };
}

#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace ps2x::runtime
{

// Thread-local flag indicating execution on the async VIF1 worker thread (E.11 / R2-43).
// Any EE-thread-only fence guard MUST early-return when t_onVif1Worker is true.
inline thread_local bool t_onVif1Worker = false;

inline bool ShouldSkipEeOnlyVif1Fence() noexcept
{
    return t_onVif1Worker;
}

// Reference lock/join discipline for async consumer arbiter (R2-45 / R2-46):
// - stop flag read/written ONLY under m
// - worker handle moved out under m, and join() called STRICTLY AFTER unlocking m
// - drain predicate is ALWAYS (q.empty() && !busy)
// - cvWork wakes consumer; cvIdle wakes draining/backpressured producers
template <typename WorkItem>
class SafeAsyncArbiterState
{
public:
    void Enqueue(WorkItem item)
    {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (stop_)
                return;
            q_.push_back(std::move(item));
        }
        cvWork_.notify_one();
    }

    // Blocks caller until queue is empty AND worker is not executing an item.
    // Caller MUST NOT hold m_ on entry.
    void Drain()
    {
        std::unique_lock<std::mutex> lock(m_);
        cvIdle_.wait(lock, [this]() noexcept { return q_.empty() && !busy_; });
    }

    // Shutdown without holding lock across join() (R2-45 / R2-46).
    void StopAndJoin()
    {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(m_);
            stop_ = true;
            toJoin = std::move(worker_);
        }
        cvWork_.notify_all();
        cvIdle_.notify_all();

        if (toJoin.joinable())
        {
            toJoin.join();
        }
    }

    void ResetAfterShutdown()
    {
        StopAndJoin();
        std::lock_guard<std::mutex> lock(m_);
        q_.clear();
        busy_ = false;
        stop_ = false;
    }

    template <typename ConsumeFn>
    void StartWorker(ConsumeFn consumeFn)
    {
        StopAndJoin();
        std::lock_guard<std::mutex> lock(m_);
        stop_ = false;
        busy_ = false;
        worker_ = std::thread([this, fn = std::move(consumeFn)]() mutable {
            while (true)
            {
                WorkItem item{};
                {
                    std::unique_lock<std::mutex> lock(m_);
                    cvWork_.wait(lock, [this]() noexcept { return stop_ || !q_.empty(); });
                    if (stop_ && q_.empty())
                        break;
                    item = std::move(q_.front());
                    q_.pop_front();
                    busy_ = true;
                }

                fn(item);

                {
                    std::lock_guard<std::mutex> lock(m_);
                    busy_ = false;
                    if (q_.empty())
                        cvIdle_.notify_all();
                }
            }

            std::lock_guard<std::mutex> lock(m_);
            busy_ = false;
            cvIdle_.notify_all();
        });
    }

private:
    std::mutex m_;
    std::condition_variable cvWork_;
    std::condition_variable cvIdle_;
    std::deque<WorkItem> q_;
    std::thread worker_;
    bool busy_ = false;
    bool stop_ = false;
};

} // namespace ps2x::runtime
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

// A timed wait that ends on time. Sleeps end late: macOS adds up to half of
// their length, Windows up to a tick of its timer. So this sleeps for part of
// what is left, again and again, and stays awake at the very end for about as
// long as its sleeps have been late.
//
// Remembers how late they were, so keep one per place that waits.
class PreciseWait
{
public:
    using Clock = std::chrono::steady_clock;

    // Like std::condition_variable::wait_until with a predicate.
    template <typename Predicate>
    bool until(std::condition_variable &cv, std::unique_lock<std::mutex> &lock,
               Clock::time_point deadline, Predicate predicate)
    {
        if (deadline == Clock::time_point::max())
        {
            cv.wait(lock, predicate);
            return true;
        }
        for (;;)
        {
            if (predicate())
            {
                return true;
            }
            const auto now = Clock::now();
            if (now >= deadline)
            {
                return false;
            }
            const auto left = deadline - now;
            if (left < m_awake + kShortestSleep)
            {
                lock.unlock();
                std::this_thread::yield();
                lock.lock();
                continue;
            }
            const auto sleep = (left - m_awake) / 2;
            if (cv.wait_for(lock, sleep) == std::cv_status::timeout)
            {
                slept(Clock::now() - now - sleep - sleep / 2);
            }
        }
    }

    Clock::duration awake() const { return m_awake; }

private:
    static constexpr Clock::duration kShortestSleep = std::chrono::microseconds(50);
    static constexpr Clock::duration kLeastAwake = std::chrono::microseconds(100);
    // Longer ones are the odd hiccup, not worth burning time for.
    static constexpr Clock::duration kMostAwake = std::chrono::milliseconds(2);

    void slept(Clock::duration late)
    {
        const auto change = late > m_awake ? (late - m_awake) / 4 : (late - m_awake) / 64;
        m_awake = std::clamp(m_awake + change, kLeastAwake, kMostAwake);
    }

    Clock::duration m_awake = std::chrono::microseconds(500);
};

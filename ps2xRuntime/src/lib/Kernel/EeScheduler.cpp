#include "runtime/ee_scheduler.h"
#include "EeHostPacing.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_native_iop.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

// How many times the executor re-entered guest code. The EE clock advances
// kGuestDispatchCycles per dispatch, so this is what paces the emulated frame.
std::atomic<uint64_t> g_eeGuestDispatchCount{0};
// Thrown EeDispatcherTransfers. Against g_eeGuestDispatchCount this says
// whether the executor is re-entering guest code because a transfer asked it
// to, or because the call chain has to be rebuilt after one.
std::atomic<uint64_t> g_eeTransferThrowCount{0};
// Transfers served by suspending the guest stack instead of unwinding it.
std::atomic<uint64_t> g_eeTransferSuspendCount{0};
// Temporary diagnostics for the movie-speed work: how often the run loop goes
// round, how many of those resume a suspended guest stack, and how often the
// post-dispatch event pump runs. Read by the sdlgpu stats line.
std::atomic<uint64_t> g_eeRunLoopIterations{0};
std::atomic<uint64_t> g_eeRunLoopResumeCount{0};
std::atomic<uint64_t> g_eeProcessPendingEventsCount{0};
std::atomic<uint64_t> g_eeEnterGuestCount{0};

namespace
{
    const uint64_t g_eeCycleScale = [] {
        const char *value = std::getenv("DQ8_EE_CYCLE_SCALE");
        const long long parsed = value ? std::atoll(value) : 0;
        return parsed > 0 ? static_cast<uint64_t>(parsed) : 1ull;
    }();

    const uint64_t g_eeDispatchHistogramInterval = [] {
        const char *value = std::getenv("DQ8_EE_DISPATCH_HISTOGRAM");
        const long long parsed = value ? std::atoll(value) : 0;
        return parsed > 0 ? static_cast<uint64_t>(parsed) : 0ull;
    }();
}

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankPeriodCycles = microsecondsToEeCycles(16667u);
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    struct VBlankPacingTrace
    {
        std::chrono::steady_clock::time_point window{};
        uint64_t starts = 0, rebases = 0, maxLatenessUs = 0, lines = 0;
    };
    thread_local VBlankPacingTrace g_vblankPacingTrace;
    const bool g_traceVBlankPacing = std::getenv("DQ8_VBLANK_PACING_TRACE") != nullptr;

    void traceVBlankPacing(uint64_t tick, uint64_t cycle,
                          std::chrono::steady_clock::time_point now,
                          const ee_host_pacing::VBlankBoundary &boundary)
    {
        if (!g_traceVBlankPacing || g_vblankPacingTrace.lines >= 600u)
            return;
        auto &trace = g_vblankPacingTrace;
        ++trace.starts;
        trace.rebases += boundary.rebased;
        const auto latenessUs = std::chrono::duration_cast<std::chrono::microseconds>(boundary.lateness).count();
        trace.maxLatenessUs = std::max(trace.maxLatenessUs, static_cast<uint64_t>(latenessUs));
        if (trace.lines != 0u && now - trace.window < std::chrono::seconds(2))
            return;
        const auto hostUs = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
        const auto nextHostUs = std::chrono::duration_cast<std::chrono::microseconds>(
            (boundary.host + kVBlankPeriod).time_since_epoch()).count();
        std::fprintf(stderr, "[VBlank pacing] tick=%llu cycle=%llu host_us=%lld starts=%llu rebases=%llu max_late_us=%llu next_host_us=%lld\n",
                     static_cast<unsigned long long>(tick), static_cast<unsigned long long>(cycle),
                     static_cast<long long>(hostUs), static_cast<unsigned long long>(trace.starts),
                     static_cast<unsigned long long>(trace.rebases), static_cast<unsigned long long>(trace.maxLatenessUs),
                     static_cast<long long>(nextHostUs));
        trace.window = now;
        trace.starts = trace.rebases = trace.maxLatenessUs = 0;
        ++trace.lines;
    }

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

EeScheduler::~EeScheduler()
{
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_readyMask = {};
    // Thread ids restart here, so keyed stacks would otherwise be stranded:
    // the pool below cannot reclaim them either.
    for (const auto &[key, top] : m_invocationStackTops)
    {
        m_freeInvocationStacks.push_back(top);
    }
    m_invocationStackTops.clear();
    m_threads.clear();
    m_exitedThread = {};
    m_threadIndex.fill(nullptr);
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_pendingIntcMask = 0u;
    m_pendingDmacMask = 0u;
    m_currentThreadId = 0;
    m_lastRunThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    m_dispatchedThreadId = 0;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_pendingEventCount.store(0u, std::memory_order_release);
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    g_vblankPacingTrace = {};
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threadIndex[kMainThreadId] = &m_threads.emplace(main.id, std::move(main)).first->second;
    m_readyQueues[0].push_back(kMainThreadId);
    refreshReadyMask(0);
    scheduleEvent(m_eeCycle + kVBlankPeriodCycles,
                  pacingNow() + kVBlankPeriod,
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshotNow();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        g_eeRunLoopIterations.fetch_add(1u, std::memory_order_relaxed);
        // Service events and preemption once between guest turns.
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                // About to sleep: nothing after this would service a pending
                // snapshot request until the guest runs again.
                publishSnapshotNow();
                waitForEvent();
                continue;
            }
            if (next)
            {
                if (next->id != m_lastRunThreadId)
                {
                    accountCycles(kThreadSwitchCycles);
                    m_lastRunThreadId = next->id;
                }
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);

        // Suspended part way through a guest call: its stack is still live, so
        // resume it rather than dispatching the saved pc, which points into the
        // middle of a function the fiber is already executing.
        if (running->inGuestCall)
        {
            g_eeRunLoopResumeCount.fetch_add(1u, std::memory_order_relaxed);
            enterGuest(*running);
            if (m_fiberException)
            {
                std::exception_ptr escaped;
                std::swap(escaped, m_fiberException);
                m_running.store(false, std::memory_order_release);
                publishSnapshotNow();
                std::rethrow_exception(escaped);
            }
            continue;
        }

        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                m_dispatchedThreadId = running->id;
                completion(running->activeContext());
                m_dispatchedThreadId = 0;
            }
            catch (const EeDispatcherTransfer &)
            {
                m_dispatchedThreadId = 0;
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
        m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
        m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
        m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            continue;
        }

        // Invocations nest onto the running thread, so a callback storm stacks
        // them faster than they retire -- DQ8's movie streaming reached depth 13
        // and exhausted the stack pool. Past this the rest simply stay queued.
        constexpr size_t kMaxInvocationDepth = 4u;
        if (!m_pendingInvocations.empty() &&
            running->invocations.size() < kMaxInvocationDepth)
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        g_eeGuestDispatchCount.fetch_add(1u, std::memory_order_relaxed);
        // DQ8_EE_DISPATCH_HISTOGRAM=N reports the guest addresses the executor
        // re-enters most often, every N dispatches. A spinning guest loop shows
        // up here as one address with a huge count.
        if (g_eeDispatchHistogramInterval != 0u)
        {
            static std::unordered_map<uint32_t, uint64_t> s_histogram;
            static uint64_t s_seen = 0u;
            ++s_histogram[context.pc];
            if (++s_seen >= g_eeDispatchHistogramInterval)
            {
                std::vector<std::pair<uint32_t, uint64_t>> top(s_histogram.begin(), s_histogram.end());
                std::partial_sort(top.begin(), top.begin() + std::min<size_t>(8u, top.size()), top.end(),
                                  [](const auto &l, const auto &r) { return l.second > r.second; });
                std::fprintf(stderr, "[ee] dispatch histogram over %llu:",
                             static_cast<unsigned long long>(s_seen));
                for (size_t i = 0u; i < std::min<size_t>(8u, top.size()); ++i)
                {
                    std::fprintf(stderr, " 0x%08x=%llu", top[i].first,
                                 static_cast<unsigned long long>(top[i].second));
                }
                std::fprintf(stderr, "\n");
                s_histogram.clear();
                s_seen = 0u;
            }
        }
        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        m_pendingFunction = function;
        m_pendingContext = &context;
        m_pendingInsideInterrupt =
            !running->invocations.empty() &&
            running->invocations.back().kind == GuestInvocationKind::Interrupt;
        enterGuest(*running);
        if (m_fiberException)
        {
            std::exception_ptr escaped;
            std::swap(escaped, m_fiberException);
            m_running.store(false, std::memory_order_release);
            publishSnapshotNow();
            std::rethrow_exception(escaped);
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    m_checkpointPending.store(true, std::memory_order_release);
    m_eventCv.notify_all();
}

namespace
{
    std::chrono::steady_clock::duration scaleDuration(std::chrono::steady_clock::duration duration, double factor)
    {
        // Exact at the default speed, so pacing that never changed is wall time.
        if (factor == 1.0)
        {
            return duration;
        }
        return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double, std::chrono::steady_clock::period>(static_cast<double>(duration.count()) * factor));
    }
}

std::chrono::steady_clock::time_point EeScheduler::pacingNowLocked(std::chrono::steady_clock::time_point wall) const
{
    if (m_pacingPaused)
    {
        return m_pacingBase;
    }
    // Unpaced time runs with the wall clock between the deadlines it jumps to.
    return m_pacingBase + scaleDuration(wall - m_pacingWallBase, m_pacingSpeed > 0.0 ? m_pacingSpeed : 1.0);
}

std::chrono::steady_clock::time_point EeScheduler::pacingNow() const
{
    // The wall clock is read under the lock, so no rebase can fall between
    // the two and set pacing time back.
    std::lock_guard lock(m_pacingMutex);
    return pacingNowLocked(ee_host_pacing::now());
}

void EeScheduler::rebasePacingLocked()
{
    // Pacing time carries on from where it is instead of jumping, and a pause
    // leaves no debt to catch up.
    const auto wall = ee_host_pacing::now();
    m_pacingBase = pacingNowLocked(wall);
    m_pacingWallBase = wall;
}

void EeScheduler::notifyPacingChanged()
{
    {
        std::lock_guard lock(m_eventMutex);
        m_pacingGeneration.fetch_add(1u, std::memory_order_acq_rel);
    }
    m_eventCv.notify_all();
}

template <typename Predicate>
bool EeScheduler::pacingWaitUntil(std::unique_lock<std::mutex> &lock,
                                  std::chrono::steady_clock::time_point deadline, Predicate predicate)
{
    for (;;)
    {
        if (predicate())
        {
            return true;
        }
        const uint64_t generation = m_pacingGeneration.load(std::memory_order_acquire);
        const auto readyOrChanged = [&]() {
            return predicate() || m_pacingGeneration.load(std::memory_order_acquire) != generation;
        };
        bool paused = false;
        bool reached = false;
        auto wallDeadline = std::chrono::steady_clock::time_point::max();
        {
            std::lock_guard pacingLock(m_pacingMutex);
            paused = m_pacingPaused;
            if (!paused && deadline != std::chrono::steady_clock::time_point::max())
            {
                if (m_pacingSpeed > 0.0)
                {
                    wallDeadline = m_pacingWallBase + scaleDuration(deadline - m_pacingBase, 1.0 / m_pacingSpeed);
                }
                else
                {
                    // Unpaced: instead of a host wait, pacing time jumps to the deadline.
                    const auto wall = ee_host_pacing::now();
                    if (pacingNowLocked(wall) < deadline)
                    {
                        m_pacingBase = deadline;
                        m_pacingWallBase = wall;
                    }
                    reached = true;
                }
            }
        }
        if (reached)
        {
            return predicate();
        }
        if (paused)
        {
            m_eventCv.wait(lock, readyOrChanged);
        }
        else if (!ee_host_pacing::waitUntil(m_eventCv, lock, wallDeadline, readyOrChanged))
        {
            return predicate();
        }
        // Woken by an event, or by a pause or speed change: check the
        // predicate, then measure the deadline again.
    }
}

void EeScheduler::setHostPaused(bool paused)
{
    {
        std::lock_guard lock(m_pacingMutex);
        if (paused == m_pacingPaused)
        {
            return;
        }
        rebasePacingLocked();
        m_pacingPaused = paused;
    }
    notifyPacingChanged();
}

void EeScheduler::setHostSpeed(double speed)
{
    // Zero, negative and non-finite speeds are all stored as 0: unpaced.
    const double stored = std::isfinite(speed) && speed > 0.0 ? speed : 0.0;
    {
        std::lock_guard lock(m_pacingMutex);
        if (stored == m_pacingSpeed)
        {
            return;
        }
        rebasePacingLocked();
        m_pacingSpeed = stored;
    }
    notifyPacingChanged();
}

bool EeScheduler::hostPaused() const
{
    std::lock_guard lock(m_pacingMutex);
    return m_pacingPaused;
}

double EeScheduler::hostSpeed() const
{
    std::lock_guard lock(m_pacingMutex);
    return m_pacingSpeed;
}

EeScheduler::VBlankTime EeScheduler::lastVBlank() const
{
    std::lock_guard lock(m_pacingMutex);
    if (m_pacingPaused || m_pacingSpeed <= 0.0)
    {
        return {m_vblankTick, m_pacingWallBase, {}};
    }
    const double perPacing = 1.0 / m_pacingSpeed;
    return {m_vblankTick, m_pacingWallBase + scaleDuration(m_vblankDue - m_pacingBase, perPacing),
            scaleDuration(kVBlankPeriod, perPacing)};
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_pendingEventCount.fetch_add(1u, std::memory_order_release);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
    accountCycles(cycles);

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    // DQ8_EE_CYCLE_SCALE multiplies the charge per guest safe point. The model
    // charges per inter-function branch and ignores the instructions between,
    // so it undercounts badly against a real 294 MHz EE; a spinning guest loop
    // then gets far more iterations per emulated frame than hardware allows.
    // Only raises the floor: a frame still cannot retire before its host
    // deadline, so this can never run the game faster than real time.
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles) * g_eeCycleScale;
    m_eeCycle += elapsed;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    reserveGuestStackFromAsyncPool(stack);
    publishSnapshot();
}

// Invocation stacks are carved from the top of RAM, where the EE kernel also
// puts a game's initial stack. Keep the pool below any guest stack.
void EeScheduler::reserveGuestStackFromAsyncPool(uint32_t guestStackBase)
{
    if (guestStackBase == 0u)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_runtime.m_asyncCallbackStackMutex);
    if (guestStackBase > m_runtime.m_asyncCallbackStackFloor &&
        guestStackBase < m_runtime.m_asyncCallbackStackTop)
    {
        m_runtime.m_asyncCallbackStackTop = guestStackBase;
    }
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 1 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threadIndex[id] = &m_threads.emplace(id, std::move(thread)).first->second;
    reserveGuestStackFromAsyncPool(params.stack);
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    releaseInvocationStacks(id);
    m_threadIndex[id] = nullptr;
    m_threads.erase(it);
    forgetLastRun(id);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        releaseInvocationStacks(id);
        if (static_cast<uint32_t>(id) <= kLastThreadId)
            m_threadIndex[id] = nullptr;
        // This usually runs on the record's own fiber, so the record has to
        // outlive the call; see m_exitedThread.
        m_exitedThread = m_threads.extract(id);
        forgetLastRun(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    g_eeTransferThrowCount.fetch_add(1u, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrentResumable(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            const int first = firstReadyPriority();
            if (first >= 0 && first < target->currentPriority)
            {
                m_rescheduleRequested = true;
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        // Rotating a singleton would immediately select this same thread.
        // Guest checkpoints still service timers and newly posted events.
        const int firstReady = firstReadyPriority();
        if ((firstReady < 0 || firstReady > priority) && !m_rescheduleRequested)
        {
            return KE_OK;
        }
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }

    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();

    // The thread stays runnable, so its C++ stack is still wanted: suspend it
    // rather than unwinding and rebuilding it. Only the executor's own stack
    // has nowhere to suspend to (direct-syscall tests, embedders), and it still
    // throws.
    if (m_activeFiber != nullptr)
    {
        g_eeTransferSuspendCount.fetch_add(1u, std::memory_order_relaxed);
        m_activeFiber->suspend();
        return;
    }

    g_eeTransferThrowCount.fetch_add(1u, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrentResumable(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrentResumable(EeWaitState{EeWaitReason::EventFlag,
                                      EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  pacingNow() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    g_eeTransferThrowCount.fetch_add(1u, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    g_eeTransferThrowCount.fetch_add(1u, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    uint32_t top = 0u;
    if (!m_freeInvocationStacks.empty())
    {
        top = m_freeInvocationStacks.back();
        m_freeInvocationStacks.pop_back();
    }
    else
    {
        top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    }
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

// Stacks are keyed per (thread, depth) and the pool only bumps down, so without
// this every thread that ever took an invocation holds 16 KiB forever -- DQ8
// starts one thread per movie and drained all 16 slots on the second one.
void EeScheduler::releaseInvocationStacks(int threadId)
{
    const uint64_t prefix = static_cast<uint64_t>(static_cast<uint32_t>(threadId)) << 32u;
    for (auto it = m_invocationStackTops.begin(); it != m_invocationStackTops.end();)
    {
        if ((it->first & 0xFFFFFFFF00000000ull) == prefix)
        {
            m_freeInvocationStacks.push_back(it->second);
            it = m_invocationStackTops.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    const uint32_t pending = dmac ? m_pendingDmacMask : m_pendingIntcMask;
    if (cause < 32u && (pending & (1u << cause)) != 0u)
        dispatchIrq(dmac, cause);
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
        const uint32_t cause = it->second.cause;
        const uint32_t pending = dmac ? m_pendingDmacMask : m_pendingIntcMask;
        if (enabled && cause < 32u && (pending & (1u << cause)) != 0u)
            dispatchIrq(dmac, cause);
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
            const uint32_t pending = dmac ? m_pendingDmacMask : m_pendingIntcMask;
            if ((pending & (1u << cause)) != 0u)
                dispatchIrq(dmac, cause);
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    // Device completion remains pending while its handler or mask is disabled.
    uint32_t &pending = dmac ? m_pendingDmacMask : m_pendingIntcMask;
    const uint32_t causeBit = cause < 32u ? (1u << cause) : 0u;
    pending |= causeBit;
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    if (!matching.empty())
        pending &= ~causeBit;
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        // Not handler.sp: that thread has moved on. $sp = 0 makes the
        // dispatcher hand out an invocation stack, as the EE does.
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    // The host presenter also observes this clock. m_vsyncTick belongs to the
    // executor; VBlankStart publishes the same value through the GS atomic.
    return m_runtime.memory().gs().vsyncTick.load(std::memory_order_acquire);
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    if (static_cast<uint32_t>(id) <= kLastThreadId)
        return m_threadIndex[id];
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    if (static_cast<uint32_t>(id) <= kLastThreadId)
        return m_threadIndex[id];
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    // Ask the executor to refresh, then return what it published last. One
    // scheduler operation of staleness is invisible to a debug panel, and the
    // idle path publishes unconditionally so a quiet scheduler still converges.
    m_snapshotWanted.store(true, std::memory_order_relaxed);
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    // Building this walks every thread, semaphore and event flag and sorts all
    // three. Called from ~40 scheduler operations it was 45% of EE thread time
    // during a movie, for state whose only readers are the debug panel and an
    // aggressive-log tick.
    if (!m_snapshotWanted.load(std::memory_order_relaxed) ||
        !m_snapshotWanted.exchange(false, std::memory_order_relaxed))
    {
        return;
    }
    publishSnapshotNow();
}

void EeScheduler::publishSnapshotNow()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0 && item.status == EeThreadStatus::Dormant)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        snapshot.pc = item.activeContext().pc;
        snapshot.ra = getRegU32(&item.activeContext(), 31);
        snapshot.sp = getRegU32(&item.activeContext(), 29);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::refreshReadyMask(int priority) noexcept
{
    const size_t word = static_cast<size_t>(priority) / 64u;
    const uint64_t bit = uint64_t{1} << (static_cast<size_t>(priority) % 64u);
    if (m_readyQueues[static_cast<size_t>(priority)].empty())
    {
        m_readyMask[word] &= ~bit;
    }
    else
    {
        m_readyMask[word] |= bit;
    }
}

int EeScheduler::firstReadyPriority() const noexcept
{
    for (size_t word = 0; word < m_readyMask.size(); ++word)
    {
        if (m_readyMask[word] != 0u)
        {
            return static_cast<int>(word * 64u +
                                    static_cast<size_t>(std::countr_zero(m_readyMask[word])));
        }
    }
    return -1;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
    refreshReadyMask(item.currentPriority);
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
    refreshReadyMask(item.currentPriority);
}

GuestThread *EeScheduler::selectReady()
{
    const int priority = firstReadyPriority();
    if (priority >= 0)
    {
        auto &queue = m_readyQueues[static_cast<size_t>(priority)];
        assert(!queue.empty());
        const int id = queue.front();
        queue.pop_front();
        refreshReadyMask(priority);
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::fiberEntry(void *user)
{
    auto *self = static_cast<EeScheduler *>(user);
    for (;;)
    {
        self->runPendingGuestCall();
        // The dispatch is over; hand the executor back its stack. Resumed when
        // this thread is scheduled again with a new pending call.
        self->m_activeFiber->suspend();
    }
}

// Runs on the fiber's stack. Nothing may escape it: an exception unwinding past
// the fiber entry has no frame to land on.
void EeScheduler::runPendingGuestCall()
{
    PS2Runtime::RecompiledFunction function = m_pendingFunction;
    R5900Context *context = m_pendingContext;
    m_pendingFunction = nullptr;
    m_pendingContext = nullptr;
    try
    {
        m_insideInterrupt = m_pendingInsideInterrupt;
        m_guestExecuting.store(true, std::memory_order_release);
        if (function != nullptr && context != nullptr)
        {
            function(m_rdram, context, &m_runtime);
        }
    }
    catch (const EeDispatcherTransfer &)
    {
        // A block, an invocation push or a thread exit. The stack is unwound,
        // so the next dispatch starts from the thread's saved pc again.
    }
    catch (...)
    {
        m_fiberException = std::current_exception();
    }
    m_guestExecuting.store(false, std::memory_order_release);
    m_insideInterrupt = false;
    m_dispatchedThreadId = 0;
}

void EeScheduler::enterGuest(GuestThread &thread)
{
    if (!thread.fiber)
    {
        // Sized for deeply nested guest call chains; mapped lazily, so the
        // resident cost is only the pages a thread actually touches.
        static const size_t stackBytes = [] {
            const char *value = std::getenv("DQ8_EE_FIBER_STACK_KB");
            const long long parsed = value ? std::atoll(value) : 0;
            const size_t kb = parsed > 0 ? static_cast<size_t>(parsed) : 8192u;
            return kb * 1024u;
        }();
        thread.fiber = std::make_unique<EeFiber>();
        if (!thread.fiber->create(&EeScheduler::fiberEntry, this, stackBytes))
        {
            thread.fiber.reset();
            throw std::runtime_error("EE scheduler could not allocate a guest fiber stack");
        }
    }

    assert(m_activeFiber == nullptr && "guest fibers must not nest");
    g_eeEnterGuestCount.fetch_add(1u, std::memory_order_relaxed);
    EeFiber *previous = m_activeFiber;
    m_activeFiber = thread.fiber.get();
    m_dispatchedThreadId = thread.id;
    thread.inGuestCall = true;
    m_activeFiber->resume();
    m_activeFiber = previous;
    // Cleared by the fiber when a dispatch finishes; still set means it
    // suspended part way through and its stack is waiting to be resumed.
    if (m_dispatchedThreadId == 0)
    {
        thread.inGuestCall = false;
    }
    // `thread` may have deleted itself; now that its fiber is suspended, the
    // record can go.
    if (!m_exitedThread.empty())
    {
        m_exitedThread = {};
    }
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    g_eeTransferThrowCount.fetch_add(1u, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

// Blocks and comes back where it left off. Only for waits that carry no
// completion -- a completion re-invokes its syscall on wake, which would run
// twice if the stack were still there -- and whose caller has nothing left to
// do afterwards, so returning here returns into the guest. blockCurrent()
// stays [[noreturn]] for everyone else, including the [[noreturn]] waitVSync
// and waitExternal, whose completions are optional.
void EeScheduler::blockCurrentResumable(EeWaitState wait)
{
    assert(!wait.completion && "a resumable block must not carry a completion");
    if (m_activeFiber == nullptr)
    {
        blockCurrent(std::move(wait));
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    g_eeTransferSuspendCount.fetch_add(1u, std::memory_order_relaxed);
    m_activeFiber->suspend();
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    g_eeProcessPendingEventsCount.fetch_add(1u, std::memory_order_relaxed);
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    // INTC VIF0 (4) and VIF1 (5), raised by a VIFcode carrying the i bit.
    const uint32_t vifInterrupts = m_runtime.memory().takePendingVifInterrupts();
    if ((vifInterrupts & 0x1u) != 0u)
    {
        dispatchIrq(false, 4u);
    }
    if ((vifInterrupts & 0x2u) != 0u)
    {
        dispatchIrq(false, 5u);
    }

    // A default-constructed deque still allocates, and this path is almost
    // always empty, so only build one when there is something to take.
    if (m_pendingEventCount.load(std::memory_order_acquire) != 0u)
    {
        std::unique_lock lock(m_eventMutex);
        if (!m_events.empty())
        {
            std::deque<EeEvent> pending;
            pending.swap(m_events);
            // Same mutex postEvent counts under, so a post that races this
            // either lands in the deque being drained or after this store.
            m_pendingEventCount.store(0u, std::memory_order_release);
            lock.unlock();
            for (const EeEvent &event : pending)
            {
                processEvent(event);
            }
        }
    }

    // The tail used to take m_eventMutex to ask m_events.empty(); the movie
    // thread pumps twice per yield at ~4M yields a second and the mutex pair
    // showed in its profile. The count plus the atomics answer the same
    // question.
    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
    const bool pendingWork = m_pendingEventCount.load(std::memory_order_acquire) != 0u ||
                             cycleEventDue ||
                             m_stopRequested.load(std::memory_order_acquire);
    m_checkpointPending.store(pendingWork, std::memory_order_release);
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    // Runs after every guest dispatch, so the common "nothing is due" case must
    // not cost a mutex, a clock read and a walk of m_deadlines. m_nextDeadlineCycle
    // is the minimum deadlineCycle, or 0 when there are none -- exactly the
    // condition the loop below would fail on.
    const uint64_t nextDeadline = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextDeadline == 0u || m_eeCycle < nextDeadline)
    {
        return;
    }

    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = pacingNow();
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                pacingWaitUntil(lock, pacingDeadline, [this]()
                                { return !m_events.empty() ||
                                         m_stopRequested.load(std::memory_order_acquire); });
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = pacingNow();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                // Preserve the guest event stream while bounding old host debt.
                // Both children belong to this same host VBlank boundary.
                const auto now = pacingNow();
                const auto boundary = ee_host_pacing::vblankBoundary(scheduled.hostDeadline, now, kVBlankPeriod);
                traceVBlankPacing(m_vsyncTick + 1u, scheduled.deadlineCycle, now, boundary);
                {
                    std::lock_guard lock(m_pacingMutex);
                    m_vblankTick = m_vsyncTick + 1u;
                    m_vblankDue = boundary.host;
                }
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              boundary.host + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                scheduleEvent(scheduled.deadlineCycle + kVBlankPeriodCycles,
                              boundary.host + kVBlankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ++m_vsyncTick;
        ps2_native_iop::advanceField();
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            // See dispatchIrq.
            SET_GPR_U32(&invocation.context, 29, 0u);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        // See dispatchIrq.
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = pacingNow() + eeCyclesToHostDuration(timerCycles);
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const bool signaled = pacingWaitUntil(lock, hostDeadline, [this]()
                                          { return !m_events.empty() ||
                                                   m_stopRequested.load(std::memory_order_acquire); });
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    const int first = firstReadyPriority();
    return first >= 0 && first <= last;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

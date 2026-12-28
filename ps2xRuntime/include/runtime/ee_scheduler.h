#pragma once

#include "ps2_runtime.h"
#include "runtime/ee_fiber.h"

#include <memory>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

// This exception is the EE equivalent of a longjmp to the dispatcher.  It is
// not an error and must only be caught at EeScheduler::run().
struct EeDispatcherTransfer final
{
};

enum class EeThreadStatus : uint8_t
{
    Running,
    Ready,
    Waiting,
    WaitingSuspended,
    Suspended,
    Dormant,
};

enum class EeWaitReason : uint8_t
{
    None,
    Sleep,
    Semaphore,
    EventFlag,
    VSync,
    External,
    Mpeg,
};

struct EeSemaphoreWait
{
    int id = 0;
};

struct EeEventFlagWait
{
    int id = 0;
    uint32_t bits = 0;
    uint32_t mode = 0;
    uint32_t resultAddress = 0;
};

struct EeVSyncWait
{
    uint64_t afterTick = 0;
    int fixedResult = -1;
};

struct EeExternalWait
{
    uint32_t type = 0;
    uint64_t token = 0;
};

using EeWaitPayload = std::variant<std::monostate,
                                   EeSemaphoreWait,
                                   EeEventFlagWait,
                                   EeVSyncWait,
                                   EeExternalWait>;

struct EeWaitState
{
    EeWaitReason reason = EeWaitReason::None;
    EeWaitPayload payload{};
    std::function<void(R5900Context &)> completion;
};

enum class GuestInvocationKind : uint8_t
{
    Interrupt,
    Alarm,
    GsCallback,
    RpcCallback,
    SyscallOverride,
    ExitHandler,
    HleCall,
};

struct GuestInvocation
{
    GuestInvocationKind kind = GuestInvocationKind::Interrupt;
    uint64_t sequence = 0;
    uint64_t tag = 0;
    R5900Context context{};
    std::function<void(const R5900Context &, R5900Context &)> onComplete;
};

struct GuestThread
{
    int id = 0;
    R5900Context context{};
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    uint32_t arg = 0;
    int initialPriority = 0;
    int currentPriority = 0;
    EeThreadStatus status = EeThreadStatus::Dormant;
    int suspendCount = 0;
    uint32_t wakeupCount = 0;
    bool ownsStack = false;
    uint32_t tlsBase = 0;
    EeWaitState wait{};
    std::function<void(R5900Context &)> resumeCompletion;
    std::vector<GuestInvocation> invocations;
    // Host stack this thread's guest code runs on, created on first dispatch.
    // While inGuestCall is set the stack is suspended part way through a guest
    // call and must be resumed, not re-entered from the saved pc.
    std::unique_ptr<EeFiber> fiber;
    bool inGuestCall = false;

    [[nodiscard]] R5900Context &activeContext()
    {
        return invocations.empty() ? context : invocations.back().context;
    }

    [[nodiscard]] const R5900Context &activeContext() const
    {
        return invocations.empty() ? context : invocations.back().context;
    }
};

struct EeSemaphore
{
    int id = 0;
    int count = 0;
    int maxCount = 0;
    int initCount = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    std::deque<int> waiters;
};

struct EeEventFlag
{
    int id = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    uint32_t initBits = 0;
    uint32_t bits = 0;
    std::deque<int> waiters;
};

struct EeAlarm
{
    int id = 0;
    uint16_t ticks = 0;
    uint32_t handler = 0;
    uint32_t argument = 0;
    uint32_t gp = 0;
    uint32_t sp = 0;
};

struct EeIrqHandler
{
    int id = 0;
    uint32_t cause = 0;
    uint32_t handler = 0;
    uint32_t argument = 0;
    uint32_t gp = 0;
    uint32_t sp = 0;
    bool enabled = true;
    int order = 0;
};

struct EeThreadSnapshot
{
    int id = 0;
    uint32_t pc = 0;
    uint32_t ra = 0;
    uint32_t sp = 0;
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    int initialPriority = 0;
    int currentPriority = 0;
    EeThreadStatus status = EeThreadStatus::Dormant;
    EeWaitReason waitReason = EeWaitReason::None;
    int waitId = 0;
    int suspendCount = 0;
    uint32_t wakeupCount = 0;
};

struct EeSemaphoreSnapshot
{
    int id = 0;
    int count = 0;
    int maxCount = 0;
    uint32_t waiters = 0;
};

struct EeEventFlagSnapshot
{
    int id = 0;
    uint32_t bits = 0;
    uint32_t initBits = 0;
    uint32_t attr = 0;
    uint32_t waiters = 0;
};

struct EeKernelSnapshot
{
    uint64_t sequence = 0;
    uint64_t eeCycle = 0;
    uint64_t sliceEndCycle = 0;
    uint64_t nextEventCycle = 0;
    int runningThreadId = 0;
    std::vector<EeThreadSnapshot> threads;
    std::vector<EeSemaphoreSnapshot> semaphores;
    std::vector<EeEventFlagSnapshot> eventFlags;
};

enum class EeEventType : uint8_t
{
    Stop,
    VBlankStart,
    VBlankEnd,
    Dmac,
    ExternalWake,
    Alarm,
};

struct EeEvent
{
    EeEventType type = EeEventType::ExternalWake;
    uint32_t id = 0;
    uint64_t value = 0;
};

struct EeThreadCreateParams
{
    uint32_t attr = 0;
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    int priority = 0;
    uint32_t option = 0;
};

class EeScheduler
{
public:
    static constexpr int kMainThreadId = 1;
    static constexpr int kFirstThreadId = 2;
    static constexpr int kLastThreadId = 255;
    static constexpr int kPriorityCount = 128;
    static constexpr uint64_t kEeClockHz = 294912000ull;
    static constexpr uint32_t kGeneratedCheckpointCycles = 32u;
    static constexpr uint32_t kGuestDispatchCycles = 8u;
    // What switching to another thread costs: the EE kernel saves one
    // thread's registers and loads the next's, hundreds of cycles. Charged
    // per switch, threads yielding to each other in a loop take a few
    // thousand turns per field, as on hardware; charged only the safe points
    // around the yield, DQ8's movie threads took ~117,000, and a host that
    // could not keep up ran the movie and its sound slow.
    static constexpr uint32_t kThreadSwitchCycles = 512u;
    static constexpr uint64_t kDefaultTimeSliceCycles = 65536ull;

    explicit EeScheduler(PS2Runtime &runtime);
    ~EeScheduler();

    EeScheduler(const EeScheduler &) = delete;
    EeScheduler &operator=(const EeScheduler &) = delete;

    void reset(uint8_t *rdram, const R5900Context &mainContext);
    void run();
    void requestStop();
    void postEvent(EeEvent event);
    [[nodiscard]] bool checkpointDue(uint32_t cycles = kGeneratedCheckpointCycles) noexcept;
    void accountCycles(uint32_t cycles) noexcept;
    [[nodiscard]] bool isExecutingGuest() const noexcept;

    // Kernel object API. All calls except postEvent/requestStop execute on the
    // EE executor and therefore need no host synchronization.
    void setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp);
    int createThread(const EeThreadCreateParams &params);
    int deleteThread(int id, uint32_t &ownedStack);
    int startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe);
    [[noreturn]] void exitCurrent(bool deleteThread);
    int terminateThread(int id, uint32_t &ownedStack, bool interruptSafe);
    int suspendThread(int id, bool interruptSafe);
    int resumeThread(int id, bool interruptSafe);
    void sleepCurrent();
    int wakeupThread(int id, bool interruptSafe);
    int cancelWakeup(int id);
    int changePriority(int id, int priority, bool interruptSafe, int &oldPriority);
    int rotateReadyQueue(int priority, bool interruptSafe);
    int releaseWait(int id, bool interruptSafe);
    void transferIfRequested(bool interruptSafe);

    int createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option);
    int deleteSemaphore(int id, bool interruptSafe);
    int signalSemaphore(int id, bool interruptSafe);
    int pollSemaphore(int id);
    void waitSemaphore(int id);

    int createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option);
    int deleteEventFlag(int id, bool interruptSafe);
    int setEventFlag(int id, uint32_t bits, bool interruptSafe);
    int clearEventFlag(int id, uint32_t mask);
    int pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits);
    void waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress);

    int setAlarm(uint16_t ticks, uint32_t handler, uint32_t argument, uint32_t gp, uint32_t sp);
    int cancelAlarm(int id);
    void queueInvocation(GuestInvocation invocation);
    [[noreturn]] void invokeCurrent(GuestInvocation invocation);
    [[noreturn]] void invokeCurrentSequence(std::vector<GuestInvocation> invocations);
    [[nodiscard]] bool hasInvocation(GuestInvocationKind kind, uint64_t tag) const;
    [[nodiscard]] uint32_t invocationStackTop();
    void releaseInvocationStacks(int threadId);

    int addIrqHandler(bool dmac,
                      uint32_t cause,
                      uint32_t handler,
                      bool append,
                      uint32_t argument,
                      uint32_t gp,
                      uint32_t sp);
    int removeIrqHandler(bool dmac, uint32_t cause, int id);
    int setIrqHandlerEnabled(bool dmac, int id, bool enabled);
    int setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled);
    void dispatchIrq(bool dmac, uint32_t cause);
    void setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress);
    [[nodiscard]] uint64_t currentVSyncTick() const noexcept;
    // EE cycles charged so far. Executor only.
    [[nodiscard]] uint64_t eeCycle() const noexcept { return m_eeCycle; }
    uint32_t setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp);

    [[noreturn]] void waitVSync(uint64_t afterTick, int fixedResult = -1, std::function<void(R5900Context &)> completion = {});
    void completeVSync(uint64_t tick);
    void completeExternalWait(uint32_t type, uint64_t token, int result);
    [[noreturn]] void waitExternal(EeWaitReason reason, uint32_t type, uint64_t token, std::function<void(R5900Context &)> completion = {});

    [[nodiscard]] GuestThread *thread(int id);
    [[nodiscard]] const GuestThread *thread(int id) const;
    [[nodiscard]] EeSemaphore *semaphore(int id);
    [[nodiscard]] const EeSemaphore *semaphore(int id) const;
    [[nodiscard]] EeEventFlag *eventFlag(int id);
    [[nodiscard]] const EeEventFlag *eventFlag(int id) const;
    [[nodiscard]] GuestThread *currentThread();
    [[nodiscard]] const GuestThread *currentThread() const;
    [[nodiscard]] int currentThreadId() const noexcept;
    [[nodiscard]] R5900Context *currentContext();
    [[nodiscard]] uint8_t *rdram() const noexcept;

    // Direct syscall tests use the same main-thread record without starting a
    // second executor. Production execution calls reset() before run().
    void bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram);

    [[nodiscard]] EeKernelSnapshot snapshot() const;
    // Cheap unless snapshot() has asked for a refresh since the last build.
    void publishSnapshot();
    // Builds unconditionally; for the idle path, where no later scheduler
    // operation is guaranteed to service a pending request.
    void publishSnapshotNow();

    // The host clock that VBlanks, alarms and timer waits are paced against.
    // Pausing stops it, so the guest sees no time pass and does not catch up
    // afterwards; a speed runs it faster or slower than wall time, and zero
    // or less leaves the guest unpaced (hostSpeed() then reads 0). Guest
    // cycles and event order do not change. Any thread.
    void setHostPaused(bool paused);
    void setHostSpeed(double speed);
    [[nodiscard]] bool hostPaused() const;
    [[nodiscard]] double hostSpeed() const;

    // The last VBlank on the wall clock: when it was due, however late the
    // guest got to it, and how long a field lasts there. The field is zero
    // while the guest is paused or unpaced. Any thread.
    struct VBlankTime
    {
        uint64_t tick = 0;
        std::chrono::steady_clock::time_point due{};
        std::chrono::steady_clock::duration field{};
    };
    [[nodiscard]] VBlankTime lastVBlank() const;

private:
    friend struct EeSchedulerPacingTestAccess;
    struct ScheduledEvent
    {
        uint64_t deadlineCycle = 0;
        std::chrono::steady_clock::time_point hostDeadline{};
        EeEvent event{};
        uint64_t sequence = 0;
    };

    void assertExecutor() const;
    [[nodiscard]] int allocateThreadId();
    GuestThread &acquireInvocationThread();
    void reserveGuestStackFromAsyncPool(uint32_t guestStackBase);
    void enqueueReady(GuestThread &thread, bool front = false);
    void removeReady(GuestThread &thread);
    // Runs one guest dispatch on `thread`'s fiber, creating it if needed, and
    // returns when the fiber suspends or the call completes.
    void enterGuest(GuestThread &thread);
    // The fiber's body: run the pending dispatch, hand control back, repeat.
    static void fiberEntry(void *user);
    void runPendingGuestCall();

    [[nodiscard]] GuestThread *selectReady();
    // Call after any change to m_readyQueues[priority].
    void refreshReadyMask(int priority) noexcept;
    // Highest-priority (lowest index) non-empty queue, or -1 when none.
    [[nodiscard]] int firstReadyPriority() const noexcept;
    void makeRunning(GuestThread &thread);
    void makeDormant(GuestThread &thread);
    void removeFromWaitObject(GuestThread &thread);
    [[noreturn]] void blockCurrent(EeWaitState wait);
    // Suspends the guest stack instead of unwinding it; see the definition for
    // when that is allowed.
    void blockCurrentResumable(EeWaitState wait);
    void makeReady(GuestThread &thread, int result, bool interruptSafe);
    void requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe);
    void applyPendingPreemption();
    void processPendingEvents();
    void processDueDeadlines();
    void processEvent(const EeEvent &event);
    void finishEventWaiters(EeEventFlag &flag, bool interruptSafe);
    [[nodiscard]] static bool eventCondition(uint32_t current, uint32_t requested, uint32_t mode);
    static int waitObjectId(const EeWaitState &wait);
    void writeGuestU32(uint32_t address, uint32_t value);
    void waitForEvent();
    void scheduleEvent(uint64_t deadlineCycle, std::chrono::steady_clock::time_point hostDeadline, EeEvent event);
    void updateNextDeadline();
    // Host-pacing time: wall time through the pause and speed above.
    [[nodiscard]] std::chrono::steady_clock::time_point pacingNow() const;
    // The same at `wall`; the caller holds m_pacingMutex.
    [[nodiscard]] std::chrono::steady_clock::time_point pacingNowLocked(std::chrono::steady_clock::time_point wall) const;
    // Restarts both bases at the current time; the caller holds m_pacingMutex.
    void rebasePacingLocked();
    void notifyPacingChanged();
    // Waits on m_eventCv until `predicate` holds or pacing time reaches
    // `deadline`, following pause and speed changes made meanwhile. Unpaced,
    // it does not wait: pacing time jumps to the deadline. Returns the
    // predicate's value, as ee_host_pacing::waitUntil does.
    template <typename Predicate>
    bool pacingWaitUntil(std::unique_lock<std::mutex> &lock, std::chrono::steady_clock::time_point deadline,
                         Predicate predicate);
    [[nodiscard]] bool hasReadyAtOrAbovePriority(int priority) const;
    void renewTimeSlice();
    void copyMainContextToRuntime();

    PS2Runtime &m_runtime;
    uint8_t *m_rdram = nullptr;
    std::array<std::deque<int>, kPriorityCount> m_readyQueues{};
    // One bit per priority, set while that queue is non-empty. selectReady()
    // used to scan all 128 deques on every dispatch, which was ~7% of EE thread
    // time; with this it is a count-trailing-zeros. Kept in sync by
    // refreshReadyMask(), which every mutation of m_readyQueues calls.
    std::array<uint64_t, (kPriorityCount + 63) / 64> m_readyMask{};
    std::unordered_map<int, GuestThread> m_threads;
    // EE thread IDs are bounded; map nodes remain stable across rehashes.
    std::array<GuestThread *, kLastThreadId + 1> m_threadIndex{};
    // A thread that deleted itself. Its record owns the fiber the deletion
    // ran on, so it is kept until enterGuest() is back on the executor's own
    // stack; its ID is free for reuse meanwhile.
    std::unordered_map<int, GuestThread>::node_type m_exitedThread;
    std::unordered_map<int, EeSemaphore> m_semaphores;
    std::unordered_map<int, EeEventFlag> m_eventFlags;
    std::unordered_map<int, EeAlarm> m_alarms;
    std::unordered_map<int, EeIrqHandler> m_intcHandlers;
    std::unordered_map<int, EeIrqHandler> m_dmacHandlers;
    int m_nextThreadId = kFirstThreadId;
    int m_nextInvocationThreadId = -1;
    int m_nextSemaphoreId = 1;
    int m_nextEventFlagId = 1;
    int m_nextAlarmId = 1;
    int m_nextIntcHandlerId = 1;
    int m_nextDmacHandlerId = 1;
    int m_intcHeadOrder = 0;
    int m_intcTailOrder = 1000;
    int m_dmacHeadOrder = 0;
    int m_dmacTailOrder = 1000;
    uint32_t m_enabledIntcMask = 0xFFFFFFFFu;
    uint32_t m_enabledDmacMask = 0xFFFFFFFFu;
    uint32_t m_pendingIntcMask = 0u;
    uint32_t m_pendingDmacMask = 0u;
    int m_currentThreadId = 0;
    // The guest thread the executor last switched to; see kThreadSwitchCycles.
    // Cleared with its record, as a new thread can be given the same ID.
    int m_lastRunThreadId = 0;
    void forgetLastRun(int id) noexcept
    {
        if (m_lastRunThreadId == id)
            m_lastRunThreadId = 0;
    }
    bool m_rescheduleRequested = false;
    bool m_timeSliceExpired = false;
    bool m_insideInterrupt = false;
    uint32_t m_pendingEeTimerInterrupts = 0;
    uint64_t m_eeCycle = 0;
    uint64_t m_sliceEndCycle = kDefaultTimeSliceCycles;
    std::thread::id m_executorThread{};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_guestExecuting{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_checkpointPending{false};
    uint32_t m_debugPublishCountdown = 0u;
    // The thread whose C++ stack the executor is standing in, or 0 outside a
    // guest dispatch. A yield back onto this thread can skip the unwind.
    int m_dispatchedThreadId = 0;

    // Guest code runs on a per-thread fiber so a yield can suspend the stack
    // instead of unwinding it. Null while the executor is on its own stack.
    EeFiber *m_activeFiber = nullptr;
    // Handed to the fiber for the dispatch it is about to run.
    PS2Runtime::RecompiledFunction m_pendingFunction = nullptr;
    R5900Context *m_pendingContext = nullptr;
    bool m_pendingInsideInterrupt = false;
    // A non-transfer exception escaping guest code, rethrown by the executor
    // once it is back on its own stack.
    std::exception_ptr m_fiberException;

    mutable std::mutex m_eventMutex;
    std::condition_variable m_eventCv;
    std::deque<EeEvent> m_events;
    // Nonzero while m_events has anything in it. The post-dispatch pump's
    // tail used to take m_eventMutex to ask m_events.empty(); at the movie
    // thread's ~4M pumps a second that mutex pair was measurable, and the
    // count answers the same question without it. postEvent increments under
    // m_eventMutex, the pump zeroes it under the same mutex when it drains.
    std::atomic<uint32_t> m_pendingEventCount{0};
    std::vector<ScheduledEvent> m_deadlines;
    std::deque<GuestInvocation> m_pendingInvocations;
    uint64_t m_eventSequence = 0;
    uint64_t m_invocationSequence = 0;
    uint64_t m_vsyncTick = 0;
    uint32_t m_vsyncFlagAddress = 0;
    uint32_t m_vsyncTickAddress = 0;
    uint32_t m_gsVSyncCallback = 0;
    uint32_t m_gsVSyncCallbackGp = 0;
    uint32_t m_gsVSyncCallbackSp = 0;
    std::unordered_map<uint64_t, uint32_t> m_invocationStackTops;
    // Freed by releaseInvocationStacks() when a thread record goes away; the
    // underlying pool only bumps down and cannot hand memory back itself.
    std::vector<uint32_t> m_freeInvocationStacks;
    std::atomic<uint64_t> m_nextDeadlineCycle{0};

    mutable std::mutex m_snapshotMutex;
    EeKernelSnapshot m_snapshot;
    uint64_t m_snapshotSequence = 0;
    // Set by snapshot(), cleared by publishSnapshot(). The snapshot is debug
    // state, so it is only worth building when someone has asked for it.
    mutable std::atomic<bool> m_snapshotWanted{false};

    // Pacing time is pacingBase + (wall - wallBase) * speed while running, and
    // stays at pacingBase while paused. Both bases start at the clock's epoch,
    // so until a change pacing time is wall time exactly. A speed of 0 is
    // unpaced: wall rate, plus a jump to each deadline instead of a wait.
    mutable std::mutex m_pacingMutex;
    std::chrono::steady_clock::time_point m_pacingWallBase{};
    std::chrono::steady_clock::time_point m_pacingBase{};
    double m_pacingSpeed = 1.0;
    bool m_pacingPaused = false;
    // The last VBlank, and when it was due in pacing time.
    uint64_t m_vblankTick = 0;
    std::chrono::steady_clock::time_point m_vblankDue{};
    // Bumped under m_eventMutex on every change, so a waiting executor wakes
    // and measures its deadline against the new clock.
    std::atomic<uint64_t> m_pacingGeneration{0};
};

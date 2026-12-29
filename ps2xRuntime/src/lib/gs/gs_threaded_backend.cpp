#include "runtime/gs/gs_threaded_backend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cfenv>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

#include "ThreadNaming.h"

struct GSThreadedBackend::Impl
{
    struct PresentationResult
    {
        std::mutex mutex;
        std::condition_variable ready;
        bool completed = false;
        GSPresentationTicket frame;
        std::exception_ptr error;
        void complete(GSPresentationTicket ticket)
        {
            std::lock_guard lock(mutex);
            frame = std::move(ticket);
            completed = true;
            ready.notify_all();
        }
        void fail(std::exception_ptr failure)
        {
            std::lock_guard lock(mutex);
            if (completed) return;
            error = failure;
            completed = true;
            ready.notify_all();
        }
    };
    struct PresentationTicket final : GSPreparedPresentation
    {
        std::shared_ptr<const int> owner;
        std::shared_ptr<PresentationResult> result;
        PresentationTicket(std::shared_ptr<const int> owner, std::shared_ptr<PresentationResult> result)
            : owner(std::move(owner)), result(std::move(result)) {}
        bool ready() const override
        {
            std::lock_guard lock(result->mutex);
            return result->completed && (!result->frame || result->frame->ready());
        }
    };

    // Primitives and uploads name their data by its place in the block.
    struct Run
    {
        size_t state, vertex;
        uint32_t primitives, verticesPerPrimitive;
    };
    struct Upload
    {
        size_t first, size;
    };
    struct Prepare
    {
        GSPresentationRequest request;
        std::shared_ptr<PresentationResult> result;
    };
    struct Start
    {
        std::shared_ptr<PresentationResult> result;
    };
    struct Flush {};
    struct TextureFlush {};
    using Pixel = std::array<uint32_t, 6>;
    using Operation =
        std::variant<Run, GSTransferCommand, Upload, Flush, TextureFlush, GSSyncReason, Pixel, Prepare, Start>;
    struct Command
    {
        Operation operation;
        // XGKICK submits while the VU has selected rounding toward zero.
        int rounding;
    };

    // Commands in order, with the data they name. DQ8 draws over a million
    // primitives a second, so blocks go back for the producer to fill again.
    struct Block
    {
        std::vector<Command> commands;
        std::vector<GSDrawState> states;
        std::vector<GSVertex> vertices;
        std::vector<uint8_t> bytes;

        size_t size() const
        {
            return commands.size() * sizeof(Command) + states.size() * sizeof(GSDrawState) +
                   vertices.size() * sizeof(GSVertex) + bytes.size();
        }
        void clear()
        {
            commands.clear();
            states.clear();
            vertices.clear();
            bytes.clear();
            if (bytes.capacity() > 4u * kBlockBytes)
                bytes.shrink_to_fit();
        }
    };

    explicit Impl(std::unique_ptr<GSRasterBackend> target, size_t queueBytes)
        : backend(std::move(target)), capacity(std::max(queueBytes, sizeof(Command)))
    {
        if (!backend)
            throw std::invalid_argument("GS worker requires a backend");
        worker = std::thread([this] { run(); });
    }

    ~Impl()
    {
        backend->CancelPreparedPresentations();
        {
            // Whatever is still staged runs before the worker stops.
            std::lock_guard submitLock(submission);
            try
            {
                publishStaged(false);
            }
            catch (...)
            {
            }
        }
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        work.notify_one();
        worker.join();
    }

    // `describe` adds a command's data to the block and returns the command.
    template <class F>
    void enqueue(F &&describe, bool flush = false)
    {
        // A presenter may also submit. Holding this lock across a drain keeps
        // newer commands behind the synchronous operation, not merely its fence.
        std::lock_guard submitLock(submission);
        // A failed worker takes nothing more: report it now, as an unbatched
        // submit would, instead of at the next flush.
        if (failed.load(std::memory_order_acquire))
        {
            std::lock_guard lock(mutex);
            rethrow();
        }
        Operation operation = describe(staged);
        staged.commands.push_back({std::move(operation), std::fegetround()});
        // Handed over by the block: per-command locking and wakeups cost more
        // than the copies. An idle worker gets the first one at once.
        if (flush || staged.size() >= std::min(kBlockBytes, capacity) || idle.load(std::memory_order_acquire))
            publishStaged(flush);
    }

    // Caller holds `submission` and `mutex`.
    void moveStaged()
    {
        outstandingBytes += staged.size();
        pending.push_back(std::move(staged));
        staged = {};
        if (!spare.empty())
        {
            staged = std::move(spare.back());
            spare.pop_back();
        }
        idle.store(false, std::memory_order_release);
    }

    // Caller holds `submission`.
    void publishStaged(bool flush)
    {
        const size_t bytes = staged.size();
        if (bytes == 0u && !flush)
            return;
        std::unique_lock lock(mutex);
        const auto fits = [&] {
            return outstandingBytes == 0u || bytes <= capacity - std::min(capacity, outstandingBytes);
        };
        if (!fits())
        {
            urgent = true;
            work.notify_one();
            progress.wait(lock, [&] { return error || fits(); });
        }
        rethrow();
        if (bytes != 0u)
            moveStaged();
        urgent = urgent || flush;
        work.notify_one();
    }

    template <class F>
    auto observe(F &&fn)
    {
        std::lock_guard submitLock(submission);
        publishStaged(true);
        {
            std::unique_lock lock(mutex);
            urgent = true;
            work.notify_one();
            progress.wait(lock, [&] { return outstandingBytes == 0u || error; });
            rethrow();
        }
        return fn(*backend);
    }

    void rethrow() const
    {
        if (error)
            std::rethrow_exception(error);
    }

    void execute(const Block &block, const Run &run)
    {
        backend->SubmitRun({&block.states[run.state], block.vertices.data() + run.vertex, run.primitives,
                            run.verticesPerPrimitive});
    }
    void execute(const Block &, const GSTransferCommand &command) { backend->BeginTransfer(command); }
    void execute(const Block &block, const Upload &upload)
    {
        backend->UploadImage(block.bytes.data() + upload.first, static_cast<uint32_t>(upload.size));
    }
    void execute(const Block &, Flush) { backend->Flush(); }
    void execute(const Block &, TextureFlush) { backend->TextureFlush(); }
    void execute(const Block &, GSSyncReason reason) { backend->Sync(reason); }
    void execute(const Block &, const Pixel &p) { backend->WriteVram(p[0], p[1], p[2], p[3], p[4], p[5]); }
    void execute(const Block &, const Prepare &prepare)
    {
        backend->Flush();
        backend->Sync(GSSyncReason::Presentation);
        auto frame = backend->PreparePresentation(prepare.request);
        if (!frame)
            throw std::runtime_error("GS presentation preparation returned no ticket");
        prepare.result->complete(std::move(frame));
    }
    void execute(const Block &, const Start &start) { start.result->complete(backend->StartHostWork()); }

    void execute(const Block &block)
    {
        for (const Command &command : block.commands)
        {
            if (rounding != command.rounding)
            {
                std::fesetround(command.rounding);
                rounding = command.rounding;
            }
            std::visit([&](const auto &operation) { execute(block, operation); }, command.operation);
        }
    }

    void failPresentations(const std::vector<Block> &blocks) const
    {
        for (const Block &block : blocks)
            for (const Command &command : block.commands)
            {
                if (const auto *prepare = std::get_if<Prepare>(&command.operation))
                    prepare->result->fail(error);
                else if (const auto *start = std::get_if<Start>(&command.operation))
                    start->result->fail(error);
            }
    }

    void run()
    {
        rounding = std::fegetround();
        ThreadNaming::SetCurrentThreadName("GSWorker");
        std::vector<Block> blocks;
        for (;;)
        {
            {
                std::unique_lock lock(mutex);
                while (!stopping && pending.empty())
                {
                    idle.store(true, std::memory_order_release);
                    if (work.wait_for(lock, std::chrono::milliseconds(2),
                                      [&] { return stopping || !pending.empty(); }))
                        break;
                    // A producer that saw this thread busy may have staged
                    // commands just before it went idle. Only try the lock: a
                    // drain holds it while it waits for this thread.
                    lock.unlock();
                    if (submission.try_lock())
                    {
                        lock.lock();
                        if (staged.size() != 0u)
                            moveStaged();
                        lock.unlock();
                        submission.unlock();
                    }
                    lock.lock();
                }
                idle.store(false, std::memory_order_release);
                if (pending.empty() && stopping)
                    return;
                // Batch small primitives without stranding a short final packet.
                work.wait_for(lock, std::chrono::milliseconds(1),
                              [&] { return stopping || urgent || outstandingBytes >= kBlockBytes; });
                blocks.swap(pending);
                urgent = false;
            }
            for (Block &block : blocks)
            {
                try
                {
                    execute(block);
                }
                catch (...)
                {
                    std::lock_guard lock(mutex);
                    error = std::current_exception();
                    failed.store(true, std::memory_order_release);
                    failPresentations(blocks);
                    failPresentations(pending);
                    pending.clear();
                    outstandingBytes = 0u;
                    progress.notify_all();
                    return;
                }
                // Returning its space block by block keeps the producer going
                // while most of a frame is still queued.
                const size_t bytes = block.size();
                block.clear();
                {
                    std::lock_guard lock(mutex);
                    outstandingBytes -= bytes;
                    if (spare.size() < kSpareBlocks)
                        spare.push_back(std::move(block));
                }
                progress.notify_all();
            }
            blocks.clear();
        }
    }

    static constexpr size_t kBlockBytes = 64u * 1024u;
    static constexpr size_t kSpareBlocks = 64u;

    std::unique_ptr<GSRasterBackend> backend;
    const std::shared_ptr<const int> identity = std::make_shared<const int>(0);
    const size_t capacity;
    std::mutex submission, mutex;
    std::condition_variable work, progress;
    std::vector<Block> pending, spare;
    Block staged;  // guarded by `submission`
    std::atomic<bool> idle{false}; // the worker is waiting for commands
    std::atomic<bool> failed{false}; // set with `error`, read without `mutex`
    size_t outstandingBytes = 0u;
    bool urgent = false, stopping = false;
    std::exception_ptr error;
    int rounding = FE_TONEAREST;
    std::thread worker;
};

GSThreadedBackend::GSThreadedBackend(std::unique_ptr<GSRasterBackend> backend, size_t queueBytes)
    : m_impl(std::make_unique<Impl>(std::move(backend), queueBytes)) {}
GSThreadedBackend::~GSThreadedBackend() = default;

void GSThreadedBackend::Initialize(uint8_t *vram, uint32_t size)
{
    m_impl->observe([&](auto &b) { b.Initialize(vram, size); });
}
void GSThreadedBackend::Reset() { m_impl->observe([](auto &b) { b.Reset(); }); }
void GSThreadedBackend::Submit(const GSPrimitiveBatch &batch)
{
    SubmitRun({&batch.state, batch.vertices.data(), 1u, batch.vertexCount});
}
void GSThreadedBackend::SubmitRun(const GSPrimitiveRun &run)
{
    m_impl->enqueue([&](Impl::Block &block) {
        const Impl::Run command{block.states.size(), block.vertices.size(), run.primitives, run.verticesPerPrimitive};
        block.states.push_back(*run.state);
        block.vertices.insert(block.vertices.end(), run.vertices,
                              run.vertices + size_t(run.primitives) * run.verticesPerPrimitive);
        return command;
    });
}
void GSThreadedBackend::BeginTransfer(const GSTransferCommand &command)
{
    m_impl->enqueue([&](auto &) { return command; });
}
void GSThreadedBackend::UploadImage(const uint8_t *data, uint32_t size)
{
    if (size != 0u && !data)
        throw std::invalid_argument("GS upload data is null");
    m_impl->enqueue([&](Impl::Block &block) {
        const Impl::Upload command{block.bytes.size(), size};
        block.bytes.insert(block.bytes.end(), data, data + size);
        return command;
    });
}
void GSThreadedBackend::Flush()
{
    m_impl->enqueue([](auto &) { return Impl::Flush{}; }, true);
}
void GSThreadedBackend::TextureFlush()
{
    m_impl->enqueue([](auto &) { return Impl::TextureFlush{}; });
}
void GSThreadedBackend::Sync(GSSyncReason reason)
{
    // FINISH only orders what the guest can see, and every read of GS memory
    // drains the queue for itself. The others are the caller asking to wait.
    if (reason == GSSyncReason::Finish)
        m_impl->enqueue([&](auto &) { return reason; }, true);
    else
        m_impl->observe([&](auto &b) { b.Sync(reason); });
}
PresentationFrame GSThreadedBackend::Present(const GSPresentationRequest &request)
{
    if (SupportsPreparedPresentation())
        return DisplayPreparedPresentation(PreparePresentation(request));
    return m_impl->observe([&](auto &b) { return b.Present(request); });
}
GSPresentationTicket GSThreadedBackend::StartHostWork()
{
    auto result = std::make_shared<Impl::PresentationResult>();
    auto ticket = std::make_shared<Impl::PresentationTicket>(m_impl->identity, result);
    m_impl->enqueue([&](auto &) { return Impl::Start{std::move(result)}; }, true);
    return ticket;
}
bool GSThreadedBackend::SupportsPreparedPresentation() const
{
    return m_impl->backend->SupportsPreparedPresentation();
}
GSPresentationTicket GSThreadedBackend::PreparePresentation(const GSPresentationRequest &request)
{
    if (!SupportsPreparedPresentation()) return {};
    auto result = std::make_shared<Impl::PresentationResult>();
    auto ticket = std::make_shared<Impl::PresentationTicket>(m_impl->identity, result);
    ticket->sourceVsyncTick = request.vsyncTick;
    m_impl->enqueue([&](auto &) { return Impl::Prepare{request, std::move(result)}; }, true);
    return ticket;
}
PresentationFrame GSThreadedBackend::DisplayPreparedPresentation(const GSPresentationTicket &ticket)
{
    const auto *prepared = dynamic_cast<const Impl::PresentationTicket *>(ticket.get());
    if (!prepared || prepared->owner != m_impl->identity)
        throw std::invalid_argument("GS presentation ticket belongs to another backend");
    GSPresentationTicket frame;
    {
        std::unique_lock lock(prepared->result->mutex);
        prepared->result->ready.wait(lock, [&] { return prepared->result->completed; });
        if (prepared->result->error) std::rethrow_exception(prepared->result->error);
        frame = prepared->result->frame;
    }
    return m_impl->backend->DisplayPreparedPresentation(frame);
}
void GSThreadedBackend::CancelPreparedPresentations() noexcept
{
    m_impl->backend->CancelPreparedPresentations();
}
bool GSThreadedBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    return m_impl->observe([&](auto &b) { return b.ClearFramebuffer(context, rgba); });
}
uint32_t GSThreadedBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t size)
{
    return m_impl->observe([&](auto &b) { return b.ConsumeLocalToHostBytes(dst, size); });
}
uint32_t GSThreadedBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    return m_impl->observe([&](auto &b) { return b.ReadVram(psm, base, bw, x, y); });
}
void GSThreadedBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_impl->enqueue([&](auto &) { return Impl::Pixel{psm, base, bw, x, y, value}; });
}
void GSThreadedBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_impl->observe([&](auto &b) { b.SnapshotVram(out); });
}
GSTransferSnapshot GSThreadedBackend::GetTransferSnapshot() const
{
    return m_impl->observe([](auto &b) { return b.GetTransferSnapshot(); });
}

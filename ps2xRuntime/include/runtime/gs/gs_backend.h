#pragma once

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct GSPreparedPresentation
{
    virtual ~GSPreparedPresentation() = default;
    // Whether displaying it would not have to wait. Any thread.
    virtual bool ready() const { return true; }
    uint64_t sourceVsyncTick = 0u;
};
using GSPresentationTicket = std::shared_ptr<const GSPreparedPresentation>;

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    // How the frontend hands primitives over. Backends override it to do per
    // run what does not depend on the primitive.
    virtual void SubmitRun(const GSPrimitiveRun &run)
    {
        GSPrimitiveBatch batch;
        batch.state = *run.state;
        batch.vertexCount = static_cast<uint8_t>(run.verticesPerPrimitive);
        for (uint32_t i = 0; i < run.primitives; ++i)
        {
            std::copy_n(run.vertices + size_t(i) * run.verticesPerPrimitive, run.verticesPerPrimitive,
                        batch.vertices.begin());
            Submit(batch);
        }
    }

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;
    // Has the host start on all it was given. The ticket, if there is one, is
    // ready once it is done with that. It displays nothing.
    virtual GSPresentationTicket StartHostWork()
    {
        Flush();
        Sync(GSSyncReason::Finish);
        return {};
    }

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

    // Display has one consumer on the window thread; concurrent repeats are
    // unsupported. The owner outlives calls, but tickets may outlive the owner.
    virtual bool SupportsPreparedPresentation() const { return false; }
    // Only queued preparation may run under the frontend's state lock.
    virtual bool QueuesPreparedPresentation() const { return false; }
    virtual GSPresentationTicket PreparePresentation(const GSPresentationRequest &) { return {}; }
    virtual PresentationFrame DisplayPreparedPresentation(const GSPresentationTicket &) { return {}; }
    // Shutdown must wake a producer blocked waiting for a free snapshot slot.
    virtual void CancelPreparedPresentations() noexcept {}
};

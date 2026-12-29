#include "runtime/ps2_graphics_replica.h"

#include <new>

#include "ps2_runtime.h"

namespace
{
    // What one MSCAL or MSCNT may run for, as in the runtime's own pipeline.
    constexpr uint32_t kMaxCycles = 65536u;
}

GraphicsReplica::GraphicsReplica(std::unique_ptr<GSRasterBackend> backend)
    : m_vram(PS2_GS_VRAM_SIZE)
{
    if (!m_memory.initializeGraphics())
        throw std::bad_alloc();
    m_gs.init(m_vram.data(), static_cast<uint32_t>(m_vram.size()), &m_memory.gs());
    m_gs.setRasterBackend(std::move(backend));
    m_arbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                 { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_arbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
        if (m_drawing)
            m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                          m_gs, &m_memory, startPC, top, itop, kMaxCycles); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
        if (m_drawing)
            m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                         m_gs, &m_memory, top, itop, kMaxCycles); });
    m_vu1.reset();
}

GraphicsReplica::State GraphicsReplica::stateOf(PS2Runtime &runtime)
{
    return {runtime.memory().saveVif1(), runtime.vu1().state(), runtime.gs().saveState()};
}

void GraphicsReplica::loadState(const State &state)
{
    m_memory.loadVif1(state.vif1);
    m_vu1.reset();
    m_vu1.state() = state.vu1;
    m_gs.loadState(state.gs);
}

void GraphicsReplica::setDrawing(bool drawing)
{
    m_drawing = drawing;
    m_gs.setDrawing(drawing);
}

void GraphicsReplica::vif1(const uint8_t *data, uint32_t sizeBytes)
{
    m_memory.processVIF1Data(data, sizeBytes);
}

void GraphicsReplica::path3(const uint8_t *data, uint32_t sizeBytes)
{
    m_memory.submitGifPacket(GifPathId::Path3, data, sizeBytes);
}

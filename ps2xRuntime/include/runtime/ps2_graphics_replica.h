#ifndef PS2_GRAPHICS_REPLICA_H
#define PS2_GRAPHICS_REPLICA_H

#include <cstdint>
#include <memory>
#include <vector>

#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

class PS2Runtime;

// A second VIF1, VU1, GIF and GS, fed by its owner instead of the guest. It
// shares no state with the runtime's own, so nothing it does is visible to
// the guest: a place to run a display list once more, changed.
class GraphicsReplica
{
public:
    explicit GraphicsReplica(std::unique_ptr<GSRasterBackend> backend);

    // All that one packet can leave for the next.
    struct State
    {
        PS2Memory::Vif1State vif1;
        VU1State vu1{};
        GS::State gs;
    };
    // The guest's own, on its thread and between two packets. Waits for the
    // GS backend.
    static State stateOf(PS2Runtime &runtime);
    void loadState(const State &state);

    // Off, no program runs and no primitive is drawn. Memory, registers and
    // textures still change, so that later packets find what they need.
    void setDrawing(bool drawing);

    void vif1(const uint8_t *data, uint32_t sizeBytes);
    void path3(const uint8_t *data, uint32_t sizeBytes);
    GS &gs() { return m_gs; }
    // What its GS shows: the owner copies these from the guest's.
    GSRegisters &displayRegisters() { return m_memory.gs(); }

private:
    std::vector<uint8_t> m_vram;
    PS2Memory m_memory;
    GifArbiter m_arbiter;
    VU1Interpreter m_vu1;
    GS m_gs;
    bool m_drawing = true;
};

#endif // PS2_GRAPHICS_REPLICA_H

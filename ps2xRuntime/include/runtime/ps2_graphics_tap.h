#ifndef PS2_GRAPHICS_TAP_H
#define PS2_GRAPHICS_TAP_H

#include <cstdint>
#include <memory>
#include <vector>

// A gathered DMA chain: the bytes the peripheral reads, and which part of
// guest memory each piece of them came from.
struct DmaChain
{
    struct Piece
    {
        uint32_t offset; // into `data`; it ends where the next piece begins
        uint32_t source; // guest address
    };
    std::vector<uint8_t> data;
    std::vector<Piece> pieces; // only gathered for a GraphicsTap
};

// Sees what the guest sends to its graphics hardware, in order and before the
// runtime acts on it. Every call is on the guest thread.
class GraphicsTap
{
public:
    virtual ~GraphicsTap() = default;

    // Nobody changes the chain any more, so it may be kept.
    virtual void vif1Chain(const std::shared_ptr<const DmaChain> &chain) = 0;
    // The runtime has run it.
    virtual void vif1ChainDone() = 0;
    virtual void path3Packet(const uint8_t *data, uint32_t sizeBytes) = 0;
    // Written by a library call rather than a packet.
    virtual void gsRegister(uint8_t address, uint64_t value) = 0;
    virtual void imageUpload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir,
                             const uint8_t *data, uint32_t sizeBytes) = 0;
};

#endif // PS2_GRAPHICS_TAP_H

// File: ps2xRuntime/src/lib/recomp_feedback_trace.cpp
// 说明：真实游戏只读 Trace 采集实现（默认关、CRC32 二进制导出、硬开销熔断）。
#include "runtime/recomp_feedback_trace.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace
{
std::string GetEnvStr(const char *name)
{
    if (name == nullptr) return {};
#ifdef _MSC_VER
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) return {};
    std::string out(buf);
    std::free(buf);
    return out;
#else
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

bool ParseBool(const char *name, bool defVal)
{
    const std::string s = GetEnvStr(name);
    if (s.empty()) return defVal;
    return (s == "1" || s == "true" || s == "TRUE" || s == "on" || s == "ON");
}

uint64_t ParseU64(const char *name, uint64_t defVal, uint64_t minVal, uint64_t maxVal)
{
    const std::string s = GetEnvStr(name);
    if (s.empty()) return defVal;
    char *end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return defVal;
    if (v < minVal) return minVal;
    if (v > maxVal) return maxVal;
    return static_cast<uint64_t>(v);
}

struct TraceFileHeader
{
    char magic[8];
    uint32_t version;
    uint32_t stopReason;
    uint64_t codeImageHash64;
    uint64_t totalOverheadUs;
    uint32_t frameCount;
    uint32_t blockCount;
    uint32_t payloadCrc32;
    uint32_t reserved;
};
static constexpr char kTraceMagic[8] = {'P', 'S', '2', 'T', 'R', 'C', '0', '1'};
static constexpr uint32_t kTraceVersion = 1u;
} // namespace

namespace ps2x::feedback
{

const FeedbackTraceConfig &LoadFeedbackTraceConfigFromEnv()
{
    static const FeedbackTraceConfig kCfg = []() {
        FeedbackTraceConfig c{};
        c.enable = ParseBool("PS2X_FEEDBACK_TRACE_ENABLE", false);
        c.sampleFrameStride = static_cast<uint32_t>(ParseU64("PS2X_FEEDBACK_TRACE_STRIDE", 1ull, 1ull, 60ull));
        c.maxFrames = static_cast<uint32_t>(ParseU64("PS2X_FEEDBACK_TRACE_MAX_FRAMES", 72000ull, 600ull, 360000ull));
        c.maxFrameOverheadUs = static_cast<uint32_t>(ParseU64("PS2X_FEEDBACK_TRACE_MAX_FRAME_US", 50ull, 10ull, 500ull));
        c.maxTotalCpuUs = ParseU64("PS2X_FEEDBACK_TRACE_MAX_CPU_US", 500000ull, 10000ull, 5000000ull);
        c.maxMemoryBytes = static_cast<size_t>(
            ParseU64("PS2X_FEEDBACK_TRACE_MAX_MEM_BYTES", 4ull * 1024ull * 1024ull, 512ull * 1024ull, 16ull * 1024ull * 1024ull));
        c.outputBinPath = GetEnvStr("PS2X_FEEDBACK_TRACE_OUT");
        c.outputTsvSummaryPath = GetEnvStr("PS2X_FEEDBACK_TRACE_TSV_OUT");
        return c;
    }();
    return kCfg;
}

ReadOnlyTraceCollector::~ReadOnlyTraceCollector()
{
    ShutdownAndFlush();
}

void ReadOnlyTraceCollector::Initialize(const FeedbackTraceConfig &cfg, uint64_t codeImageHash64)
{
    active_.store(false, std::memory_order_release);
    cfg_ = cfg;
    codeImageHash64_ = codeImageHash64;
    currentFrame_ = 0u;
    consecutiveOverruns_ = 0u;
    totalOverheadUs_ = 0ull;
    frames_.clear();
    blockTable_.fill(TraceBlockRecord{});

    if (!cfg_.enable)
    {
        stopReason_.store(TraceStopReason::DisabledByConfig, std::memory_order_release);
        return;
    }

    // 根据内存硬上限反算帧缓冲区最大容量，初始化时一次性 reserve，杜绝热路径堆扩容抖动
    const size_t blockTableBytes = sizeof(blockTable_);
    if (cfg_.maxMemoryBytes <= blockTableBytes + sizeof(TraceFrameRecord))
    {
        stopReason_.store(TraceStopReason::MemoryBudgetExceeded, std::memory_order_release);
        return;
    }
    const size_t availForFrames = cfg_.maxMemoryBytes - blockTableBytes;
    maxFrameCapacity_ = std::min<size_t>(cfg_.maxFrames, availForFrames / sizeof(TraceFrameRecord));
    frames_.reserve(maxFrameCapacity_);

    stopReason_.store(TraceStopReason::ActiveOrNormalShutdown, std::memory_order_release);
    active_.store(true, std::memory_order_release);
}

void ReadOnlyTraceCollector::ShutdownAndFlush()
{
    const bool hadData = !frames_.empty();
    active_.store(false, std::memory_order_release);
    if (!cfg_.enable || !hadData) return;

    if (!cfg_.outputBinPath.empty())
    {
        (void)writeBinaryTrace(cfg_.outputBinPath);
    }
    if (!cfg_.outputTsvSummaryPath.empty())
    {
        (void)writeTsvSummary(cfg_.outputTsvSummaryPath);
    }
    frames_.clear();
    frames_.shrink_to_fit();
}

size_t ReadOnlyTraceCollector::EstimatedMemoryBytes() const noexcept
{
    return sizeof(blockTable_) + frames_.capacity() * sizeof(TraceFrameRecord);
}

void ReadOnlyTraceCollector::tripCircuitBreaker(TraceStopReason reason) noexcept
{
    stopReason_.store(reason, std::memory_order_release);
    active_.store(false, std::memory_order_release);
}

size_t ReadOnlyTraceCollector::hashSlot(BlockDomain domain, uint32_t pcOrKey) const noexcept
{
    uint64_t h = (static_cast<uint64_t>(domain) << 48) ^ static_cast<uint64_t>(pcOrKey);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return static_cast<size_t>(h) & (kBlockTableCapacity - 1u);
}

TraceBlockRecord *ReadOnlyTraceCollector::findOrInsertBlock(BlockDomain domain, uint32_t pcOrKey) noexcept
{
    const size_t start = hashSlot(domain, pcOrKey);
    const uint8_t domU8 = static_cast<uint8_t>(domain);
    for (size_t probe = 0; probe < 8u; ++probe) // 上限 8 次探测，严格限制单次命中耗时
    {
        TraceBlockRecord &e = blockTable_[(start + probe) & (kBlockTableCapacity - 1u)];
        if (!e.occupied)
        {
            e.pcOrKey = pcOrKey;
            e.domain = domU8;
            e.occupied = 1u;
            return &e;
        }
        if (e.domain == domU8 && e.pcOrKey == pcOrKey)
        {
            return &e;
        }
    }
    // 满链静默丢弃冷尾块，绝不分配堆内存或阻塞游戏线程
    return nullptr;
}

void ReadOnlyTraceCollector::OnBlockHit(BlockDomain domain,
                                        uint32_t pcOrKey,
                                        uint64_t cycles,
                                        bool hitPromoted) noexcept
{
    if (!IsActive()) return;
    if (TraceBlockRecord *e = findOrInsertBlock(domain, pcOrKey))
    {
        ++e->hitCount;
        e->totalCycles += cycles;
        e->lastHitFrame = currentFrame_;
        if (hitPromoted) ++e->promotedHits;
    }
}

void ReadOnlyTraceCollector::OnBlockFallback(BlockDomain domain, uint32_t pcOrKey) noexcept
{
    if (!IsActive()) return;
    if (TraceBlockRecord *e = findOrInsertBlock(domain, pcOrKey))
    {
        ++e->fallbackCount;
    }
}

void ReadOnlyTraceCollector::OnFramePresent(const FrameTelemetrySample &sample,
                                            const RecompFeedbackEngine *engineReadOnly) noexcept
{
    if (!IsActive()) return;

    const auto t0 = std::chrono::steady_clock::now();
    currentFrame_ = static_cast<uint32_t>(sample.frameIndex);

    if (frames_.size() >= maxFrameCapacity_)
    {
        tripCircuitBreaker(TraceStopReason::MaxFramesReached);
        return;
    }

    if ((sample.frameIndex % cfg_.sampleFrameStride) == 0ull)
    {
        TraceFrameRecord rec{};
        rec.frameIndex = sample.frameIndex;
        rec.frameTimeMs = sample.frameTimeMs;
        rec.gsPrims = sample.gsPrims;
        rec.gsDraws = sample.gsDraws;
        rec.gsUploadBytes = sample.gsUploadBytes;
        rec.eeDispatches = sample.eeDispatches;
        rec.vu1Kicks = sample.vu1Kicks;
        rec.vu1Stalls = sample.vu1Stalls;
        rec.fallbackCount = sample.fallbackCount;
        if (engineReadOnly != nullptr)
        {
            rec.promotedCount = engineReadOnly->PromotedCount();
            rec.promotedBytes = static_cast<uint32_t>(engineReadOnly->TotalPromotedBytes());
        }
        frames_.push_back(rec);
    }

    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t elapsedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    totalOverheadUs_ += elapsedUs;

    // 硬开销熔断：累计 CPU 超限或连续单帧超限立即降级停采
    if (totalOverheadUs_ > cfg_.maxTotalCpuUs)
    {
        tripCircuitBreaker(TraceStopReason::TotalCpuBudgetExceeded);
        return;
    }
    if (elapsedUs > cfg_.maxFrameOverheadUs)
    {
        if (++consecutiveOverruns_ >= cfg_.maxConsecutiveOverruns)
        {
            tripCircuitBreaker(TraceStopReason::FrameOverheadExceeded);
        }
    }
    else
    {
        consecutiveOverruns_ = 0u;
    }
}

bool ReadOnlyTraceCollector::writeBinaryTrace(const std::string &path) const
{
    std::vector<TraceBlockRecord> activeBlocks;
    activeBlocks.reserve(512u);
    for (const auto &b : blockTable_)
    {
        if (b.occupied && b.hitCount > 0ull)
        {
            activeBlocks.push_back(b);
        }
    }

    TraceFileHeader hdr{};
    std::memcpy(hdr.magic, kTraceMagic, sizeof(kTraceMagic));
    hdr.version = kTraceVersion;
    hdr.stopReason = static_cast<uint32_t>(stopReason_.load(std::memory_order_acquire));
    hdr.codeImageHash64 = codeImageHash64_;
    hdr.totalOverheadUs = totalOverheadUs_;
    hdr.frameCount = static_cast<uint32_t>(frames_.size());
    hdr.blockCount = static_cast<uint32_t>(activeBlocks.size());
    hdr.payloadCrc32 = 0u;

    const size_t framesBytes = frames_.size() * sizeof(TraceFrameRecord);
    const size_t blocksBytes = activeBlocks.size() * sizeof(TraceBlockRecord);
    std::vector<uint8_t> crcBuf(sizeof(hdr) + framesBytes + blocksBytes);
    std::memcpy(crcBuf.data(), &hdr, sizeof(hdr));
    if (framesBytes > 0u)
    {
        std::memcpy(crcBuf.data() + sizeof(hdr), frames_.data(), framesBytes);
    }
    if (blocksBytes > 0u)
    {
        std::memcpy(crcBuf.data() + sizeof(hdr) + framesBytes, activeBlocks.data(), blocksBytes);
    }
    hdr.payloadCrc32 = RecompFeedbackEngine::ComputeCrc32(crcBuf.data(), crcBuf.size());

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
    if (framesBytes > 0u)
    {
        ofs.write(reinterpret_cast<const char *>(frames_.data()), static_cast<std::streamsize>(framesBytes));
    }
    if (blocksBytes > 0u)
    {
        ofs.write(reinterpret_cast<const char *>(activeBlocks.data()), static_cast<std::streamsize>(blocksBytes));
    }
    return ofs.good();
}

bool ReadOnlyTraceCollector::writeTsvSummary(const std::string &path) const
{
    std::vector<const TraceBlockRecord *> topBlocks;
    topBlocks.reserve(256u);
    for (const auto &b : blockTable_)
    {
        if (b.occupied && b.hitCount > 0ull) topBlocks.push_back(&b);
    }
    std::sort(topBlocks.begin(), topBlocks.end(), [](const TraceBlockRecord *a, const TraceBlockRecord *b) {
        return a->totalCycles > b->totalCycles;
    });

    std::ofstream ofs(path, std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << "# ps2x_readonly_trace_summary image_hash=0x" << std::hex << codeImageHash64_
        << std::dec << " frames=" << frames_.size()
        << " stop_reason=" << static_cast<uint32_t>(stopReason_.load(std::memory_order_acquire))
        << " collector_cpu_us=" << totalOverheadUs_ << "\n";
    ofs << "domain\tpc_hex\thits\tpromoted_hits\tfallbacks\ttotal_cycles\tlast_frame\n";
    const size_t limit = std::min<size_t>(topBlocks.size(), 128u);
    for (size_t i = 0; i < limit; ++i)
    {
        const TraceBlockRecord *b = topBlocks[i];
        char line[160]{};
        std::snprintf(line, sizeof(line), "%u\t0x%08X\t%llu\t%u\t%u\t%llu\t%u\n",
                      static_cast<unsigned>(b->domain),
                      b->pcOrKey,
                      static_cast<unsigned long long>(b->hitCount),
                      b->promotedHits,
                      b->fallbackCount,
                      static_cast<unsigned long long>(b->totalCycles),
                      b->lastHitFrame);
        ofs << line;
    }
    return ofs.good();
}

} // namespace ps2x::feedback
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2_stubs
{
    struct MissingTargetRecord
    {
        uint32_t targetAddr = 0u;
        uint32_t firstSourcePc = 0u;
        uint32_t firstCallerRa = 0u;
        uint64_t hitCount = 0u;
    };

    struct ProbeSnapshot
    {
        uint64_t lookupHits = 0u;
        uint64_t lookupMisses = 0u;
        uint64_t cdOpTotal = 0u;
        uint64_t cdReadSectorsTotal = 0u;
        uint64_t cdReadFailures = 0u;
        std::vector<MissingTargetRecord> topMissingTargets;
    };

    class RuntimeProbes
    {
    public:
        static RuntimeProbes &instance();

        // 从环境变量初始化（PS2X_STUB_PROBE / PS2X_CD_PROBE），默认全关
        void initFromEnv();
        void setEnabledForTest(bool stubProbe, bool cdProbe);
        void resetCounters();

        bool isStubProbeEnabled() const { return m_stubProbeEnabled.load(std::memory_order_relaxed); }
        bool isCdProbeEnabled() const { return m_cdProbeEnabled.load(std::memory_order_relaxed); }

        // 分支目标查表命中/未命中探针（挂接在 EE 分发器 lookupFunction 处）
        void recordLookupHit();
        void recordMissingTarget(uint32_t sourcePc, uint32_t targetAddr, uint32_t callerRa);

        // CD 命令与扇区读探针（挂接在 CD.cpp）
        void recordCdOp(const char *opName,
                        uint32_t lbn,
                        uint32_t sectors,
                        uint32_t dstAddr,
                        const char *sourceTag,
                        int32_t retCode,
                        int32_t lastError);

        ProbeSnapshot snapshot(size_t maxMissingEntries = 16u) const;
        void dumpSummaryToStderr(size_t maxMissingEntries = 16u) const;

    private:
        RuntimeProbes() = default;

        std::atomic<bool> m_stubProbeEnabled{false};
        std::atomic<bool> m_cdProbeEnabled{false};
        std::atomic<uint64_t> m_lookupHits{0u};
        std::atomic<uint64_t> m_lookupMisses{0u};
        std::atomic<uint64_t> m_cdOpTotal{0u};
        std::atomic<uint64_t> m_cdReadSectorsTotal{0u};
        std::atomic<uint64_t> m_cdReadFailures{0u};

        mutable std::mutex m_mutex;
        std::unordered_map<uint32_t, MissingTargetRecord> m_missingByTarget;
    };

} // namespace ps2_stubs
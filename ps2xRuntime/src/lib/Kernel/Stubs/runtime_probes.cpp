#include "runtime_probes.h"

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>

namespace ps2_stubs
{
    namespace
    {
        bool readEnvFlag(const char *name)
        {
#ifdef _WIN32
            char *buf = nullptr;
            size_t len = 0;
            if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr)
            {
                return false;
            }
            const bool enabled = (buf[0] == '1' || buf[0] == 't' || buf[0] == 'T');
            std::free(buf);
            return enabled;
#else
            const char *val = std::getenv(name);
            return val != nullptr && (val[0] == '1' || val[0] == 't' || val[0] == 'T');
#endif
        }
    } // namespace

    RuntimeProbes &RuntimeProbes::instance()
    {
        static RuntimeProbes g_probes;
        return g_probes;
    }

    void RuntimeProbes::initFromEnv()
    {
        m_stubProbeEnabled.store(readEnvFlag("PS2X_STUB_PROBE"), std::memory_order_relaxed);
        m_cdProbeEnabled.store(readEnvFlag("PS2X_CD_PROBE"), std::memory_order_relaxed);
    }

    void RuntimeProbes::setEnabledForTest(bool stubProbe, bool cdProbe)
    {
        m_stubProbeEnabled.store(stubProbe, std::memory_order_relaxed);
        m_cdProbeEnabled.store(cdProbe, std::memory_order_relaxed);
    }

    void RuntimeProbes::resetCounters()
    {
        m_lookupHits.store(0u, std::memory_order_relaxed);
        m_lookupMisses.store(0u, std::memory_order_relaxed);
        m_cdOpTotal.store(0u, std::memory_order_relaxed);
        m_cdReadSectorsTotal.store(0u, std::memory_order_relaxed);
        m_cdReadFailures.store(0u, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_missingByTarget.clear();
    }

    void RuntimeProbes::recordLookupHit()
    {
        if (!m_stubProbeEnabled.load(std::memory_order_relaxed))
        {
            return;
        }
        m_lookupHits.fetch_add(1u, std::memory_order_relaxed);
    }

    void RuntimeProbes::recordMissingTarget(uint32_t sourcePc, uint32_t targetAddr, uint32_t callerRa)
    {
        if (!m_stubProbeEnabled.load(std::memory_order_relaxed))
        {
            return;
        }

        const uint64_t totalMisses = m_lookupMisses.fetch_add(1u, std::memory_order_relaxed) + 1u;
        bool shouldLog = false;
        uint64_t targetHits = 0u;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto &rec = m_missingByTarget[targetAddr];
            if (rec.hitCount == 0u)
            {
                rec.targetAddr = targetAddr;
                rec.firstSourcePc = sourcePc;
                rec.firstCallerRa = callerRa;
                shouldLog = (m_missingByTarget.size() <= 64u);
            }
            ++rec.hitCount;
            targetHits = rec.hitCount;
        }

        // 首次命中前 64 个缺失目标，或总次数每 4096 次采样打印，避免刷屏拖慢 CPU
        if (shouldLog || (totalMisses % 4096u) == 0u)
        {
            std::cerr << "[probe:missing-target] pc=0x" << std::hex << sourcePc
                      << " target=0x" << targetAddr
                      << " ra=0x" << callerRa << std::dec
                      << " targetHits=" << targetHits
                      << " totalMisses=" << totalMisses << std::endl;
        }
    }

    void RuntimeProbes::recordCdOp(const char *opName,
                                   uint32_t lbn,
                                   uint32_t sectors,
                                   uint32_t dstAddr,
                                   const char *sourceTag,
                                   int32_t retCode,
                                   int32_t lastError)
    {
        if (!m_cdProbeEnabled.load(std::memory_order_relaxed))
        {
            return;
        }

        const uint64_t opIdx = m_cdOpTotal.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (retCode > 0 && sectors > 0u)
        {
            m_cdReadSectorsTotal.fetch_add(sectors, std::memory_order_relaxed);
        }
        else if (retCode <= 0)
        {
            m_cdReadFailures.fetch_add(1u, std::memory_order_relaxed);
        }

        if (opIdx <= 128u || (opIdx % 512u) == 0u || retCode <= 0)
        {
            std::cerr << "[probe:cd] #" << opIdx
                      << " op=" << (opName ? opName : "?")
                      << " src=" << (sourceTag ? sourceTag : "?")
                      << " lbn=0x" << std::hex << lbn
                      << " sectors=" << std::dec << sectors
                      << " dst=0x" << std::hex << dstAddr << std::dec
                      << " ret=" << retCode
                      << " err=" << lastError << std::endl;
        }
    }

    ProbeSnapshot RuntimeProbes::snapshot(size_t maxMissingEntries) const
    {
        ProbeSnapshot snap{};
        snap.lookupHits = m_lookupHits.load(std::memory_order_relaxed);
        snap.lookupMisses = m_lookupMisses.load(std::memory_order_relaxed);
        snap.cdOpTotal = m_cdOpTotal.load(std::memory_order_relaxed);
        snap.cdReadSectorsTotal = m_cdReadSectorsTotal.load(std::memory_order_relaxed);
        snap.cdReadFailures = m_cdReadFailures.load(std::memory_order_relaxed);

        std::lock_guard<std::mutex> lock(m_mutex);
        snap.topMissingTargets.reserve(m_missingByTarget.size());
        for (const auto &[addr, rec] : m_missingByTarget)
        {
            snap.topMissingTargets.push_back(rec);
        }
        std::sort(snap.topMissingTargets.begin(), snap.topMissingTargets.end(),
                  [](const MissingTargetRecord &a, const MissingTargetRecord &b) {
                      return a.hitCount > b.hitCount;
                  });
        if (snap.topMissingTargets.size() > maxMissingEntries)
        {
            snap.topMissingTargets.resize(maxMissingEntries);
        }
        return snap;
    }

    void RuntimeProbes::dumpSummaryToStderr(size_t maxMissingEntries) const
    {
        if (!isStubProbeEnabled() && !isCdProbeEnabled())
        {
            return;
        }
        const ProbeSnapshot snap = snapshot(maxMissingEntries);
        std::cerr << "[probe:summary] lookupHits=" << snap.lookupHits
                  << " lookupMisses=" << snap.lookupMisses
                  << " cdOps=" << snap.cdOpTotal
                  << " cdSectors=" << snap.cdReadSectorsTotal
                  << " cdFail=" << snap.cdReadFailures << std::endl;
        for (const auto &rec : snap.topMissingTargets)
        {
            std::cerr << "  missing target=0x" << std::hex << rec.targetAddr
                      << " firstPc=0x" << rec.firstSourcePc
                      << " ra=0x" << rec.firstCallerRa << std::dec
                      << " count=" << rec.hitCount << std::endl;
        }
    }

} // namespace ps2_stubs
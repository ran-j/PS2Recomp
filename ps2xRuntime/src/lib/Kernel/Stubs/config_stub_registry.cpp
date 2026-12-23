#include "config_stub_registry.h"
#include "ps2_runtime.h"
#include "CD.h"
#include "runtime_probes.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

namespace ps2_stubs
{
    namespace
    {
        std::string readEnvVar(const char *name)
        {
#ifdef _WIN32
            char *buf = nullptr;
            size_t len = 0;
            if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr)
            {
                return {};
            }
            std::string value(buf);
            std::free(buf);
            return value;
#else
            const char *val = std::getenv(name);
            return val != nullptr ? std::string(val) : std::string();
#endif
        }

        std::string trim(std::string_view sv)
        {
            size_t start = 0;
            while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])))
            {
                ++start;
            }
            size_t end = sv.size();
            while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])))
            {
                --end;
            }
            return std::string(sv.substr(start, end - start));
        }

        // 剥离行尾 '#' 注释（保留引号内的 '#'）
        std::string stripTomlComment(std::string_view line)
        {
            bool inDouble = false;
            bool inSingle = false;
            for (size_t i = 0; i < line.size(); ++i)
            {
                const char c = line[i];
                if (c == '"' && !inSingle)
                {
                    inDouble = !inDouble;
                }
                else if (c == '\'' && !inDouble)
                {
                    inSingle = !inSingle;
                }
                else if (c == '#' && !inDouble && !inSingle)
                {
                    return std::string(line.substr(0, i));
                }
            }
            return std::string(line);
        }

        std::string unquote(std::string_view sv)
        {
            std::string s = trim(sv);
            if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                                  (s.front() == '\'' && s.back() == '\'')))
            {
                return s.substr(1, s.size() - 2);
            }
            return s;
        }

        bool parseU32(std::string_view sv, uint32_t &out)
        {
            std::string s = unquote(sv);
            if (s.empty())
            {
                return false;
            }
            try
            {
                size_t idx = 0;
                const unsigned long val = std::stoul(s, &idx, 0); // 自动支持 0x 十六进制与十进制
                if (idx != s.size() || val > 0xFFFFFFFFul)
                {
                    return false;
                }
                out = static_cast<uint32_t>(val);
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        bool parseBool(std::string_view sv)
        {
            std::string s = unquote(sv);
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s == "true" || s == "1" || s == "yes";
        }

        // 仅在条目显式声明 bind_unmatched_noop=true 时绑定的安全诊断兜底桩
        void unmatchedConfigStubFallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)rdram;
            (void)runtime;
            if (ctx != nullptr)
            {
                RuntimeProbes::instance().recordMissingTarget(ctx->pc, ctx->pc, 0u);
                // 返回 0 避免死循环，同时不伪造成功句柄
                ctx->r[2] = _mm_setzero_si128();
            }
        }
    } // namespace

    ConfigStubRegistry &ConfigStubRegistry::instance()
    {
        static ConfigStubRegistry g_registry;
        return g_registry;
    }

    ConfigStubRegistry::ConfigStubRegistry()
    {
        initDefaultBuiltinSymbols();
    }

    void ConfigStubRegistry::initDefaultBuiltinSymbols()
    {
        // 注册 CD.h 全集已知桩符号，供配置表按名称精确解析
        registerBuiltinSymbol("sceCdRead", &sceCdRead);
        registerBuiltinSymbol("sceCdSync", &sceCdSync);
        registerBuiltinSymbol("sceCdGetError", &sceCdGetError);
        registerBuiltinSymbol("sceCdRI", &sceCdRI);
        registerBuiltinSymbol("sceCdRM", &sceCdRM);
        registerBuiltinSymbol("sceCdApplyNCmd", &sceCdApplyNCmd);
        registerBuiltinSymbol("sceCdBreak", &sceCdBreak);
        registerBuiltinSymbol("sceCdCallback", &sceCdCallback);
        registerBuiltinSymbol("sceCdChangeThreadPriority", &sceCdChangeThreadPriority);
        registerBuiltinSymbol("sceCdDelayThread", &sceCdDelayThread);
        registerBuiltinSymbol("sceCdDiskReady", &sceCdDiskReady);
        registerBuiltinSymbol("sceCdGetDiskType", &sceCdGetDiskType);
        registerBuiltinSymbol("sceCdGetReadPos", &sceCdGetReadPos);
        registerBuiltinSymbol("sceCdGetToc", &sceCdGetToc);
        registerBuiltinSymbol("sceCdInit", &sceCdInit);
        registerBuiltinSymbol("sceCdInitEeCB", &sceCdInitEeCB);
        registerBuiltinSymbol("sceCdIntToPos", &sceCdIntToPos);
        registerBuiltinSymbol("sceCdLayerSearchFile", &sceCdLayerSearchFile);
        registerBuiltinSymbol("sceCdMmode", &sceCdMmode);
        registerBuiltinSymbol("sceCdNcmdDiskReady", &sceCdNcmdDiskReady);
        registerBuiltinSymbol("sceCdPause", &sceCdPause);
        registerBuiltinSymbol("sceCdPosToInt", &sceCdPosToInt);
        registerBuiltinSymbol("sceCdReadChain", &sceCdReadChain);
        registerBuiltinSymbol("sceCdReadClock", &sceCdReadClock);
        registerBuiltinSymbol("sceCdReadIOPm", &sceCdReadIOPm);
        registerBuiltinSymbol("sceCdSearchFile", &sceCdSearchFile);
        registerBuiltinSymbol("sceCdSeek", &sceCdSeek);
        registerBuiltinSymbol("sceCdStandby", &sceCdStandby);
        registerBuiltinSymbol("sceCdStatus", &sceCdStatus);
        registerBuiltinSymbol("sceCdStInit", &sceCdStInit);
        registerBuiltinSymbol("sceCdStop", &sceCdStop);
        registerBuiltinSymbol("sceCdStPause", &sceCdStPause);
        registerBuiltinSymbol("sceCdStRead", &sceCdStRead);
        registerBuiltinSymbol("sceCdStream", &sceCdStream);
        registerBuiltinSymbol("sceCdStResume", &sceCdStResume);
        registerBuiltinSymbol("sceCdStSeek", &sceCdStSeek);
        registerBuiltinSymbol("sceCdStSeekF", &sceCdStSeekF);
        registerBuiltinSymbol("sceCdStStart", &sceCdStStart);
        registerBuiltinSymbol("sceCdStStat", &sceCdStStat);
        registerBuiltinSymbol("sceCdStStop", &sceCdStStop);
        registerBuiltinSymbol("sceCdSyncS", &sceCdSyncS);
        registerBuiltinSymbol("sceCdTrayReq", &sceCdTrayReq);
    }

    void ConfigStubRegistry::registerBuiltinSymbol(const std::string &name, StubFn fn)
    {
        if (!name.empty() && fn != nullptr)
        {
            m_builtinSymbols[name] = fn;
        }
    }

    StubFn ConfigStubRegistry::resolveBuiltinStub(const std::string &name) const
    {
        const auto it = m_builtinSymbols.find(name);
        return it != m_builtinSymbols.end() ? it->second : nullptr;
    }

    bool ConfigStubRegistry::parseTomlFile(const std::filesystem::path &path,
                                           std::vector<ConfigStubEntry> &outEntries,
                                           std::string *errorOut)
    {
        outEntries.clear();
        std::ifstream ifs(path);
        if (!ifs.is_open())
        {
            if (errorOut)
            {
                *errorOut = "Unable to open TOML stub config file";
            }
            return false;
        }

        enum class SectionMode
        {
            None,
            StubArrayItem, // [[stubs]]
            StubKeyMap     // [stubs]
        };

        SectionMode mode = SectionMode::None;
        ConfigStubEntry current{};
        bool hasActiveItem = false;

        auto flushCurrent = [&]() {
            if (hasActiveItem && (!current.name.empty() || current.address != 0u))
            {
                outEntries.push_back(current);
            }
            current = {};
            hasActiveItem = false;
        };

        std::string rawLine;
        while (std::getline(ifs, rawLine))
        {
            const std::string line = trim(stripTomlComment(rawLine));
            if (line.empty())
            {
                continue;
            }

            // 解析节头 [[stubs]] 或 [stubs] / [other]
            if (line.size() >= 4 && line.rfind("[[", 0) == 0 && line.substr(line.size() - 2) == "]]")
            {
                flushCurrent();
                const std::string sec = trim(line.substr(2, line.size() - 4));
                if (sec == "stubs" || sec == "stub")
                {
                    mode = SectionMode::StubArrayItem;
                    hasActiveItem = true;
                }
                else
                {
                    mode = SectionMode::None;
                }
                continue;
            }
            if (line.size() >= 2 && line.front() == '[' && line.back() == ']')
            {
                flushCurrent();
                const std::string sec = trim(line.substr(1, line.size() - 2));
                mode = (sec == "stubs" || sec == "stub_map") ? SectionMode::StubKeyMap : SectionMode::None;
                continue;
            }

            const size_t eqPos = line.find('=');
            if (eqPos == std::string::npos)
            {
                continue;
            }

            const std::string key = trim(line.substr(0, eqPos));
            const std::string val = trim(line.substr(eqPos + 1));

            if (mode == SectionMode::StubArrayItem)
            {
                if (key == "name" || key == "symbol")
                {
                    current.name = unquote(val);
                }
                else if (key == "address" || key == "addr" || key == "pc")
                {
                    parseU32(val, current.address);
                }
                else if (key == "signature" || key == "sig")
                {
                    current.signature = unquote(val);
                }
                else if (key == "note" || key == "comment")
                {
                    current.note = unquote(val);
                }
                else if (key == "override")
                {
                    current.overrideExisting = parseBool(val);
                }
                else if (key == "bind_unmatched_noop")
                {
                    current.bindUnmatchedNoop = parseBool(val);
                }
            }
            else if (mode == SectionMode::StubKeyMap)
            {
                // 兼容 [stubs] 下 "sceCdRead = 0x00123450" 与 "0x00123450 = \"sceCdRead\"" 两种写法
                ConfigStubEntry mapped{};
                uint32_t addr = 0u;
                if (parseU32(val, addr))
                {
                    mapped.name = unquote(key);
                    mapped.address = addr;
                    outEntries.push_back(std::move(mapped));
                }
                else if (parseU32(key, addr))
                {
                    mapped.name = unquote(val);
                    mapped.address = addr;
                    outEntries.push_back(std::move(mapped));
                }
            }
        }

        flushCurrent();
        return true;
    }

    ConfigStubLoadStats ConfigStubRegistry::loadAndRegisterFile(const std::filesystem::path &path,
                                                                const StubRegisterCallbacks &callbacks)
    {
        ConfigStubLoadStats stats{};
        stats.configProvided = true;
        stats.configPath = path;

        std::vector<ConfigStubEntry> entries;
        std::string parseErr;
        if (!parseTomlFile(path, entries, &parseErr))
        {
            std::cerr << "[config-stubs] failed to parse " << path.string() << ": " << parseErr << std::endl;
            m_lastStats = stats;
            return stats;
        }

        stats.parseOk = true;
        stats.totalEntries = entries.size();

        for (const ConfigStubEntry &entry : entries)
        {
            // 地址必须 4 字节对齐且非零
            if (entry.address == 0u || (entry.address & 3u) != 0u || entry.name.empty())
            {
                ++stats.invalidEntryCount;
                continue;
            }

            if (callbacks.hasFunction && callbacks.hasFunction(entry.address) && !entry.overrideExisting)
            {
                ++stats.skippedExistingCount;
                continue;
            }

            StubFn fn = resolveBuiltinStub(entry.name);
            if (fn != nullptr)
            {
                if (callbacks.registerFunction)
                {
                    callbacks.registerFunction(entry.address, fn);
                }
                ++stats.registeredCount;
            }
            else
            {
                ++stats.unmatchedCount;
                if (stats.unmatchedSampleNames.size() < 16u)
                {
                    stats.unmatchedSampleNames.push_back(entry.name);
                }
                if (entry.bindUnmatchedNoop && callbacks.registerFunction)
                {
                    callbacks.registerFunction(entry.address, &unmatchedConfigStubFallback);
                }
            }
        }

        std::cerr << "[config-stubs] Registered " << stats.registeredCount
                  << " stubs from " << path.string()
                  << " (" << stats.unmatchedCount << " unmatched, "
                  << stats.skippedExistingCount << " kept existing, "
                  << stats.invalidEntryCount << " invalid)" << std::endl;

        m_lastStats = stats;
        return stats;
    }

    ConfigStubLoadStats ConfigStubRegistry::loadAndRegisterFromEnv(const StubRegisterCallbacks &callbacks)
    {
        std::string cfgPath = readEnvVar("PS2X_STUB_CONFIG");
        if (cfgPath.empty())
        {
            cfgPath = readEnvVar("PS2X_VM_CONFIG_PATH");
        }
        if (cfgPath.empty())
        {
            ConfigStubLoadStats empty{};
            m_lastStats = empty;
            return empty; // 默认关闭：未设环境变量时零改动
        }
        return loadAndRegisterFile(std::filesystem::path(cfgPath), callbacks);
    }

    ConfigStubLoadStats ConfigStubRegistry::lastStats() const
    {
        return m_lastStats;
    }

} // namespace ps2_stubs
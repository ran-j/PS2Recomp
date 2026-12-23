#pragma once

#include "ps2_stubs.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2_stubs
{
    using StubFn = void (*)(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    // 单条配置桩表项（通用结构，不含任何特定游戏硬编码）
    struct ConfigStubEntry
    {
        std::string name;              // 桩符号名（如 "sceCdRead"）
        uint32_t address = 0u;         // Guest EE 虚拟地址（4 字节对齐）
        std::string signature;         // 可选：参数/返回值签名备注
        std::string note;              // 可选：来源/版本说明
        bool overrideExisting = false; // 默认不覆盖已有静态重编译函数
        bool bindUnmatchedNoop = false;// 未匹配内置桩时是否绑定诊断兜底空桩（默认 false）
    };

    // 桩表加载与注册统计结果
    struct ConfigStubLoadStats
    {
        bool configProvided = false;
        bool parseOk = false;
        std::filesystem::path configPath;
        size_t totalEntries = 0;
        size_t registeredCount = 0;
        size_t unmatchedCount = 0;
        size_t skippedExistingCount = 0;
        size_t invalidEntryCount = 0;
        std::vector<std::string> unmatchedSampleNames;
    };

    // 运行期函数表写入回调（解耦具体 PS2Runtime 内部容器实现）
    struct StubRegisterCallbacks
    {
        std::function<bool(uint32_t addr)> hasFunction;
        std::function<void(uint32_t addr, StubFn fn)> registerFunction;
    };

    class ConfigStubRegistry
    {
    public:
        static ConfigStubRegistry &instance();

        // 解析 TOML 子集文件到条目列表（零外部依赖）
        static bool parseTomlFile(const std::filesystem::path &path,
                                  std::vector<ConfigStubEntry> &outEntries,
                                  std::string *errorOut = nullptr);

        // 查询内置符号表（包含 CD.h 全集及可扩展内核桩）
        StubFn resolveBuiltinStub(const std::string &name) const;

        // 允许其他模块（如 SIF/Pad/Audio）在启动期追加内置桩符号
        void registerBuiltinSymbol(const std::string &name, StubFn fn);

        // 从显式路径加载并注册到运行时函数表
        ConfigStubLoadStats loadAndRegisterFile(const std::filesystem::path &path,
                                                const StubRegisterCallbacks &callbacks);

        // 读取环境变量 PS2X_STUB_CONFIG（或别名 PS2X_VM_CONFIG_PATH）；未设置则返回 configProvided=false
        ConfigStubLoadStats loadAndRegisterFromEnv(const StubRegisterCallbacks &callbacks);

        // 获取最近一次加载统计
        ConfigStubLoadStats lastStats() const;

    private:
        ConfigStubRegistry();
        void initDefaultBuiltinSymbols();

        std::unordered_map<std::string, StubFn> m_builtinSymbols;
        ConfigStubLoadStats m_lastStats{};
    };

} // namespace ps2_stubs
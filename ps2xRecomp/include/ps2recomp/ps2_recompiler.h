#ifndef PS2RECOMP_PS2_RECOMPILER_H
#define PS2RECOMP_PS2_RECOMPILER_H

#include "code_generator.h"
#include "config_manager.h"
#include "recompiler_reporter.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <memory>
#include <map>

namespace ps2recomp
{
    class R5900Decoder;
    class ElfParser;

    enum class StubTarget
    {
        Unknown,
        Syscall,
        Stub
    };

    class PS2Recompiler
    {
    public:
        explicit PS2Recompiler(const std::string &configPath);
        ~PS2Recompiler();

        bool initialize();
        bool recompile();
        void generateOutput();
        void printReport() const;
        const RecompilerReporter::Counters &reportCounters() const { return m_reporter.counters(); }

        static StubTarget resolveStubTarget(const std::string& name);
        static bool IsCorrectnessCriticalFunctionName(const std::string &name);
        static size_t DiscoverAdditionalEntryPoints(
            std::vector<Function> &functions,
            std::unordered_map<uint32_t, std::vector<Instruction>> &decodedFunctions,
            const std::vector<Section> &sections);
        static size_t ResliceEntryFunctions(std::vector<Function> &functions, std::unordered_map<uint32_t, std::vector<Instruction>> &decodedFunctions);
        static size_t CollectPostTransferEntryTargets(
            const std::vector<Function> &functions,
            const std::unordered_map<uint32_t, std::vector<Instruction>> &decodedFunctions,
            std::unordered_map<uint32_t, std::vector<uint32_t>> &targetsByOwner);
        static size_t CollectInternalEntryTargets(
            const std::vector<Function> &functions,
            const std::unordered_map<uint32_t, std::vector<Instruction>> &decodedFunctions,
            const std::unordered_set<uint32_t> &entryAddresses,
            std::unordered_map<uint32_t, std::vector<uint32_t>> &targetsByOwner);

        static std::string ClampFilenameLength(const std::string& baseName, const std::string& extension, std::size_t maxLength);

    private:
        ConfigManager m_configManager;
        std::unique_ptr<ElfParser> m_elfParser;
        std::unique_ptr<R5900Decoder> m_decoder;
        std::unique_ptr<CodeGenerator> m_codeGenerator;
        RecompilerConfig m_config;
        RecompilerReporter m_reporter;

        std::vector<Function> m_functions;
        std::vector<Symbol> m_symbols;
        std::vector<Section> m_sections;
        std::vector<Relocation> m_relocations;

        std::unordered_map<uint32_t, std::vector<Instruction>> m_decodedFunctions;
        std::unordered_map<std::string, bool> m_skipFunctions;
        std::unordered_set<uint32_t> m_skipFunctionStarts;
        std::unordered_set<std::string> m_stubFunctions;
        std::unordered_set<uint32_t> m_stubFunctionStarts;
        std::unordered_map<uint32_t, std::string> m_stubHandlerBindingsByStart;
        std::unordered_set<uint32_t> m_entryPointHintStarts;
        std::unordered_set<uint32_t> m_correctnessCriticalFunctionStarts;
        std::unordered_map<uint32_t, std::vector<std::string>> m_localFunctionNamesByStart;
        std::map<uint32_t, std::string> m_generatedStubs;
        std::unordered_map<uint32_t, std::string> m_functionRenames;
        std::unordered_map<uint32_t, std::vector<uint32_t>> m_resumeEntryTargetsByOwner;
        CodeGenerator::BootstrapInfo m_bootstrapInfo;

        bool decodeFunction(Function &function);
        void discoverAdditionalEntryPoints();
        bool shouldSkipFunction(const Function &function) const;
        bool isStubFunction(const Function &function) const;
        bool isLocalFunction(const Function &function) const;
        bool isCorrectnessCriticalFunction(const Function &function) const;
        bool hasResolvedStubHandler(const Function &function) const;
        void collectCorrectnessCriticalFunctionStarts();
        bool generateFunctionHeader();
        bool generateStubHeader();
        bool writeToFile(const std::string &path, const std::string &content);
        std::filesystem::path getOutputPath(const Function &function) const;
        static std::string clampFilenameLength(const std::string& baseName, const std::string& extension, std::size_t maxLength);
        std::string sanitizeFunctionName(const std::string &name) const;       
    };

}

#endif

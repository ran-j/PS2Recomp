#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps2_stubs
{

    // ISO9660 目录项元数据（只读，不绑定任何特定游戏结构）
    struct IsoFileEntry
    {
        std::string normalizedPath; // 规范化路径：大写、正斜杠、无前导斜杠、无 ";1" 后缀
        std::string rawName;        // 原始 ISO9660 文件名（含版本后缀）
        uint32_t lbn = 0;           // 起始逻辑块号（2048B 扇区索引）
        uint32_t sizeBytes = 0;     // 文件字节大小
        uint32_t sectors = 0;       // 占用扇区数 ceil(sizeBytes / 2048)
        uint8_t flags = 0;          // ISO9660 File Flags（bit1 = 0x02 表示目录）
    };

    // 光盘几何与格式探测结果
    struct IsoDiscInfo
    {
        std::filesystem::path imagePath;
        uint64_t fileSizeBytes = 0;
        uint32_t sectorStride = 2048;   // 2048 (ISO) 或 2352 (RAW BIN)
        uint32_t userDataOffset = 0;    // 0 (ISO) / 16 (Mode1 RAW) / 24 (Mode2 Form1 RAW)
        uint32_t logicalBlockSize = 2048;
        uint32_t totalSectors = 0;
        uint32_t rootDirLbn = 0;
        uint32_t rootDirSize = 0;
        bool isDvd = true;              // true -> SCECdPS2DVD(0x14), false -> SCECdPS2CD(0x12)
        std::string volumeId;
    };

    // 最小只读 ISO9660 光盘读取层（线程安全，默认未挂载）
    class IsoDisc
    {
    public:
        static constexpr uint32_t kUserSectorSize = 2048u;
        static constexpr uint32_t kRawSectorSize = 2352u;
        static constexpr uint32_t kPvdLbn = 16u;

        static IsoDisc &instance();

        // 显式挂载/卸载镜像；失败时保持未挂载状态并返回 false
        bool mount(const std::filesystem::path &imagePath, std::string *errorOut = nullptr);
        void unmount();

        // 按环境变量 PS2X_ISO_PATH 惰性尝试一次挂载；未设置时直接返回 false（零开销）
        bool tryAutoMountFromEnv();

        bool isMounted() const;
        IsoDiscInfo getInfo() const;

        // ISO9660 路径查找（自动剥离 cdrom0:/cdrom: 前缀与 ;1 后缀，大小写不敏感）
        bool searchFile(std::string_view guestPath, IsoFileEntry &outEntry) const;

        // 按 LBN 读取连续扇区到目标缓冲（自动按用户数据偏移解包 2048B 有效载荷）
        bool readSectors(uint32_t lbn, uint32_t sectorCount, uint8_t *dst, size_t dstBytes) const;

        // 判断 LBN 是否位于合法镜像扇区范围内
        bool isValidLbn(uint32_t lbn) const;

        // 填充标准 1024 字节 PS2 TOC 缓冲（含 Lead-Out MSF）
        bool fillToc(uint8_t *toc1024) const;

        // 调试用：列出已索引文件数量
        size_t indexedFileCount() const;

        // 路径规范化工具（供外部测试与 CD stub 复用）
        static std::string normalizeIsoPath(std::string_view rawPath);

    private:
        IsoDisc() = default;
        ~IsoDisc() = default;
        IsoDisc(const IsoDisc &) = delete;
        IsoDisc &operator=(const IsoDisc &) = delete;

        bool detectSectorLayoutLocked();
        bool parsePrimaryVolumeDescriptorLocked(std::string *errorOut);
        bool indexDirectoryRecursiveLocked(uint32_t dirLbn,
                                           uint32_t dirSizeBytes,
                                           const std::string &prefix,
                                           uint32_t depth);
        bool readRawUserSectorLocked(uint32_t lbn, uint8_t *dst2048) const;

        mutable std::mutex m_mutex;
        mutable std::ifstream m_stream;
        bool m_mounted = false;
        bool m_envAutoMountAttempted = false;
        IsoDiscInfo m_info{};
        std::unordered_map<std::string, IsoFileEntry> m_entriesByPath;
    };

} // namespace ps2_stubs
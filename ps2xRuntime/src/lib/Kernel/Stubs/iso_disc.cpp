#include "iso_disc.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace ps2_stubs
{
    namespace
    {
        constexpr uint32_t kMaxIsoDirDepth = 16u;
        constexpr uint32_t kCdMaxSectorsHeuristic = 360000u; // ~737MB 以下且 2352B 扇区视为 CD

        // 跨平台安全读取环境变量（避免 MSVC getenv C4996 告警）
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

        uint16_t readLe16(const uint8_t *p)
        {
            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u);
        }

        uint32_t readLe32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) |
                   (static_cast<uint32_t>(p[3]) << 24u);
        }

        uint8_t toBcdByte(uint32_t val)
        {
            const uint32_t clamped = val % 100u;
            return static_cast<uint8_t>(((clamped / 10u) << 4u) | (clamped % 10u));
        }

        std::string trimRightSpaces(std::string_view sv)
        {
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\0'))
            {
                sv.remove_suffix(1);
            }
            return std::string(sv);
        }
    } // namespace

    IsoDisc &IsoDisc::instance()
    {
        static IsoDisc g_instance;
        return g_instance;
    }

    std::string IsoDisc::normalizeIsoPath(std::string_view rawPath)
    {
        std::string s(rawPath);
        // 统一斜杠方向为 '/'
        for (char &ch : s)
        {
            if (ch == '\\')
            {
                ch = '/';
            }
            else
            {
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            }
        }

        // 剥离常见 PS2 设备前缀（如 CDROM0:, CDROM:, HOST0:）
        const size_t colonPos = s.find(':');
        if (colonPos != std::string::npos)
        {
            s.erase(0, colonPos + 1);
        }

        // 去掉前导斜杠与冗余连续斜杠
        while (!s.empty() && s.front() == '/')
        {
            s.erase(s.begin());
        }

        std::string collapsed;
        collapsed.reserve(s.size());
        bool prevSlash = false;
        for (char ch : s)
        {
            if (ch == '/')
            {
                if (!prevSlash)
                {
                    collapsed.push_back(ch);
                    prevSlash = true;
                }
            }
            else
            {
                collapsed.push_back(ch);
                prevSlash = false;
            }
        }

        // 剥离 ISO9660 版本后缀（例如 ";1"）
        const size_t semiPos = collapsed.find(';');
        if (semiPos != std::string::npos)
        {
            collapsed.erase(semiPos);
        }

        // 去掉尾部多余斜杠
        while (!collapsed.empty() && collapsed.back() == '/')
        {
            collapsed.pop_back();
        }
        return collapsed;
    }

    bool IsoDisc::tryAutoMountFromEnv()
    {
        std::string envPath;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_mounted)
            {
                return true;
            }
            if (m_envAutoMountAttempted)
            {
                return false;
            }
            m_envAutoMountAttempted = true;
            envPath = readEnvVar("PS2X_ISO_PATH");
        }

        if (envPath.empty())
        {
            return false; // 默认关闭：未配置环境变量时不挂载，零改动旧行为
        }

        std::string err;
        if (!mount(std::filesystem::path(envPath), &err))
        {
            std::cerr << "[IsoDisc] auto-mount failed for PS2X_ISO_PATH=\"" << envPath
                      << "\": " << err << " (falling back to legacy CD stub)" << std::endl;
            return false;
        }
        return true;
    }

    bool IsoDisc::mount(const std::filesystem::path &imagePath, std::string *errorOut)
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        m_mounted = false;
        m_entriesByPath.clear();
        m_info = {};
        if (m_stream.is_open())
        {
            m_stream.close();
        }

        std::error_code ec;
        if (!std::filesystem::exists(imagePath, ec) || !std::filesystem::is_regular_file(imagePath, ec))
        {
            if (errorOut)
            {
                *errorOut = "ISO image file does not exist or is not a regular file";
            }
            return false;
        }

        const uint64_t fileSize = std::filesystem::file_size(imagePath, ec);
        if (ec || fileSize < static_cast<uint64_t>(kPvdLbn + 1u) * kUserSectorSize)
        {
            if (errorOut)
            {
                *errorOut = "ISO image file is too small to contain a Primary Volume Descriptor";
            }
            return false;
        }

        m_stream.open(imagePath, std::ios::binary | std::ios::in);
        if (!m_stream.is_open())
        {
            if (errorOut)
            {
                *errorOut = "Failed to open ISO image stream";
            }
            return false;
        }

        m_info.imagePath = imagePath;
        m_info.fileSizeBytes = fileSize;

        // 1. 探测扇区步长与用户数据偏移（2048 ISO / 2352 Mode1 / 2352 Mode2 Form1）
        if (!detectSectorLayoutLocked())
        {
            m_stream.close();
            if (errorOut)
            {
                *errorOut = "Unable to locate valid ISO9660 CD001 Primary Volume Descriptor";
            }
            return false;
        }

        // 2. 解析 PVD 与根目录记录
        if (!parsePrimaryVolumeDescriptorLocked(errorOut))
        {
            m_stream.close();
            return false;
        }

        // 3. 递归建立路径索引表（目录树一般数千项以内，内存占用极低）
        if (!indexDirectoryRecursiveLocked(m_info.rootDirLbn, m_info.rootDirSize, "", 0u))
        {
            m_stream.close();
            m_entriesByPath.clear();
            if (errorOut)
            {
                *errorOut = "Failed to index ISO9660 directory tree";
            }
            return false;
        }

        m_mounted = true;
        std::cerr << "[IsoDisc] Mounted: " << m_info.imagePath.string()
                  << " size=" << m_info.fileSizeBytes
                  << " stride=" << m_info.sectorStride
                  << " sectors=" << m_info.totalSectors
                  << " files=" << m_entriesByPath.size()
                  << " type=" << (m_info.isDvd ? "DVD" : "CD")
                  << std::endl;
        return true;
    }

    void IsoDisc::unmount()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stream.is_open())
        {
            m_stream.close();
        }
        m_mounted = false;
        m_entriesByPath.clear();
        m_info = {};
    }

    bool IsoDisc::isMounted() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_mounted;
    }

    IsoDiscInfo IsoDisc::getInfo() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_info;
    }

    size_t IsoDisc::indexedFileCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_entriesByPath.size();
    }

    bool IsoDisc::detectSectorLayoutLocked()
    {
        struct LayoutCandidate
        {
            uint32_t stride;
            uint32_t offset;
        };

        // 按常见顺序探测：标准 2048 ISO -> 2352 Mode1 -> 2352 Mode2 Form1
        constexpr std::array<LayoutCandidate, 3> kCandidates = {{
            {kUserSectorSize, 0u},
            {kRawSectorSize, 16u},
            {kRawSectorSize, 24u},
        }};

        std::array<uint8_t, 8> header{};
        for (const auto &cand : kCandidates)
        {
            const uint64_t pvdPos = static_cast<uint64_t>(kPvdLbn) * cand.stride + cand.offset;
            if (pvdPos + header.size() > m_info.fileSizeBytes)
            {
                continue;
            }
            m_stream.clear();
            m_stream.seekg(static_cast<std::streamoff>(pvdPos), std::ios::beg);
            if (!m_stream.read(reinterpret_cast<char *>(header.data()), static_cast<std::streamsize>(header.size())))
            {
                continue;
            }
            // ECMA-119 PVD: byte[0]=0x01 (Primary), byte[1..5]="CD001", byte[6]=0x01
            if (header[0] == 0x01u && std::memcmp(header.data() + 1, "CD001", 5) == 0)
            {
                m_info.sectorStride = cand.stride;
                m_info.userDataOffset = cand.offset;
                return true;
            }
        }
        return false;
    }

    bool IsoDisc::readRawUserSectorLocked(uint32_t lbn, uint8_t *dst2048) const
    {
        const uint64_t fileOffset = static_cast<uint64_t>(lbn) * m_info.sectorStride + m_info.userDataOffset;
        if (fileOffset + kUserSectorSize > m_info.fileSizeBytes)
        {
            return false;
        }
        m_stream.clear();
        m_stream.seekg(static_cast<std::streamoff>(fileOffset), std::ios::beg);
        m_stream.read(reinterpret_cast<char *>(dst2048), static_cast<std::streamsize>(kUserSectorSize));
        return m_stream.gcount() == static_cast<std::streamsize>(kUserSectorSize);
    }

    bool IsoDisc::parsePrimaryVolumeDescriptorLocked(std::string *errorOut)
    {
        std::array<uint8_t, kUserSectorSize> pvd{};
        if (!readRawUserSectorLocked(kPvdLbn, pvd.data()))
        {
            if (errorOut)
            {
                *errorOut = "Failed to read PVD sector 16";
            }
            return false;
        }

        if (pvd[0] != 0x01u || std::memcmp(pvd.data() + 1, "CD001", 5) != 0)
        {
            if (errorOut)
            {
                *errorOut = "Invalid PVD signature";
            }
            return false;
        }

        const uint32_t volumeSectors = readLe32(pvd.data() + 80);
        const uint16_t blockSize = readLe16(pvd.data() + 128);
        const uint32_t fileBackedSectors = static_cast<uint32_t>(m_info.fileSizeBytes / m_info.sectorStride);

        m_info.logicalBlockSize = (blockSize == kUserSectorSize) ? blockSize : kUserSectorSize;
        // 取 PVD 声明扇区数与实际文件扇区数的合理有效值，防止截断镜像越界
        m_info.totalSectors = (volumeSectors > 0u) ? std::min(volumeSectors, fileBackedSectors) : fileBackedSectors;
        m_info.volumeId = trimRightSpaces(std::string_view(reinterpret_cast<const char *>(pvd.data() + 40), 32));

        // 根目录记录固定位于 PVD 偏移 156，长度 34 字节
        const uint8_t *rootRec = pvd.data() + 156;
        if (rootRec[0] < 34u)
        {
            if (errorOut)
            {
                *errorOut = "Malformed ISO9660 root directory record";
            }
            return false;
        }
        m_info.rootDirLbn = readLe32(rootRec + 2);
        m_info.rootDirSize = readLe32(rootRec + 10);

        // 根据扇区步长与总容量区分 CD / DVD（不硬编码任何游戏名）
        m_info.isDvd = !(m_info.sectorStride == kRawSectorSize && m_info.totalSectors <= kCdMaxSectorsHeuristic);
        return m_info.rootDirLbn < m_info.totalSectors && m_info.rootDirSize > 0u;
    }

    bool IsoDisc::indexDirectoryRecursiveLocked(uint32_t dirLbn,
                                                uint32_t dirSizeBytes,
                                                const std::string &prefix,
                                                uint32_t depth)
    {
        if (depth > kMaxIsoDirDepth || dirSizeBytes == 0u)
        {
            return true;
        }

        const uint32_t dirSectors = (dirSizeBytes + kUserSectorSize - 1u) / kUserSectorSize;
        std::vector<uint8_t> dirBuf(static_cast<size_t>(dirSectors) * kUserSectorSize);
        for (uint32_t s = 0; s < dirSectors; ++s)
        {
            if (!readRawUserSectorLocked(dirLbn + s, dirBuf.data() + static_cast<size_t>(s) * kUserSectorSize))
            {
                return false;
            }
        }

        size_t pos = 0;
        const size_t limit = std::min<size_t>(dirSizeBytes, dirBuf.size());
        while (pos < limit)
        {
            const uint8_t recLen = dirBuf[pos];
            if (recLen == 0u)
            {
                // ECMA-119：记录长度为 0 表示当前扇区剩余字节为填充，跳到下一 2048B 扇区起点
                const size_t nextSector = ((pos / kUserSectorSize) + 1u) * kUserSectorSize;
                if (nextSector >= limit)
                {
                    break;
                }
                pos = nextSector;
                continue;
            }

            if (recLen < 33u || pos + recLen > limit)
            {
                break;
            }

            const uint8_t *rec = dirBuf.data() + pos;
            const uint32_t extentLbn = readLe32(rec + 2);
            const uint32_t dataLen = readLe32(rec + 10);
            const uint8_t flags = rec[25];
            const uint8_t nameLen = rec[32];

            if (33u + nameLen <= recLen && nameLen > 0u)
            {
                const bool isDot = (nameLen == 1u && (rec[33] == 0x00u || rec[33] == 0x01u));
                if (!isDot)
                {
                    std::string rawName(reinterpret_cast<const char *>(rec + 33), nameLen);
                    std::string fullPath = prefix.empty() ? rawName : (prefix + "/" + rawName);
                    std::string normPath = normalizeIsoPath(fullPath);

                    if (!normPath.empty())
                    {
                        IsoFileEntry entry{};
                        entry.normalizedPath = normPath;
                        entry.rawName = rawName;
                        entry.lbn = extentLbn;
                        entry.sizeBytes = dataLen;
                        entry.sectors = (dataLen + kUserSectorSize - 1u) / kUserSectorSize;
                        entry.flags = flags;
                        m_entriesByPath[normPath] = entry;

                        if ((flags & 0x02u) != 0u && extentLbn != dirLbn)
                        {
                            indexDirectoryRecursiveLocked(extentLbn, dataLen, normPath, depth + 1u);
                        }
                    }
                }
            }

            pos += recLen;
        }
        return true;
    }

    bool IsoDisc::searchFile(std::string_view guestPath, IsoFileEntry &outEntry) const
    {
        const std::string key = normalizeIsoPath(guestPath);
        if (key.empty())
        {
            return false;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_mounted)
        {
            return false;
        }

        const auto it = m_entriesByPath.find(key);
        if (it == m_entriesByPath.end())
        {
            return false;
        }
        outEntry = it->second;
        return true;
    }

    bool IsoDisc::isValidLbn(uint32_t lbn) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_mounted && lbn < m_info.totalSectors;
    }

    bool IsoDisc::readSectors(uint32_t lbn, uint32_t sectorCount, uint8_t *dst, size_t dstBytes) const
    {
        if (dst == nullptr || sectorCount == 0u || dstBytes == 0u)
        {
            return true;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_mounted || lbn >= m_info.totalSectors)
        {
            return false;
        }

        // 逐扇区解包拷贝到 RDRAM，自动兼容 2048B 与 2352B 镜像，并在尾部不足整扇区时裁剪
        std::array<uint8_t, kUserSectorSize> scratch{};
        size_t written = 0;
        for (uint32_t i = 0; i < sectorCount && written < dstBytes; ++i)
        {
            const uint32_t curLbn = lbn + i;
            if (curLbn >= m_info.totalSectors)
            {
                // 超出镜像尾部的剩余字节零填充，避免留脏数据
                std::memset(dst + written, 0, dstBytes - written);
                return false;
            }
            if (!readRawUserSectorLocked(curLbn, scratch.data()))
            {
                return false;
            }
            const size_t chunk = std::min<size_t>(kUserSectorSize, dstBytes - written);
            std::memcpy(dst + written, scratch.data(), chunk);
            written += chunk;
        }
        return true;
    }

    bool IsoDisc::fillToc(uint8_t *toc1024) const
    {
        if (toc1024 == nullptr)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_mounted)
        {
            return false;
        }

        std::memset(toc1024, 0, 1024);
        // 计算 Lead-Out MSF（LSN + 150 pregap，75 扇区/秒）
        const uint32_t leadOut = m_info.totalSectors + 150u;
        const uint32_t minutes = leadOut / (60u * 75u);
        const uint32_t seconds = (leadOut / 75u) % 60u;
        const uint32_t frames = leadOut % 75u;

        // 标准 PS2 CD/DVD TOC 头部项（A0 首轨=1, A1 末轨=1, A2 Lead-Out MSF）
        // Entry 0 (A0): first track = 1, disc type
        toc1024[0] = 0x41u;
        toc1024[2] = 0xA0u;
        toc1024[7] = 0x01u;
        toc1024[8] = m_info.isDvd ? 0x00u : 0x20u;
        // Entry 1 (A1): last track = 1
        toc1024[10] = 0x41u;
        toc1024[12] = 0xA1u;
        toc1024[17] = 0x01u;
        // Entry 2 (A2): lead-out MSF (BCD)
        toc1024[20] = 0x41u;
        toc1024[22] = 0xA2u;
        toc1024[27] = toBcdByte(minutes);
        toc1024[28] = toBcdByte(seconds);
        toc1024[29] = toBcdByte(frames);
        // Entry 3 (Track 1): start at 00:02:00
        toc1024[30] = 0x41u;
        toc1024[32] = 0x01u;
        toc1024[37] = 0x00u;
        toc1024[38] = 0x02u;
        toc1024[39] = 0x00u;
        return true;
    }

} // namespace ps2_stubs
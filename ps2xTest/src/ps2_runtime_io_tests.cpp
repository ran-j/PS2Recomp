#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "ps2_iop_host.h"
#include "../../ps2xIOP/src/emulator/services/iop_module_loader.h"
#include <sstream>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <chrono>

using namespace ps2_syscalls;

namespace
{
    // Guest memory address ranges for test data
    constexpr uint32_t GUEST_STRING_AREA_START = 0x1000;
    constexpr uint32_t GUEST_BUFFER_AREA_START = 0x2000;
    constexpr uint32_t GUEST_STACK_AREA_START = 0x6000;
    constexpr uint32_t GUEST_MC_SYNC_CMD_ADDR = GUEST_BUFFER_AREA_START + 0x1C00;
    constexpr uint32_t GUEST_MC_SYNC_RESULT_ADDR = GUEST_BUFFER_AREA_START + 0x1C04;
    constexpr uint32_t GUEST_MC_TABLE_ADDR = GUEST_BUFFER_AREA_START + 0x2000;
    
    // Common file I/O flag combinations
    constexpr uint32_t PS2_FIO_WRITE_CREATE_TRUNC = 
        PS2_FIO_O_WRONLY | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC;

    struct SceMcStDateTime
    {
        uint8_t resv2;
        uint8_t sec;
        uint8_t min;
        uint8_t hour;
        uint8_t day;
        uint8_t month;
        uint16_t year;
    };

    struct SceMcTblGetDir
    {
        SceMcStDateTime create;
        SceMcStDateTime modify;
        uint32_t fileSizeByte;
        uint16_t attrFile;
        uint16_t reserve1;
        uint32_t reserve2;
        uint32_t pdaAplNo;
        char entryName[32];
    };

    static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");

    struct GuestIoStat
    {
        uint32_t mode;
        uint32_t attr;
        uint32_t size;
        uint8_t ctime[8];
        uint8_t atime[8];
        uint8_t mtime[8];
        uint32_t hisize;
    };

    static_assert(sizeof(GuestIoStat) == 40u);

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context *ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(ctx, reg));
    }

    void writeGuestString(uint8_t *rdram, uint32_t addr, const std::string &value)
    {
        std::memcpy(rdram + addr, value.c_str(), value.size() + 1);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    int32_t readGuestS32(const uint8_t *rdram, uint32_t addr)
    {
        int32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    void clearContext(R5900Context &ctx)
    {
        std::memset(&ctx, 0, sizeof(ctx));
    }

    int32_t syncMc(std::vector<uint8_t> &rdram, int32_t *cmdOut = nullptr)
    {
        R5900Context syncCtx{};
        setRegU32(syncCtx, 4, 0u);
        setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
        setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
        ps2_stubs::sceMcSync(rdram.data(), &syncCtx, nullptr);

        if (cmdOut)
        {
            *cmdOut = readGuestS32(rdram.data(), GUEST_MC_SYNC_CMD_ADDR);
        }
        return readGuestS32(rdram.data(), GUEST_MC_SYNC_RESULT_ADDR);
    }

    struct TempPaths
    {
        std::filesystem::path base;
        std::filesystem::path mcRoot;
        std::filesystem::path cdRoot;

        ~TempPaths()
        {
            std::error_code ec;
            std::filesystem::remove_all(base, ec);
        }
    };

    TempPaths makeTempPaths()
    {
        TempPaths paths;
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        paths.base = std::filesystem::temp_directory_path()
                   / ("ps2recomp-mc0-" + std::to_string(now));
        paths.mcRoot = paths.base / "mcroot";
        paths.cdRoot = paths.base / "cdroot";
        std::filesystem::create_directories(paths.mcRoot);
        std::filesystem::create_directories(paths.cdRoot);
        return paths;
    }

    struct TestContext
    {
        TempPaths paths;
        std::vector<uint8_t> rdram;
        R5900Context ctx;
        PS2Runtime runtime;

        TestContext() : paths(makeTempPaths()), rdram(PS2_RAM_SIZE, 0)
        {
            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = paths.cdRoot;
            ioPaths.hostRoot = paths.cdRoot;
            ioPaths.cdRoot = paths.cdRoot;
            ioPaths.mcRoot = paths.mcRoot;
            PS2Runtime::setIoPaths(ioPaths);
        }
    };

    // Paths a game can hand the runtime that point outside its folders.
    // `outside` is a real folder beside the roots, so a path that is followed shows.
    struct EscapeFixture
    {
        TestContext test;
        std::filesystem::path outside;
        // A folder under the disc root, which a network path used to name. The
        // .invalid host name never resolves, so no test run reaches the network.
        std::filesystem::path shared;

        EscapeFixture()
            : outside(test.paths.base / "outside"), shared(test.paths.cdRoot / "nohost.invalid" / "share")
        {
            std::filesystem::create_directories(outside / "empty");
            std::filesystem::create_directories(shared / "empty");
            std::ofstream(outside / "keep.txt") << "keep";
            std::ofstream(shared / "keep.txt") << "keep";
        }

        // Each spelling a game could use to reach `leaf` outside its folders.
        std::vector<std::string> escapes(const std::string &leaf) const
        {
            const std::string forward = (outside / leaf).generic_string();
            std::string backward = forward;
            std::replace(backward.begin(), backward.end(), '/', '\\');
            const std::string name = outside.root_name().string();
            const std::string drive = name.empty() ? std::string("C:") : name;
            return {forward, backward, drive + leaf, "host:" + drive + leaf,
                    "//nohost.invalid/share/" + leaf, "\\\\nohost.invalid\\share\\" + leaf,
                    "host:../outside/" + leaf, "cdrom0:\\..\\outside\\" + leaf, "../outside/" + leaf};
        }
    };

    int32_t callWithPath(TestContext &test, void (*call)(uint8_t *, R5900Context *, PS2Runtime *),
                         const std::string &path, uint32_t a1 = 0u)
    {
        writeGuestString(test.rdram.data(), GUEST_STRING_AREA_START, path);
        clearContext(test.ctx);
        setRegU32(test.ctx, 4, GUEST_STRING_AREA_START);
        setRegU32(test.ctx, 5, a1);
        call(test.rdram.data(), &test.ctx, &test.runtime);
        return getRegS32(&test.ctx, 2);
    }

    constexpr uint32_t ESCAPE_ELF_VADDR = 0x00200000u;

    // A 32-bit MIPS executable with one loadable segment: jr ra; nop.
    void writeTinyElf(const std::filesystem::path &path)
    {
        std::vector<uint8_t> bytes{0x7F, 'E', 'L', 'F', 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        const auto u16 = [&](uint32_t v)
        {
            bytes.push_back(static_cast<uint8_t>(v));
            bytes.push_back(static_cast<uint8_t>(v >> 8));
        };
        const auto u32 = [&](uint32_t v)
        {
            u16(v);
            u16(v >> 16);
        };
        u16(2);  // ET_EXEC
        u16(8);  // EM_MIPS
        u32(1);  // version
        u32(ESCAPE_ELF_VADDR);
        u32(52); // program headers follow this one
        u32(0);  // no section headers
        u32(0);  // flags
        u16(52);
        u16(32);
        u16(1);
        u16(40);
        u16(0);
        u16(0);
        u32(1);  // PT_LOAD
        u32(84); // its bytes follow this header
        u32(ESCAPE_ELF_VADDR);
        u32(ESCAPE_ELF_VADDR);
        u32(8); // file size
        u32(8); // memory size
        u32(5); // read, execute
        u32(4);
        u32(0x03E00008u);
        u32(0u);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
}

void register_ps2_runtime_io_tests()
{
    MiniTest::Case("PS2RuntimeIO", [](TestCase &tc)
    {
#if AGRESSIVE_LOGS
        tc.Run("Generated-function call tracing is opt-in", [](TestCase &t)
        {
            if (std::getenv("PS2X_TRACE_CALLS") != nullptr)
                return;
            t.IsFalse(ps2_log::trace_calls_enabled(), "call tracing must stay off without PS2X_TRACE_CALLS");
            const int before = ps2_log::depth();
            {
                PS_LOG_ENTRY("trace_probe");
                t.Equals(ps2_log::depth(), before, "a disabled trace must not track call depth");
            }
            t.Equals(ps2_log::depth(), before, "a disabled trace must not unwind call depth");
        });
#endif

        tc.Run("libc fseek sign-extends negative guest offsets", [](TestCase &t)
        {
            TestContext test;
            const auto path = test.paths.cdRoot / "seek.bin"; // the fixture's host root
            std::ofstream(path, std::ios::binary) << "ABCD";
            auto *ram = test.rdram.data();
            auto &ctx = test.ctx;
            writeGuestString(ram, GUEST_STRING_AREA_START, "host:seek.bin");
            writeGuestString(ram, GUEST_BUFFER_AREA_START, "rb");
            setRegU32(ctx, 4, GUEST_STRING_AREA_START);
            setRegU32(ctx, 5, GUEST_BUFFER_AREA_START);
            ps2_stubs::fopen(ram, &ctx, &test.runtime);
            const uint32_t handle = getRegU32(&ctx, 2);
            if (!handle)
            {
                t.Fail("fopen should open the test file");
                return;
            }

            setRegU32(ctx, 4, handle);
            setRegU32(ctx, 5, 0xFFFFFFFFu); // Guest long: -1
            setRegU32(ctx, 6, PS2_FIO_SEEK_END);
            ps2_stubs::fseek(ram, &ctx, &test.runtime);
            t.Equals(getRegS32(&ctx, 2), 0, "fseek should succeed");

            // Seeking past EOF may also succeed, so check the byte at the new position.
            setRegU32(ctx, 4, GUEST_BUFFER_AREA_START);
            setRegU32(ctx, 5, 1u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, handle);
            ps2_stubs::fread(ram, &ctx, &test.runtime);
            t.Equals(getRegU32(&ctx, 2), 1u, "fread should read one byte, not hit EOF");
            t.Equals(ram[GUEST_BUFFER_AREA_START], 'D', "fseek(-1, SEEK_END) should land on the last byte");

            setRegU32(ctx, 4, handle);
            ps2_stubs::fclose(ram, &ctx, &test.runtime);
        });

        tc.Run("ROM0 ROMVER is exposed as the 14-byte firmware pseudo-file", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr char kExpectedRomVersion[] = "0200AC20040614";
            static_assert(sizeof(kExpectedRomVersion) - 1u == 14u);

            writeGuestString(test.rdram.data(), kPathAddr, "rom0:ROMVER");
            std::memset(test.rdram.data() + kBufferAddr, 0xA5, 16u);
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should recognize rom0:ROMVER without a host file");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 14u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 14, "fioRead should return the complete ROMVER payload");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr,
                                 kExpectedRomVersion,
                                 sizeof(kExpectedRomVersion) - 1u) == 0,
                     "ROMVER should use the normal consumer-console format");
            t.Equals(static_cast<uint32_t>(test.rdram[kBufferAddr + 14u]), 0xA5u,
                     "ROMVER reads must not append a terminator");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "fioClose should release the ROMVER descriptor");
        });

        tc.Run("ROM0 profiles can extend and override files without a BIOS", [](TestCase &t)
        {
            PS2RomProfile profile;
            profile.id = "runtime-io-test";
            profile.provider = "test-extension";
            profile.matcher.elfName = "rom_profile_test.elf";
            profile.files["CONFIG"] = {'p', 'r', 'o', 'f', 'i', 'l', 'e'};
            profile.files["ROMVER"] = {'9', '9', '9', '9', 'T', '2', '0', '2', '6', '0', '8', '2', '4', 'X'};
            PS2RomDevice::registerProfile(std::move(profile));

            TestContext test;
            std::string error;
            t.IsTrue(test.runtime.romDevice().configure({"rom_profile_test.elf", 0u, 0u}, &error),
                     "a uniquely matched ROM0 profile should configure");
            t.Equals(std::string(test.runtime.romDevice().activeProvider()), std::string("test-extension"),
                     "the selected ROM0 profile should expose its provider");

            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            writeGuestString(test.rdram.data(), kPathAddr, "rom0:CONFIG");
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "a profile-provided ROM0 file should open through normal FileIO");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 7u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 7, "profile-provided ROM0 bytes should be readable");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr, "profile", 7u) == 0,
                     "ROM0 profile contents should reach the guest unchanged");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("ROM0 uses VFS stat and per-runtime descriptors", [](TestCase &t)
        {
            TestContext owner;
            TestContext other;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr uint32_t kStatAddr = GUEST_BUFFER_AREA_START + 0x100u;
            writeGuestString(owner.rdram.data(), kPathAddr, "rom0:ROMVER");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(owner.rdram.data(), &owner.ctx, &owner.runtime);
            const int32_t fd = getRegS32(&owner.ctx, 2);
            t.IsTrue(fd >= 3, "ROM0 should return a normal VFS descriptor");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(owner.ctx, 5, kBufferAddr);
            setRegU32(owner.ctx, 6, 4u);
            fioRead(owner.rdram.data(), &owner.ctx, &other.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), -1,
                     "a descriptor must not leak into a different runtime instance");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, kStatAddr);
            fioGetstat(owner.rdram.data(), &owner.ctx, &owner.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), 0, "fioGetstat should see ROM0 virtual files");
            GuestIoStat stat{};
            std::memcpy(&stat, owner.rdram.data() + kStatAddr, sizeof(stat));
            t.Equals(stat.size, 14u, "ROMVER stat should report its exact payload size");
            t.Equals(stat.mode & 0x38u, 0x10u, "ROMVER should be reported as an ioman regular file");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(owner.rdram.data(), &owner.ctx, &owner.runtime);
        });

        tc.Run("mc0 directory creation", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);

            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t result = getRegS32(&test.ctx, 2);
            t.IsTrue(result >= 0, "fioMkdir should succeed for mc0: directory");

            const std::filesystem::path expected = test.paths.mcRoot / "SAVEDATA";
            t.IsTrue(std::filesystem::exists(expected), 
                "Directory should exist under mcRoot");
            t.IsTrue(std::filesystem::is_directory(expected), 
                "Created path should be a directory");
        });

        tc.Run("mc0 file write operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory first
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: open file for writing
            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should return valid file descriptor");

            // Write payload
            const std::string payload = "hello mc0";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t bytesWritten = getRegS32(&test.ctx, 2);
            t.Equals(bytesWritten, static_cast<int32_t>(payload.size()), 
                "fioWrite should write all bytes");

            // Close file
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t closeResult = getRegS32(&test.ctx, 2);
            t.IsTrue(closeResult >= 0, "fioClose should succeed");

            // Verify on host filesystem
            const std::filesystem::path expectedPath = 
                test.paths.mcRoot / "SAVEDATA" / "test.txt";
            t.IsTrue(std::filesystem::exists(expectedPath), 
                "File should exist under mcRoot");

            std::ifstream in(expectedPath, std::ios::binary);
            std::string readback(
                (std::istreambuf_iterator<char>(in)), 
                std::istreambuf_iterator<char>());
            t.Equals(readback, payload, "File content should match written payload");
        });

        tc.Run("mc0 file read operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory and write file
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Write data
            const std::string payload = "hello mc0 read test";
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            int32_t fd = getRegS32(&test.ctx, 2);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: read back via fioRead
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen for reading should succeed");

            // Read into different buffer area
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x1000;
            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);

            const int32_t bytesRead = getRegS32(&test.ctx, 2);
            t.Equals(bytesRead, static_cast<int32_t>(payload.size()), 
                "fioRead should read all bytes");

            std::string readback(
                reinterpret_cast<const char*>(test.rdram.data() + readBufAddr),
                payload.size()
            );
            t.Equals(readback, payload, "fioRead content should match original");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("mc0 paths isolated from cdRoot", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/ISOLATED";
            const std::string filePath = "mc0:/ISOLATED/test.txt";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Create directory and file on mc0:
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);

            const std::string payload = "isolation test";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Verify isolation
            const std::filesystem::path expectedMc = 
                test.paths.mcRoot / "ISOLATED" / "test.txt";
            const std::filesystem::path unexpectedCd = 
                test.paths.cdRoot / "ISOLATED" / "test.txt";

            t.IsTrue(std::filesystem::exists(expectedMc), 
                "mc0: file should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(unexpectedCd), 
                "mc0: file should NOT exist under cdRoot");

            // Verify mcRoot directory structure
            t.IsTrue(std::filesystem::exists(test.paths.mcRoot / "ISOLATED"), 
                "mc0: directory should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(test.paths.cdRoot / "ISOLATED"), 
                "mc0: directory should NOT exist under cdRoot");
        });

        tc.Run("sceMc open write read and close roundtrip through sync", [](TestCase &t)
        {
            TestContext test;

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500;
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START + 0x300;
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x500;
            const std::string payload = "libmc roundtrip";

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/test.bin");
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcMkdir should dispatch successfully");

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should finish successfully");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_O_RDWR | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcOpen should dispatch successfully");

            const int32_t fd = syncMc(test.rdram, &cmd);
            t.IsTrue(fd > 0, "sceMcOpen should produce a positive descriptor in sceMcSync");
            t.Equals(cmd, 0x02, "sceMcSync should report OPEN as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcWrite should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x06, "sceMcSync should report WRITE as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, PS2_FIO_SEEK_SET);
            ps2_stubs::sceMcSeek(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSeek should rewind to offset zero");
            t.Equals(cmd, 0x04, "sceMcSync should report SEEK as the last command");

            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcRead(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcRead should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x05, "sceMcSync should report READ as the last command");

            std::string readback(reinterpret_cast<const char *>(test.rdram.data() + readBufAddr), payload.size());
            t.Equals(readback, payload, "sceMcRead should fill the guest buffer with the written payload");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcClose should finish successfully");
            t.Equals(cmd, 0x03, "sceMcSync should report CLOSE as the last command");

            const std::filesystem::path hostPath = test.paths.mcRoot / "SAVEDATA" / "test.bin";
            t.IsTrue(std::filesystem::exists(hostPath), "sceMcOpen/sceMcWrite should create the host file under mcRoot");
        });

        tc.Run("sceMcGetDir includes dot entries and file metadata", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.mcRoot / "SAVEDATA");
            const std::string hostPayload = "abc123";
            {
                std::ofstream out(test.paths.mcRoot / "SAVEDATA" / "game.dat", std::ios::binary);
                out.write(hostPayload.data(), static_cast<std::streamsize>(hostPayload.size()));
            }

            const uint32_t patternAddr = GUEST_STRING_AREA_START + 0x700;
            writeGuestString(test.rdram.data(), patternAddr, "/SAVEDATA/*");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, patternAddr);
            setRegU32(test.ctx, 7, 0u);
            // EE n32 ABI: arguments 5 and 6 travel in $t0/$t1
            setRegU32(test.ctx, 8, 8u);
            setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);

            ps2_stubs::sceMcGetDir(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            const int32_t entryCount = syncMc(test.rdram, &cmd);
            t.Equals(cmd, 0x0D, "sceMcSync should report GETDIR as the last command");
            t.Equals(entryCount, 3, "sceMcGetDir should return '.', '..', and the matching file");

            const auto *entries = reinterpret_cast<const SceMcTblGetDir *>(test.rdram.data() + GUEST_MC_TABLE_ADDR);
            t.Equals(std::string(entries[0].entryName), std::string("."), "sceMcGetDir should return '.' first");
            t.Equals(std::string(entries[1].entryName), std::string(".."), "sceMcGetDir should return '..' second");
            t.Equals(std::string(entries[2].entryName), std::string("game.dat"), "sceMcGetDir should include the matching file entry");
            t.Equals(entries[2].fileSizeByte, static_cast<uint32_t>(hostPayload.size()),
                     "sceMcGetDir should report the host file size");
            t.IsTrue((entries[2].attrFile & 0x0080u) != 0u,
                     "sceMcGetDir file entries should carry the closed-file attribute");
        });

        tc.Run("sceMcGetInfo reports formatted and unformatted states", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t typeAddr = GUEST_BUFFER_AREA_START + 0x900;
            constexpr uint32_t freeAddr = GUEST_BUFFER_AREA_START + 0x904;
            constexpr uint32_t formatAddr = GUEST_BUFFER_AREA_START + 0x908;

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            // EE n32 ABI: the fifth argument travels in $t0
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "formatted cards should report success through sceMcSync");
            t.Equals(cmd, 0x01, "sceMcSync should report GETINFO as the last command");
            t.Equals(readGuestS32(test.rdram.data(), typeAddr), 2, "sceMcGetInfo should report a PS2 memory card");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 1, "sceMcGetInfo should report a formatted card");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            ps2_stubs::sceMcUnformat(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcUnformat should complete successfully");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(syncMc(test.rdram, &cmd), -2, "unformatted cards should report sceMcResNoFormat through sceMcSync");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 0, "sceMcGetInfo should report an unformatted card after sceMcUnformat");
        });

        tc.Run("sceMcEnd resets libmc state so sync reports no active command", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t dirAddr = GUEST_STRING_AREA_START + 0xB00;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcInit should succeed");

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should complete before teardown");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR before teardown");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcEnd should succeed");

            // libmc semantics: with no async command pending, sceMcSync returns -1
            // and leaves the cmd/result out-parameters untouched.
            R5900Context syncCtx{};
            setRegU32(syncCtx, 4, 0u);
            setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
            setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
            ps2_stubs::sceMcSync(test.rdram.data(), &syncCtx, nullptr);
            t.Equals(getRegS32(&syncCtx, 2), -1,
                     "sceMcSync after sceMcEnd should report that no command is active");
        });

        tc.Run("sceIoctl cmd1 updates wait flag state", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t statusAddr = GUEST_BUFFER_AREA_START + 0x1800;
            const uint32_t busy = 1u;
            std::memcpy(test.rdram.data() + statusAddr, &busy, sizeof(busy));

            setRegU32(test.ctx, 4, 3u);          // fd
            setRegU32(test.ctx, 5, 1u);          // cmd
            setRegU32(test.ctx, 6, statusAddr);  // arg

            ps2_stubs::sceIoctl(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 0, "sceIoctl cmd1 should return success");

            uint32_t state = 0xFFFFFFFFu;
            std::memcpy(&state, test.rdram.data() + statusAddr, sizeof(state));
            t.Equals(state, 0u, "sceIoctl cmd1 should clear wait state from busy to ready");
        });

        tc.Run("sceCdSearchFile resolves movie filenames with zero-padded host leaf", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "movie");
            {
                std::ofstream out(test.paths.cdRoot / "movie" / "mv_016.pss", std::ios::binary);
                const std::string payload = "pss";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1A00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xA00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MOVIE\\MV_16.PSS;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdSearchFile should resolve the extracted movie file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 3u,
                     "sceCdSearchFile should report the host file size");
            t.IsTrue(readGuestU32(test.rdram.data(), fileAddr + 0) >= 0x00100000u,
                     "sceCdSearchFile should assign a pseudo LSN for the resolved host file");
        });

        tc.Run("sceCdLayerSearchFile resolves host files regardless of layer", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "modules");
            {
                std::ofstream out(test.paths.cdRoot / "modules" / "ioprp310.img", std::ios::binary);
                const std::string payload = "romdir";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1B00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xB00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MODULES\\IOPRP310.IMG;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            setRegU32(test.ctx, 6, 1u); // second layer
            ps2_stubs::sceCdLayerSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdLayerSearchFile should resolve the extracted file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 6u,
                     "sceCdLayerSearchFile should report the host file size");
        });

        tc.Run("sceCdRead reads from explicit cdImage path", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t kSectorSize = 2048u;
            constexpr uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x1C80;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "cd-image";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);

                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()),
                          static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, bufAddr);
            ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRead should succeed when cdImage is configured");
            t.Equals(std::memcmp(test.rdram.data() + bufAddr, "cd-image", 8), 0,
                     "sceCdRead should copy sector data from the configured image");
        });

        tc.Run("sceCdReadIOPm writes sectors into IOP RAM and leaves EE RAM alone", [](TestCase &t)
        {
            TestContext test;
            PS2Runtime runtime;

            constexpr uint32_t kSectorSize = 2048u;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "iop-read";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);
                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()), static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            const uint32_t iopBuffer = runtime.allocateIopMemory(kSectorSize, 64u);
            t.IsTrue(iopBuffer != 0u, "the test needs an IOP buffer");
            std::memset(test.rdram.data() + iopBuffer, 0x5A, 8u);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, iopBuffer);
            ps2_stubs::sceCdReadIOPm(test.rdram.data(), &test.ctx, &runtime);

            char iopBytes[8] = {};
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdReadIOPm should accept the read");
            t.IsTrue(runtime.readIopMemory(iopBuffer, iopBytes, sizeof(iopBytes)) &&
                         std::memcmp(iopBytes, "iop-read", 8) == 0,
                     "sceCdReadIOPm should copy sector data into IOP RAM");
            t.Equals(test.rdram[iopBuffer], static_cast<uint8_t>(0x5Au),
                     "sceCdReadIOPm must not write the IOP address into EE RAM");
        });

        tc.Run("a game's open, create, remove, mkdir and rmdir stay inside its folders", [](TestCase &t)
        {
            EscapeFixture f;
            for (const std::string &path : f.escapes("keep.txt"))
            {
                const int32_t fd = callWithPath(f.test, fioOpen, path, PS2_FIO_O_RDONLY);
                t.IsTrue(fd < 0, "open refuses " + path);
                if (fd >= 0)
                    (void)f.test.runtime.vfs().close(fd);
                callWithPath(f.test, fioRemove, path);
            }
            t.IsTrue(std::filesystem::exists(f.outside / "keep.txt"), "remove leaves a file outside");
            t.IsTrue(std::filesystem::exists(f.shared / "keep.txt"), "remove refuses a network path");

            for (const std::string &path : f.escapes("new.txt"))
            {
                const int32_t fd = callWithPath(f.test, fioOpen, path, PS2_FIO_WRITE_CREATE_TRUNC);
                t.IsTrue(fd < 0, "create refuses " + path);
                if (fd >= 0)
                    (void)f.test.runtime.vfs().close(fd);
            }
            t.IsFalse(std::filesystem::exists(f.outside / "new.txt"), "nothing is created outside");
            t.IsFalse(std::filesystem::exists(f.shared / "new.txt"), "nothing is created by a network path");

            for (const std::string &path : f.escapes("made"))
                t.IsTrue(callWithPath(f.test, fioMkdir, path) < 0, "mkdir refuses " + path);
            t.IsFalse(std::filesystem::exists(f.outside / "made"), "no folder is made outside");
            t.IsFalse(std::filesystem::exists(f.shared / "made"), "no folder is made by a network path");

            for (const std::string &path : f.escapes("empty"))
                t.IsTrue(callWithPath(f.test, fioRmdir, path) < 0, "rmdir refuses " + path);
            t.IsTrue(std::filesystem::exists(f.outside / "empty"), "rmdir leaves a folder outside");
            t.IsTrue(std::filesystem::exists(f.shared / "empty"), "rmdir refuses a network path");

            const int32_t inside = callWithPath(f.test, fioOpen, "cdrom0:\\nohost.invalid\\share\\keep.txt", PS2_FIO_O_RDONLY);
            t.IsTrue(inside >= 0, "a path inside the disc folder still opens");
            if (inside >= 0)
                (void)f.test.runtime.vfs().close(inside);
        });

        tc.Run("a game's program load stays inside its folders", [](TestCase &t)
        {
            EscapeFixture f;
            writeTinyElf(f.outside / "keep.elf");
            writeTinyElf(f.shared / "keep.elf");
            writeTinyElf(f.test.paths.cdRoot / "keep.elf");
            for (const std::string &path : f.escapes("keep.elf"))
            {
                writeGuestU32(f.test.rdram.data(), ESCAPE_ELF_VADDR, 0u);
                t.IsTrue(callWithPath(f.test, sceSifLoadElf, path) < 0, "load refuses " + path);
                t.Equals(readGuestU32(f.test.rdram.data(), ESCAPE_ELF_VADDR), 0u, "and loads nothing from " + path);
            }

            t.Equals(callWithPath(f.test, sceSifLoadElf, "cdrom0:\\keep.elf"), 0, "a program inside still loads");
            t.Equals(readGuestU32(f.test.rdram.data(), ESCAPE_ELF_VADDR), 0x03E00008u, "into guest memory");
        });

        tc.Run("a game's C library fopen stays inside its folders", [](TestCase &t)
        {
            EscapeFixture f;
            constexpr uint32_t kModeAddr = GUEST_BUFFER_AREA_START;
            const auto closeIfOpen = [&](int32_t handle)
            {
                if (handle == 0)
                    return;
                clearContext(f.test.ctx);
                setRegU32(f.test.ctx, 4, static_cast<uint32_t>(handle));
                ps2_stubs::fclose(f.test.rdram.data(), &f.test.ctx, &f.test.runtime);
            };
            const auto openAll = [&](const std::string &leaf, const char *mode)
            {
                writeGuestString(f.test.rdram.data(), kModeAddr, mode);
                for (const std::string &path : f.escapes(leaf))
                {
                    const int32_t handle = callWithPath(f.test, ps2_stubs::fopen, path, kModeAddr);
                    t.Equals(handle, 0, std::string("fopen ") + mode + " refuses " + path);
                    closeIfOpen(handle);
                }
            };
            openAll("keep.txt", "r");
            openAll("new.txt", "w");
            t.IsFalse(std::filesystem::exists(f.outside / "new.txt"), "nothing is created outside");

            writeGuestString(f.test.rdram.data(), kModeAddr, "r");
            const int32_t inside = callWithPath(f.test, ps2_stubs::fopen, "host:nohost.invalid/share/keep.txt", kModeAddr);
            t.IsTrue(inside != 0, "a path inside the host folder still opens");
            closeIfOpen(inside);
        });

        tc.Run("the disc calls refuse .. out of the disc folder", [](TestCase &t)
        {
            EscapeFixture f;
            constexpr uint32_t kFileAddr = GUEST_BUFFER_AREA_START + 0x100;
            for (const std::string path : {"cdrom0:\\..\\outside\\keep.txt", "\\..\\outside\\keep.txt"})
            {
                writeGuestString(f.test.rdram.data(), GUEST_STRING_AREA_START, path);
                clearContext(f.test.ctx);
                setRegU32(f.test.ctx, 4, kFileAddr);
                setRegU32(f.test.ctx, 5, GUEST_STRING_AREA_START);
                ps2_stubs::sceCdSearchFile(f.test.rdram.data(), &f.test.ctx, nullptr);
                t.Equals(getRegS32(&f.test.ctx, 2), 0, "sceCdSearchFile refuses " + path);
            }
        });

        tc.Run("an IOP module load never takes the game's string as a PC path", [](TestCase &t)
        {
            EscapeFixture f;
            PS2IopHostAdapter host(f.test.runtime);
            std::vector<uint8_t> bytes;
            for (const std::string &path : f.escapes("keep.txt"))
            {
                bytes.clear();
                t.IsFalse(ps2x::iop::detail::IopModuleLoader::readWholeHostFile(host, path, bytes),
                          "the module load refuses " + path);
                t.IsTrue(bytes.empty(), "and reads nothing from " + path);
            }
            t.IsTrue(ps2x::iop::detail::IopModuleLoader::readWholeHostFile(
                         host, "cdrom0:\\nohost.invalid\\share\\keep.txt", bytes),
                     "a path inside the disc folder still loads");
        });

        tc.Run("a refused path is logged once", [](TestCase &t)
        {
            TestContext test;
            std::ostringstream captured;
            std::streambuf *const previous = std::cerr.rdbuf(captured.rdbuf());
            callWithPath(test, fioOpen, "host:../logged-once", PS2_FIO_O_RDONLY);
            callWithPath(test, fioOpen, "host:../logged-once", PS2_FIO_O_RDONLY);
            std::cerr.rdbuf(previous);

            const std::string log = captured.str();
            const std::string line = "[ps2x:path-refused] path=\"host:../logged-once\"";
            const size_t first = log.find(line);
            t.IsTrue(first != std::string::npos, "the refusal is in the log");
            t.IsTrue(first != std::string::npos && log.find(line, first + 1u) == std::string::npos, "only once");
        });

        tc.Run("memory card calls stay inside the card folder", [](TestCase &t)
        {
            TestContext test;
            const std::filesystem::path card = test.paths.mcRoot;
            const std::filesystem::path outside = test.paths.base / "outside";
            const std::filesystem::path shared = card / "nohost.invalid" / "share";
            for (const std::filesystem::path &folder : {outside, card, shared})
            {
                std::filesystem::create_directories(folder / "sub");
                std::ofstream(folder / "keep.txt") << "keep";
            }
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, &test.runtime);

            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kNewPathAddr = GUEST_STRING_AREA_START + 0x400;
            constexpr uint32_t kCurrentDirAddr = GUEST_BUFFER_AREA_START;
            constexpr int32_t kNoEntry = -4; // sceMcResNoEntry
            const auto mc = [&](void (*call)(uint8_t *, R5900Context *, PS2Runtime *),
                                const std::string &path, uint32_t a3 = 0u)
            {
                writeGuestString(test.rdram.data(), kPathAddr, path);
                clearContext(test.ctx);
                setRegU32(test.ctx, 6, kPathAddr);
                setRegU32(test.ctx, 7, a3);
                setRegU32(test.ctx, 8, 16u);
                setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);
                call(test.rdram.data(), &test.ctx, &test.runtime);
                return syncMc(test.rdram);
            };
            const auto closeIfOpen = [&](int32_t fd)
            {
                if (fd < 0)
                    return;
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
                ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, &test.runtime);
                (void)syncMc(test.rdram);
            };
            // A full PC path, a climb above the card's root, and a network path.
            const auto escapes = [&](const std::string &leaf) -> std::vector<std::string>
            {
                return {"mc0:/" + (outside / leaf).generic_string(), "mc0:/../" + leaf,
                        "//nohost.invalid/share/" + leaf};
            };

            for (const std::string &path : escapes("keep.txt"))
            {
                const int32_t fd = mc(ps2_stubs::sceMcOpen, path, PS2_FIO_O_RDONLY);
                t.Equals(fd, kNoEntry, "open refuses " + path);
                closeIfOpen(fd);
                t.Equals(mc(ps2_stubs::sceMcSetFileInfo, path), kNoEntry, "set file info refuses " + path);
                t.Equals(mc(ps2_stubs::sceMcDelete, path), kNoEntry, "delete refuses " + path);
            }
            for (const std::string &path : escapes("new.txt"))
            {
                const int32_t fd = mc(ps2_stubs::sceMcOpen, path, PS2_FIO_O_CREAT | PS2_FIO_O_WRONLY);
                t.Equals(fd, kNoEntry, "create refuses " + path);
                closeIfOpen(fd);
            }
            for (const std::string &path : escapes("made"))
                t.Equals(mc(ps2_stubs::sceMcMkdir, path), kNoEntry, "mkdir refuses " + path);
            for (const std::string &path : escapes("*"))
                t.Equals(mc(ps2_stubs::sceMcGetDir, path), kNoEntry, "folder listing refuses " + path);
            for (const std::string &path : escapes("sub"))
                t.Equals(mc(ps2_stubs::sceMcChdir, path, kCurrentDirAddr), kNoEntry, "chdir refuses " + path);
            for (const std::string &path : escapes("moved.txt"))
            {
                writeGuestString(test.rdram.data(), kNewPathAddr, path);
                t.Equals(mc(ps2_stubs::sceMcRename, "mc0:/keep.txt", kNewPathAddr), kNoEntry,
                         "rename refuses " + path);
            }
            for (const std::filesystem::path &folder : {outside, card, shared})
            {
                t.IsTrue(std::filesystem::exists(folder / "keep.txt"), "keeps " + (folder / "keep.txt").string());
                for (const char *made : {"new.txt", "made", "moved.txt"})
                    t.IsFalse(std::filesystem::exists(folder / made), "makes no " + (folder / made).string());
            }

            t.Equals(mc(ps2_stubs::sceMcChdir, "..", kCurrentDirAddr), 0, ".. at the card's root stays there");
            const int32_t inside = mc(ps2_stubs::sceMcOpen, "mc0:/sub/../keep.txt", PS2_FIO_O_RDONLY);
            t.IsTrue(inside >= 0, ".. inside the card still works");
            closeIfOpen(inside);
        });

        tc.Run("a guest path's tail may not leave its folder", [](TestCase &t)
        {
            std::filesystem::path relative;
            for (const char *tail : {"", "a/b.txt", "a/../b", "console.txt", "a/..b", "nul_/com0"})
                t.IsTrue(ps2x::safeRelativePath(tail, relative), std::string("accepts ") + tail);
            for (const char *tail : {"..", "../x", "a/../../x", "/x", "C:/x", "C:x", "a/C:/x", "a/../C:/x",
                                     ".. /x", "a/...", "NUL", "dir/com1.txt", "aux :stream"})
                t.IsFalse(ps2x::safeRelativePath(tail, relative), std::string("refuses ") + tail);

            for (const char *path : {"//server/share/x", "\\\\server\\share\\x", "\\\\?\\C:\\x", "C:/x", "C:\\x"})
                t.IsTrue(ps2x::iop::parsePs2Path(path).device == ps2x::iop::Ps2PathDevice::NativeHost,
                         std::string("a PC path: ") + path);
        });
    });
}

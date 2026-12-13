// Focused private research adapter. Original project code, GPL-3.0-or-later.
// Reads an immutable copy only; it never opens the source card or writes media.
#include "ps2_mc_readonly.h"
#include "ps2x/iop/research_failure.h"
#include <array>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <Windows.h>
#include <bcrypt.h>
#endif

namespace ps2x::iop::detail
{
#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    namespace
    {
        std::string rawCardSha256(std::span<const uint8_t> bytes)
        {
            std::vector<uint8_t> object;
            BCRYPT_ALG_HANDLE algorithm = nullptr;BCRYPT_HASH_HANDLE state = nullptr;
            struct Release
            {
                BCRYPT_ALG_HANDLE &algorithm;BCRYPT_HASH_HANDLE &state;
                ~Release() { if (state) BCryptDestroyHash(state);if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
            } release{algorithm, state};
            DWORD objectBytes = 0u, returned = 0u;
            if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
                BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectBytes),
                                  sizeof(objectBytes), &returned, 0) < 0 || returned != sizeof(objectBytes))
                throw research::UnimplementedService("IOP MC SHA256 provider unavailable");
            object.resize(objectBytes);std::array<uint8_t, 32> digest{};
            if (BCryptCreateHash(algorithm, &state, object.data(), objectBytes, nullptr, 0, 0) < 0 ||
                BCryptHashData(state, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) < 0 ||
                BCryptFinishHash(state, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
                throw research::UnimplementedService("IOP MC SHA256 failed");
            constexpr char digits[] = "0123456789abcdef";std::string result;
            for (uint8_t byte : digest) { result.push_back(digits[byte >> 4]);result.push_back(digits[byte & 15]); }
            return result;
        }
    }
#endif

    std::vector<uint8_t> loadReadOnlyMemoryCard(const std::filesystem::path &hostRoot)
    {
        const auto fail = [](const char *why) -> void {
            throw research::UnimplementedService(std::string("IOP MC raw-readonly: ") + why);
        };
#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        namespace fs = std::filesystem;
        const auto checkedHash = [&](const char *name) {
            const char *value = std::getenv(name);
            if (!value || std::strlen(value) != 64u ||
                !std::all_of(value, value + 64, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
                fail("missing/invalid lowercase SHA256 binding");
            return std::string(value);
        };
        const auto expected = checkedHash("PS2X_RESEARCH_MC0_SHA256");
        const auto originExpected = checkedHash("PS2X_RESEARCH_MC0_ORIGIN_SHA256");
        if (!hostRoot.is_absolute() || hostRoot.filename() != "host" || hostRoot.parent_path().filename() != "sandbox")
            fail("requires the private sandbox/host mount");
        const auto sandbox = fs::canonical(hostRoot.parent_path());
        if (sandbox == sandbox.root_path() || !fs::equivalent(fs::canonical(hostRoot).parent_path(), sandbox))
            fail("invalid sandbox mount identity");
        struct File
        {
            HANDLE value = INVALID_HANDLE_VALUE;
            explicit File(HANDLE h) : value(h) {}
            ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
            File(const File &) = delete;
        };
        const auto read = [&](const fs::path &path, size_t size) {
            // Check every sandbox-relative component, then verify the opened
            // handle. Deny concurrent write/delete and original hardlinks.
            auto current = sandbox;
            for (const auto &part : path.lexically_relative(sandbox))
            {
                if (part == ".." || part == ".") fail("path escapes private sandbox");
                current /= part;
                const DWORD attributes = GetFileAttributesW(current.c_str());
                if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    fail("missing or redirected private card path");
            }
            File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            BY_HANDLE_FILE_INFORMATION info{};LARGE_INTEGER length{};
            if (file.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value, &info) ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
                info.nNumberOfLinks != 1u || !GetFileSizeEx(file.value, &length) || length.QuadPart != size)
                fail("invalid size, type, link count or read-only handle");
            std::array<wchar_t, 32768> opened{};
            const DWORD count = GetFinalPathNameByHandleW(file.value, opened.data(), static_cast<DWORD>(opened.size()), FILE_NAME_NORMALIZED);
            if (!count || count >= opened.size() || !fs::equivalent(fs::path(opened.data()), path))
                fail("opened card identity differs from sandbox copy");
            std::wstring finalName(opened.data());
            if (finalName.rfind(L"\\\\?\\", 0u) == 0u) finalName.erase(0u, 4u);
            const auto finalRelative = fs::path(finalName).lexically_relative(sandbox);
            if (finalRelative.empty() || finalRelative.is_absolute() ||
                std::any_of(finalRelative.begin(), finalRelative.end(), [](const auto &part) { return part == ".."; }))
                fail("opened card resolved outside private sandbox");
            std::vector<uint8_t> bytes(size);DWORD got = 0u;
            if (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(size), &got, nullptr) || got != size)
                fail("private card copy read failed");
            return bytes;
        };
        const auto directory = sandbox / "native_cards";
        const auto image = read(directory / "slot0.ps2", 8650752u);
        if (rawCardSha256(image) != expected) fail("image SHA256 mismatch");
        // Fixed-size receipt is canonical ASCII, emitted by prepare_mc_copy.py.
        // Its hash binds source SHA, original receipt and the actual copy tool.
        const auto origin = read(directory / "slot0.origin", 336u);
        if (rawCardSha256(origin) != originExpected) fail("copy provenance SHA256 mismatch");
        const std::string text(origin.begin(), origin.end());
        const std::string prefix = "AE3-MC-COPY-1\nbytes=8650752\nsha256=" + expected + "\nsource_sha256=" + expected + "\n";
        if (text.compare(0, prefix.size(), prefix) != 0 || text.back() != '\n')
            fail("invalid raw-copy provenance contract");
        const auto suffix = text.substr(prefix.size());
        if (suffix.size() != 157u || suffix.substr(0, 15) != "receipt_sha256=" || suffix[79] != '\n' ||
            suffix.substr(80, 12) != "tool_sha256=" ||
            !std::all_of(suffix.begin() + 15, suffix.begin() + 79, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
            !std::all_of(suffix.begin() + 92, suffix.begin() + 156, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            fail("invalid provenance receipt/tool binding");
        return image;
#else
        (void)hostRoot;
        fail("raw profile is available only in the private Windows research host");
        return {};
#endif
    }
}

// Explicit private flash test backend. Original project code, GPL-3.0-or-later.
// Runtime opens only the freshly prepared, file-ID-bound sandbox work file.
namespace ps2x::iop::detail
{
    struct WriteTestMemoryCard::Impl
    {
        std::vector<uint8_t> bytes;
#if defined(_WIN32)
        HANDLE file = INVALID_HANDLE_VALUE;
        bool deferPersistence = false;
        bool dirty = false;
        bool writeFailed = false;
        std::string originDigest;
        bool diagnostics = false;
        uint64_t writes = 0u;
        uint64_t flushes = 0u;
        ~Impl()
        {
            if (diagnostics)
                std::fprintf(stderr, "[raw8-persistence] writes=%llu flushes=%llu pending=%u rpc_batch=%u\n",
                    static_cast<unsigned long long>(writes), static_cast<unsigned long long>(flushes),
                    dirty ? 1u : 0u, deferPersistence ? 1u : 0u);
            if (file == INVALID_HANDLE_VALUE)
                return;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            std::string closedDigest;
            if (deferPersistence && writes != 0u && !dirty && !writeFailed && !originDigest.empty())
            {
                LARGE_INTEGER beginning{}, size{};
                DWORD read = 0u;
                if (GetFileSizeEx(file, &size) && size.QuadPart == static_cast<int64_t>(bytes.size()) &&
                    SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN) &&
                    ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) &&
                    read == bytes.size())
                {
                    try
                    {
                        closedDigest = rawCardSha256(bytes);
                    }
                    catch (...)
                    {
                        // Keep the work image available, without authorizing promotion.
                    }
                }
            }
            if (CloseHandle(file) && !closedDigest.empty())
                std::fprintf(stderr, "[raw8-clean] v=1 work_origin=%s sha256=%s\n",
                             originDigest.c_str(), closedDigest.c_str());
#else
            CloseHandle(file);
#endif
        }
#endif
        [[noreturn]] static void fail(const char *why)
        { throw research::UnimplementedService(std::string("IOP MC write-test: ") + why); }

        void persist()
        {
#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            if (!dirty) return;
            if (!FlushFileBuffers(file))
                fail("work-file persistence failed");
            dirty = false;
            ++flushes;
#else
            fail("private Windows profile unavailable");
#endif
        }

        void commit(uint32_t address, std::span<const uint8_t> data)
        {
#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            if (address > bytes.size() || data.size() > bytes.size() - address)
                fail("flash range outside owned work file");
            LARGE_INTEGER at{};at.QuadPart = address;DWORD written = 0u;
            if (!SetFilePointerEx(file, at, nullptr, FILE_BEGIN) ||
                !WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) ||
                written != data.size())
            {
                writeFailed = true;
                fail("work-file program/erase failed");
            }
            ++writes;
            dirty = true;
            if (!deferPersistence) persist();
            std::copy(data.begin(), data.end(), bytes.begin() + address);
#else
            (void)address;(void)data;fail("private Windows profile unavailable");
#endif
        }
    };

    WriteTestMemoryCard::WriteTestMemoryCard(const std::filesystem::path &hostRoot) : m_impl(std::make_unique<Impl>())
    {
#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        namespace fs = std::filesystem;
        const char *profile = std::getenv("PS2X_RESEARCH_MC_MEDIA");
        if (!profile || std::strcmp(profile, "write-test-raw8") != 0)
            Impl::fail("write-test profile not explicitly selected");
        const char *batched = std::getenv("PS2X_RESEARCH_MC_SYNC_RPC");
        m_impl->deferPersistence = batched && std::strcmp(batched, "1") == 0;
        const char *diagnostics = std::getenv("PS2X_RESEARCH_MC_PERSIST_DIAG");
        m_impl->diagnostics = diagnostics && std::strcmp(diagnostics, "1") == 0;
        auto ancestor = hostRoot.root_path();
        for (const auto &part : hostRoot.relative_path())
        {
            ancestor /= part;const auto attrs = GetFileAttributesW(ancestor.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
                Impl::fail("missing or redirected sandbox ancestor");
        }
        // Reuse the unchanged loader to validate the immutable seed and its
        // provenance. It is never opened for writing.
        (void)loadReadOnlyMemoryCard(hostRoot);
        const auto binding = [](const char *name) {
            const char *s = std::getenv(name);
            if (!s || std::strlen(s) != 64u || !std::all_of(s, s + 64,
                [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
                Impl::fail("missing SHA256 profile binding");
            return std::string(s);
        };
        const auto seedHash = binding("PS2X_RESEARCH_MC0_SHA256");
        const auto seedOrigin = binding("PS2X_RESEARCH_MC0_ORIGIN_SHA256");
        const auto receiptHash = binding("PS2X_RESEARCH_MC0_WORK_ORIGIN_SHA256");
        const auto sandbox = fs::canonical(hostRoot.parent_path());
        const auto directory = sandbox / "native_cards" / "write_test";
        for (const auto &part : (directory / "slot0.ps2").lexically_relative(sandbox))
        {
            if (part == ".." || part == ".") Impl::fail("work path escapes sandbox");
        }
        const auto open = [&](const fs::path &path, DWORD access, uint64_t size, BY_HANDLE_FILE_INFORMATION &info) {
            auto current = sandbox;
            for (const auto &part : path.lexically_relative(sandbox))
            {
                current /= part;const auto attrs = GetFileAttributesW(current.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
                    Impl::fail("missing or redirected work path");
            }
            HANDLE file = CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            LARGE_INTEGER length{};
            if (file == INVALID_HANDLE_VALUE) Impl::fail("work file cannot be locked");
            const auto reject = [&]() { CloseHandle(file);Impl::fail("invalid work-file type/size/link/identity"); };
            if (!GetFileInformationByHandle(file, &info) || info.nNumberOfLinks != 1u ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
                !GetFileSizeEx(file, &length) || length.QuadPart != size) reject();
            std::array<wchar_t, 32768> name{};
            const auto count = GetFinalPathNameByHandleW(file, name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED);
            if (!count || count >= name.size() || !fs::equivalent(fs::path(name.data()), path)) reject();
            std::wstring resolved(name.data());
            if (resolved.rfind(L"\\\\?\\", 0u) == 0u) resolved.erase(0u, 4u);
            if (fs::path(resolved).lexically_normal() != path.lexically_normal()) reject();
            return file;
        };
        BY_HANDLE_FILE_INFORMATION receiptInfo{},workInfo{};
        HANDLE receipt = open(directory / "slot0.work-origin", GENERIC_READ, 239u, receiptInfo);
        std::array<uint8_t, 239> rawReceipt{};DWORD got = 0u;
        const bool readReceipt = ReadFile(receipt, rawReceipt.data(), static_cast<DWORD>(rawReceipt.size()), &got, nullptr) && got == rawReceipt.size();
        CloseHandle(receipt);
        if (!readReceipt) Impl::fail("work provenance read failed");
        // Receipt hash is explicit startup configuration; no inferred source
        // provenance or trust in a filename alone.
        if (rawCardSha256(rawReceipt) != receiptHash) Impl::fail("work provenance hash mismatch");
        m_impl->originDigest = receiptHash;
        constexpr char hex[] = "0123456789abcdef";
        m_impl->file = open(directory / "slot0.ps2", GENERIC_READ | GENERIC_WRITE, 8650752u, workInfo);
        const auto number = [&](uint32_t value) {
            std::string out(8u, '0');for (unsigned i = 0u; i < 8u; ++i) out[7u-i] = hex[(value >> (i*4u)) & 15u];return out;
        };
        const std::string expected = "AE3-MC-WRITE-TEST-1\nbytes=8650752\nseed_sha256=" + seedHash +
            "\nseed_origin_sha256=" + seedOrigin + "\nvolume=" + number(workInfo.dwVolumeSerialNumber) +
            "\nfile_index=" + number(workInfo.nFileIndexHigh) + number(workInfo.nFileIndexLow) + "\n";
        if (std::string(rawReceipt.begin(), rawReceipt.end()) != expected)
            Impl::fail("work file is not the receipt-bound created copy");
        m_impl->bytes.resize(8650752u);got = 0u;
        if (!ReadFile(m_impl->file, m_impl->bytes.data(), static_cast<DWORD>(m_impl->bytes.size()), &got, nullptr) || got != m_impl->bytes.size())
            Impl::fail("work file read failed");
#else
        (void)hostRoot;Impl::fail("private Windows profile unavailable");
#endif
    }
    WriteTestMemoryCard::~WriteTestMemoryCard() = default;
    void WriteTestMemoryCard::persist() { m_impl->persist(); }
    std::span<const uint8_t> WriteTestMemoryCard::image() const { return m_impl->bytes; }
    void WriteTestMemoryCard::program(uint32_t address, std::span<const uint8_t> data)
    {
        if (data.empty() || data.size() > 255u || address > m_impl->bytes.size() || data.size() > m_impl->bytes.size() - address)
            Impl::fail("unsupported bounded flash program");
        std::vector<uint8_t> programmed(data.size());
        for (size_t i = 0u; i < data.size(); ++i) programmed[i] = m_impl->bytes[address+i] & data[i];
        m_impl->commit(address, programmed); // Flash1â†’0, including explicitly supplied spare bytes.
    }
    void WriteTestMemoryCard::erase(uint32_t address)
    {
        constexpr uint32_t bytes = 16u * 528u;
        if (address % bytes != 0u || address > m_impl->bytes.size() || bytes > m_impl->bytes.size() - address)
            Impl::fail("unsupported aligned16-page erase");
        const std::array<uint8_t, bytes> erased = [] { std::array<uint8_t, bytes> value{};value.fill(0xFFu);return value; }();
        m_impl->commit(address, erased);
    }
}

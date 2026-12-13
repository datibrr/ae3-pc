#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
// Private Win32/CNG TU; no game-facing header or class-layout changes.
#include "ae3_warm_checkpoint.h"
#include "ae3_native_abi.h"
#include "ps2x/iop/research_failure.h"

#if defined(_WIN32) && defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#pragma push_macro("EXCEPTION_BREAKPOINT")
#include <Windows.h>
#include <bcrypt.h>
#pragma pop_macro("EXCEPTION_BREAKPOINT")
#include <array>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ae3::research
{
    // Definition uses the existing PNG encoder in ps2_runtime.cpp.
    void exportWarmParkFrame(PS2Runtime &runtime, const std::filesystem::path &request) noexcept;
namespace
{
    using Failure = ps2x::iop::research::UnimplementedService;
    namespace fs = std::filesystem;
    using Hash = std::array<uint8_t, 32>;
    static_assert(std::is_same_v<Ae3NativeFunctionV1, PS2Runtime::RecompiledFunction>);
    static_assert(sizeof(Ae3NativeEntryV1) == 16 && sizeof(Ae3NativeDescriptorV1) == 96);

    [[noreturn]] void warmFail(const char *reason)
    {
        throw Failure(std::string("Warm native checkpoint: ") + reason);
    }

    struct FpuEnvironment
    {
        fenv_t environment{};
        unsigned mxcsr = _mm_getcsr();
        FpuEnvironment()
        {
            if (std::fegetenv(&environment) != 0)
                warmFail("cannot capture floating-point environment");
        }
        void restore() const
        {
            if (std::fesetenv(&environment) != 0)
                warmFail("cannot restore floating-point environment");
            _mm_setcsr(mxcsr);
        }
        ~FpuEnvironment() noexcept
        {
            (void)std::fesetenv(&environment);
            _mm_setcsr(mxcsr);
        }
    };

    struct File
    {
        HANDLE value = INVALID_HANDLE_VALUE;
        explicit File(HANDLE handle) : value(handle) {}
        ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        File(const File &) = delete;
        File &operator=(const File &) = delete;
        File(File &&other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    };

    std::wstring nativePath(const fs::path &path)
    {
        const auto text = path.wstring();
        if (text.starts_with(L"\\\\?\\")) return text;
        if (text.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + text.substr(2);
        return L"\\\\?\\" + text;
    }

    struct Sha256
    {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::vector<uint8_t> object;
        Sha256()
        {
            try
            {
            if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
                warmFail("SHA256 provider unavailable");
            DWORD bytes = 0, returned = 0;
            if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&bytes), sizeof(bytes), &returned, 0) < 0 || returned != sizeof(bytes))
                warmFail("SHA256 object contract failed");
            object.resize(bytes);
            if (BCryptCreateHash(algorithm, &hash, object.data(), bytes, nullptr, 0, 0) < 0)
                warmFail("SHA256 initialization failed");
            }
            catch (...)
            {
                if (hash) BCryptDestroyHash(hash);
                if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
                throw;
            }
        }
        ~Sha256()
        {
            if (hash) BCryptDestroyHash(hash);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
        void update(const void *data, size_t bytes)
        {
            if (bytes > UINT32_MAX || BCryptHashData(hash,
                    const_cast<PUCHAR>(static_cast<const uint8_t *>(data)), static_cast<ULONG>(bytes), 0) < 0)
                warmFail("SHA256 update failed");
        }
        Hash finish()
        {
            Hash result{};
            if (BCryptFinishHash(hash, result.data(), static_cast<ULONG>(result.size()), 0) < 0)
                warmFail("SHA256 finalization failed");
            return result;
        }
    };

    std::string hashText(const Hash &value)
    {
        constexpr char digits[] = "0123456789abcdef";
        std::string text(64, '0');
        for (size_t i = 0; i < value.size(); ++i)
        {
            text[i * 2] = digits[value[i] >> 4];
            text[i * 2 + 1] = digits[value[i] & 15];
        }
        return text;
    }

    File openOwnedFile(const fs::path &path)
    {
        // Deny write/delete while checking bytes and mapping the image.
        File file(CreateFileW(nativePath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (file.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
            warmFail("invalid or redirected ready/DLL file");
        return file;
    }

    Hash hashFile(HANDLE file)
    {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 64ll * 1024 * 1024)
            warmFail("DLL size outside bounded profile");
        Sha256 hash;
        std::vector<uint8_t> buffer(65536); // Keep the paused guest's native stack small.
        DWORD bytes = 0;
        for (;;)
        {
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, nullptr))
                warmFail("DLL read failed");
            if (!bytes) break;
            hash.update(buffer.data(), bytes);
        }
        return hash.finish();
    }

    void requireMappedFile(HMODULE module, HANDLE expected)
    {
        std::vector<wchar_t> name(32768);
        const DWORD count = GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
        if (!count || count >= name.size()) warmFail("cannot identify loaded image file");
        const auto mapped = openOwnedFile(fs::path(name.data()));
        BY_HANDLE_FILE_INFORMATION a{}, b{};
        if (!GetFileInformationByHandle(expected, &a) || !GetFileInformationByHandle(mapped.value, &b) ||
            a.dwVolumeSerialNumber != b.dwVolumeSerialNumber || a.nFileIndexHigh != b.nFileIndexHigh ||
            a.nFileIndexLow != b.nFileIndexLow)
            warmFail("loaded image is not the locked SHA256-verified file");
    }

    fs::path checkpointDirectory()
    {
        const auto configured = PS2Runtime::getIoPaths().hostRoot;
        if (!configured.is_absolute() || configured.filename() != "host")
            warmFail("requires absolute sandbox/host mount");
        const auto host = fs::canonical(configured);
        if (host != configured.lexically_normal() || host.parent_path().filename() != "sandbox")
            warmFail("host mount is redirected or outside sandbox");
        const auto directory = host / "ae3_native";
        if (!fs::exists(directory))
        {
            if (!fs::create_directory(directory))
                warmFail("cannot create private native directory");
        }
        if (fs::is_symlink(fs::symlink_status(directory)) || !fs::is_directory(directory) ||
            fs::canonical(directory) != directory)
            warmFail("native directory is redirected");
        return directory;
    }

    void atomicRequest(const fs::path &finalPath, const std::string &text)
    {
        const fs::path temporary = finalPath.wstring() + L".tmp";
        {
            File file(CreateFileW(nativePath(temporary).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
            DWORD written = 0;
            if (file.value == INVALID_HANDLE_VALUE || text.size() > MAXDWORD ||
                !WriteFile(file.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) ||
                written != text.size() || !FlushFileBuffers(file.value))
                warmFail("cannot publish complete request");
        }
        if (!MoveFileExW(nativePath(temporary).c_str(), nativePath(finalPath).c_str(), MOVEFILE_WRITE_THROUGH))
            warmFail("atomic request publication failed");
    }

    std::string readyHash(const fs::path &path)
    {
        auto file = openOwnedFile(path);
        std::array<char, 67> text{};
        DWORD count = 0;
        if (!ReadFile(file.value, text.data(), static_cast<DWORD>(text.size()), &count, nullptr) ||
            (count != 64 && !(count == 65 && text[64] == '\n')))
            warmFail("ready must contain exactly64 lower-hex bytes plus optional LF");
        for (size_t i = 0; i < 64; ++i)
            if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f')))
                warmFail("ready hash is not lowercase SHA256");
        return std::string(text.data(), 64);
    }

    bool moduleRange(HMODULE module, const void *pointer, size_t bytes, bool executable)
    {
        const auto begin = reinterpret_cast<uintptr_t>(pointer);
        if (!begin || bytes == 0 || begin > UINTPTR_MAX - bytes)
            return false;
        uintptr_t current = begin;
        while (current < begin + bytes)
        {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void *>(current), &info, sizeof(info)) != sizeof(info) ||
                info.AllocationBase != module || info.Type != MEM_IMAGE || info.State != MEM_COMMIT ||
                (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
                return false;
            const DWORD protection = info.Protect & 0xffu;
            const bool canExecute = protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
                protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
            const bool canRead = protection == PAGE_READONLY || protection == PAGE_READWRITE ||
                protection == PAGE_WRITECOPY || protection == PAGE_EXECUTE_READ ||
                protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
            if (executable ? !canExecute : !canRead)
                return false;
            const auto end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
            if (end <= current) return false;
            current = end;
        }
        return true;
    }

    struct StateWitness
    {
        std::array<uint8_t, sizeof(R5900Context)> context;
        std::vector<uint8_t> ram;
        uint64_t cycles, vsync, dma, gif, gs, vif;
        uint64_t iopCycles, iopInstructions;
        explicit StateWitness(PS2Runtime &runtime, uint8_t *rdram, const R5900Context *ctx)
            : ram(rdram, rdram + PS2_RAM_SIZE), cycles(runtime.eeScheduler().currentCycle()),
              vsync(runtime.eeScheduler().currentVSyncTick()), dma(runtime.memory().dmaStartCount()),
              gif(runtime.memory().gifCopyCount()), gs(runtime.memory().gsWriteCount()), vif(runtime.memory().vifWriteCount())
        {
            std::memcpy(context.data(), ctx, context.size());
            const auto iop = runtime.iopDebugSnapshot();
            iopCycles = iop.emulatorCycles;
            iopInstructions = iop.emulatorInstructions;
        }
        void verify(PS2Runtime &runtime, const uint8_t *rdram, const R5900Context *ctx) const
        {
            const auto iop = runtime.iopDebugSnapshot();
            if (std::memcmp(context.data(), ctx, context.size()) != 0 ||
                std::memcmp(ram.data(), rdram, ram.size()) != 0 ||
                cycles != runtime.eeScheduler().currentCycle() || vsync != runtime.eeScheduler().currentVSyncTick() ||
                dma != runtime.memory().dmaStartCount() || gif != runtime.memory().gifCopyCount() ||
                gs != runtime.memory().gsWriteCount() || vif != runtime.memory().vifWriteCount() ||
                iopCycles != iop.emulatorCycles || iopInstructions != iop.emulatorInstructions)
                warmFail("context/RAM/guest clocks changed while parked or loading");
        }
    };

    // Windows retains these references until process teardown. Neither a valid
    // nor a rejected image is unloaded while a descriptor/stack could refer to it.
    std::vector<HMODULE> &retainedImages()
    {
        static std::vector<HMODULE> images;
        return images;
    }
}

bool tryWarmMissingEntry(PS2Runtime &runtime, uint8_t *rdram,
                         R5900Context *context, uint32_t target,
                         uint32_t source, PS2Runtime::GuestBranchKind kind,
                         const char *operation)
{
    const char *enabled = std::getenv("PS2X_RESEARCH_NATIVE_MODULES");
    if (!enabled || std::strcmp(enabled, "1") != 0)
        return false;
    try
    {
    const FpuEnvironment floatingPoint;
    static thread_local bool active = false;
    if (active) warmFail("reentrant load/descriptor is forbidden");
    struct ActiveGuard { bool &flag; ~ActiveGuard() { flag = false; } } guard{active};
    active = true;
    if (!context || !rdram || rdram != runtime.memory().getRDRAM() ||
        (target & 3u) || target < g_ps2RecompiledFunctionTableBase || target >= g_ps2RecompiledFunctionTableEnd ||
        (target - g_ps2RecompiledFunctionTableBase) / 4u >= g_ps2RecompiledFunctionTableSlotCount ||
        !runtime.memory().isCodeAddress(target) || runtime.hasFunction(target))
        warmFail("missing target is not an owned empty dense code slot");
    const StateWitness witness(runtime, rdram, context);
    const auto directory = checkpointDirectory();
    static std::atomic<uint64_t> serial{0};
    char name[112]{};
    std::snprintf(name, sizeof(name), "request-%lu-%lu-%llu-%08x", GetCurrentProcessId(), GetCurrentThreadId(),
        static_cast<unsigned long long>(serial.fetch_add(1, std::memory_order_relaxed) + 1), target);
    const fs::path request = directory / (std::string(name) + ".json");
    const fs::path ready = directory / (std::string(name) + ".ready");
    char fields[512]{};
    std::snprintf(fields, sizeof(fields), "{\"version\":1,\"target\":%u,\"source\":%u,\"branch_kind\":%u,\"context_bytes\":%zu,\"context_alignment\":%zu,\"elf_sha256\":\"%s\",\"public_headers_sha256\":\"%s\"}\n",
        target, source, static_cast<unsigned>(kind), sizeof(R5900Context), alignof(R5900Context),
        hashText(kNativeElfSha256).c_str(), hashText(kNativePublicHeadersSha256).c_str());
    (void)operation; // Metadata only; never reinterpret an opcode in this path.
    atomicRequest(request, fields);
    exportWarmParkFrame(runtime, request); // Optional once per unique request; never a guest phase.
    std::fprintf(stderr, "[ae3-warm] phase=park target=%08x request=%s\n", target, request.string().c_str());
    const auto began = std::chrono::steady_clock::now();
    const auto deadline = began + std::chrono::minutes(15);
    while (!fs::exists(ready))
    {
        if (runtime.isStopRequested()) warmFail("stop requested while parked");
        if (std::chrono::steady_clock::now() >= deadline) warmFail("15-minute checkpoint deadline expired");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (runtime.isStopRequested()) warmFail("stop requested before load");
    if (std::chrono::steady_clock::now() >= deadline) warmFail("15-minute checkpoint deadline expired before load");
    const auto expected = readyHash(ready);
    const auto dll = directory / (expected + ".dll");
    auto lockedDll = openOwnedFile(dll);
    if (hashText(hashFile(lockedDll.value)) != expected)
        warmFail("DLL SHA256 does not match ready/filename");
    witness.verify(runtime, rdram, context);
    HMODULE module = LoadLibraryExW(nativePath(dll).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) warmFail("LoadLibraryExW rejected compiled DLL");
    retainedImages().push_back(module);
    requireMappedFile(module, lockedDll.value);
    const auto symbol = GetProcAddress(module, "ae3GetNativeDescriptorV1");
    if (!moduleRange(module, reinterpret_cast<const void *>(symbol), 1, true))
        warmFail("descriptor export is not executable in loaded DLL");
    const auto getDescriptor = reinterpret_cast<Ae3GetNativeDescriptorV1Fn>(symbol);
    const auto *rawDescriptor = getDescriptor();
    floatingPoint.restore();
    witness.verify(runtime, rdram, context);
    if (reinterpret_cast<uintptr_t>(rawDescriptor) % alignof(Ae3NativeDescriptorV1) != 0 ||
        !moduleRange(module, rawDescriptor, sizeof(Ae3NativeDescriptorV1), false))
        warmFail("descriptor storage is outside loaded DLL");
    const Ae3NativeDescriptorV1 descriptor = *rawDescriptor;
    if (descriptor.version != 1 || descriptor.descriptor_bytes != sizeof(descriptor) || descriptor.reserved ||
        descriptor.context_bytes != sizeof(R5900Context) || descriptor.context_alignment != alignof(R5900Context) ||
        std::memcmp(descriptor.elf_sha256, kNativeElfSha256.data(), 32) ||
        std::memcmp(descriptor.public_headers_sha256, kNativePublicHeadersSha256.data(), 32) ||
        descriptor.entry_count == 0 || descriptor.entry_count > 256 ||
        reinterpret_cast<uintptr_t>(descriptor.entries) % alignof(Ae3NativeEntryV1) != 0 ||
        !moduleRange(module, descriptor.entries, sizeof(Ae3NativeEntryV1) * descriptor.entry_count, false))
        warmFail("descriptor version/hash/context/count contract failed");
    const std::vector<Ae3NativeEntryV1> entries(descriptor.entries, descriptor.entries + descriptor.entry_count);
    std::set<uint32_t> addresses;
    for (const auto &entry : entries)
    {
        if (entry.reserved || (entry.ee_address & 3u) ||
            entry.ee_address < g_ps2RecompiledFunctionTableBase || entry.ee_address >= g_ps2RecompiledFunctionTableEnd ||
            (entry.ee_address - g_ps2RecompiledFunctionTableBase) / 4u >= g_ps2RecompiledFunctionTableSlotCount ||
            !runtime.memory().isCodeAddress(entry.ee_address) ||
            g_ps2RecompiledFunctionTable[(entry.ee_address - g_ps2RecompiledFunctionTableBase) / 4u] != nullptr ||
            !addresses.insert(entry.ee_address).second ||
            !moduleRange(module, reinterpret_cast<const void *>(entry.function), 1, true))
            warmFail("entry address/function/NULL-slot contract failed");
    }
    if (!addresses.contains(target)) warmFail("descriptor does not cover requested entry");
    witness.verify(runtime, rdram, context);
    if (runtime.isStopRequested()) warmFail("stop requested before registration");
    for (const auto &entry : entries)
        if (!runtime.registerFunction(entry.ee_address, entry.function))
        {
            // No body has run. Roll back only these known empty slots, while
            // retaining the image even on this rejected publication path.
            for (const auto &undo : entries) runtime.replaceFunction(undo.ee_address, nullptr);
            warmFail("validated registration unexpectedly failed");
        }
    witness.verify(runtime, rdram, context);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    std::fprintf(stderr, "[ae3-warm] phase=resume target=%08x entries=%u wait_ms=%lld same_stack=1\n",
        target, descriptor.entry_count, static_cast<long long>(waited));
    return true; // Caller retries the exact dispatch on the same native stack.
    }
    catch (const Failure &)
    {
        runtime.requestStop();
        throw;
    }
    catch (const std::exception &error)
    {
        runtime.requestStop();
        throw Failure(std::string("Warm native checkpoint: ") + error.what());
    }
    catch (...)
    {
        runtime.requestStop();
        warmFail("unknown loader/descriptor exception");
    }
}
}
#else
namespace ae3::research
{
bool tryWarmMissingEntry(PS2Runtime &, uint8_t *, R5900Context *, uint32_t,
                         uint32_t, PS2Runtime::GuestBranchKind, const char *)
{
    return false;
}
}
#endif

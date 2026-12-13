// Resolves a DLL shipped next to the running executable (CLAUDE2, 03.12.2026).
// The package starter may run from any working directory; _wfopen and
// LoadLibraryW would otherwise search relative to it. Paths stay UTF-16 for
// opening and loading, so an install folder outside the ANSI code page works.
// The UTF-8 form is only for diagnostics. The loaders keep their size and
// SHA-256 checks and still fail loudly when the file is missing.
#pragma once
#include <map>
#include <mutex>
#include <string>
#include <utility>

// Same declarations as windows.h (no macros enter the including translation unit).
struct HINSTANCE__;
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(HINSTANCE__* module, wchar_t* name,
                                                                            unsigned long size);
extern "C" __declspec(dllimport) HINSTANCE__* __stdcall LoadLibraryW(const wchar_t* name);
extern "C" __declspec(dllimport) int __stdcall WideCharToMultiByte(unsigned int codePage, unsigned long flags,
                                                                   const wchar_t* wide, int wideLength, char* bytes,
                                                                   int byteLength, const char* defaultChar,
                                                                   int* usedDefaultChar);

namespace ae3
{
    struct ModulePath
    {
        std::wstring wide;
        std::string utf8;
    };

    inline const ModulePath& modulePathEntry(const wchar_t* fileName)
    {
        static std::mutex mutex;
        static std::map<std::wstring, ModulePath> paths;
        const std::lock_guard<std::mutex> lock(mutex);
        if (const auto found = paths.find(fileName); found != paths.end())
            return found->second;
        std::wstring executable(32768u, L'\0');
        const unsigned long length =
            GetModuleFileNameW(nullptr, executable.data(), static_cast<unsigned long>(executable.size()));
        ModulePath entry{fileName, {}};
        if (length > 0u && length < executable.size())
        {
            // Plain loop: find_last_of would pull toolset-specific STL helpers into the object.
            size_t folder = length;
            while (folder > 0u && executable[folder - 1u] != L'\\' && executable[folder - 1u] != L'/')
                --folder;
            if (folder > 0u)
                entry.wide = executable.substr(0, folder) + fileName;
        }
        constexpr unsigned int utf8CodePage = 65001u;
        const int bytes = WideCharToMultiByte(utf8CodePage, 0u, entry.wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (bytes > 1)
        {
            entry.utf8.resize(static_cast<size_t>(bytes));
            WideCharToMultiByte(utf8CodePage, 0u, entry.wide.c_str(), -1, entry.utf8.data(), bytes, nullptr, nullptr);
            entry.utf8.resize(static_cast<size_t>(bytes - 1));
        }
        return paths.emplace(fileName, std::move(entry)).first->second;
    }

    // UTF-16 path for _wfopen and LoadLibraryW.
    inline const wchar_t* modulePathW(const wchar_t* fileName)
    {
        return modulePathEntry(fileName).wide.c_str();
    }

    // UTF-8 path for diagnostic messages only.
    inline const char* modulePathText(const wchar_t* fileName)
    {
        return modulePathEntry(fileName).utf8.c_str();
    }
}

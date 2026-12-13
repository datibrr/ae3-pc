// Run-time loader for the shadow-run DLL (CLAUDE2, 12.11.2026). Header only,
// names no PCSX2 type; the runtime includes it next to ae3_microvu_engine.h.
// DLL path, size and adapter switch are compile-time values (ae3_microvu_config.h);
// the guest harness passes no environment. A missing or mismatching DLL aborts
// with a diagnostic: a build that names the engine must not run without it.
#pragma once
#include "ae3_microvu_config.h"
#include "ae3_microvu_engine.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

// Same declarations as windows.h (no macros enter the including translation unit).
struct HINSTANCE__;
extern "C" __declspec(dllimport) HINSTANCE__* __stdcall LoadLibraryA(const char* name);
extern "C" __declspec(dllimport) long long(__stdcall* __stdcall GetProcAddress(HINSTANCE__* module, const char* name))();

namespace ae3::microvu
{
	struct Api
	{
		using Initialize = int (*)(int);
		using Run = int (*)(const Ae3MicroVuState*, const uint8_t*, uint64_t, const uint8_t*, uint32_t, Ae3MicroVuResult*);
		using StoreBlock = uint32_t (*)(const Ae3MicroVuResult*, const Ae3MicroVuStore*);
		using AbiVersion = uint32_t (*)();
		Run run = nullptr;
		StoreBlock storeBlock = nullptr;
		bool loaded = false;

		static uint32_t expectedAbi()
		{
			return 0x20261112u + static_cast<uint32_t>(sizeof(Ae3MicroVuState) + sizeof(Ae3MicroVuResult) * 3u +
				sizeof(Ae3MicroVuStore) * 7u);
		}

		[[noreturn]] static void fail(const char* reason, const char* path)
		{
			std::fprintf(stderr, "[vu-shadow] FATAL microVU engine %s: %s\n", reason, path);
			std::fflush(stderr);
			std::abort();
		}

		// SHA-256 (FIPS 180-4) of the DLL image, once per process: a rebuilt DLL of the
		// same size must not run under the native evidence of another build.
		static std::string sha256Hex(const std::vector<uint8_t>& data)
		{
			static const uint32_t k[64] = {
				0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
				0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
				0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
				0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
				0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
				0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
				0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
				0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
			uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
				0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
			std::vector<uint8_t> message(data);
			const uint64_t bits = static_cast<uint64_t>(data.size()) * 8u;
			message.push_back(0x80u);
			while (message.size() % 64u != 56u)
				message.push_back(0u);
			for (int shift = 56; shift >= 0; shift -= 8)
				message.push_back(static_cast<uint8_t>(bits >> shift));
			const auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
			for (size_t block = 0; block < message.size(); block += 64u)
			{
				uint32_t w[64];
				for (int i = 0; i < 16; ++i)
					w[i] = (uint32_t(message[block + 4 * i]) << 24) | (uint32_t(message[block + 4 * i + 1]) << 16) |
						(uint32_t(message[block + 4 * i + 2]) << 8) | uint32_t(message[block + 4 * i + 3]);
				for (int i = 16; i < 64; ++i)
				{
					const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
					const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
					w[i] = w[i - 16] + s0 + w[i - 7] + s1;
				}
				uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
				for (int i = 0; i < 64; ++i)
				{
					const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
					const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
					hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
				}
				h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
			}
			static const char digits[] = "0123456789abcdef";
			std::string hex;
			for (uint32_t word : h)
				for (int shift = 28; shift >= 0; shift -= 4)
					hex.push_back(digits[(word >> shift) & 0xfu]);
			return hex;
		}

		// One attempt per process; the owner thread calls it.
		bool available()
		{
			static bool attempted = false;
			if (attempted)
				return loaded;
			attempted = true;
			const char* path = AE3_MICROVU_DLL_PATH;
			std::vector<uint8_t> image(AE3_MICROVU_DLL_BYTES + 1u);
			std::FILE* file = _wfopen(AE3_MICROVU_DLL_WPATH, L"rb");
			if (!file)
				fail("cannot open", path);
			const size_t got = std::fread(image.data(), 1, image.size(), file);
			std::fclose(file);
			if (got != AE3_MICROVU_DLL_BYTES)
				fail("size differs from AE3_MICROVU_DLL_BYTES", path);
			image.resize(got);
			if (sha256Hex(image) != AE3_MICROVU_DLL_SHA256)
				fail("SHA-256 differs from AE3_MICROVU_DLL_SHA256", path);
			HINSTANCE__* module = LoadLibraryW(AE3_MICROVU_DLL_WPATH);
			if (!module)
				fail("LoadLibraryA failed", path);
			const auto initialize = reinterpret_cast<Initialize>(GetProcAddress(module, "ae3mv_initialize"));
			const auto abi = reinterpret_cast<AbiVersion>(GetProcAddress(module, "ae3mv_abi_version"));
			run = reinterpret_cast<Run>(GetProcAddress(module, "ae3mv_run"));
			storeBlock = reinterpret_cast<StoreBlock>(GetProcAddress(module, "ae3mv_store_block"));
			if (!initialize || !abi || !run || !storeBlock)
				fail("missing export", path);
			if (abi() != expectedAbi())
				fail("ABI version differs", path);
			if (!initialize(0))
				fail("ae3mv_initialize failed", path);
			loaded = true;
			return true;
		}
	};

	inline Api& api()
	{
		static Api instance;
		return instance;
	}
}

// Only the opt-in Core calls this; old Api layout and mandatory exports remain unchanged.
#include "ae3_microvu_final_v1.h"
namespace ae3::microvu
{
    inline Ae3MicroVuRunFinalV1 finalV1()
    {
        static const auto run = [] {
            if (!api().available()) Api::fail("final-v1 engine unavailable", AE3_MICROVU_DLL_PATH);
            auto* module = LoadLibraryW(AE3_MICROVU_DLL_WPATH);
            const auto version = reinterpret_cast<Api::AbiVersion>(GetProcAddress(module, "ae3mv_final_v1_version"));
            const auto endpoint = reinterpret_cast<Ae3MicroVuRunFinalV1>(GetProcAddress(module, "ae3mv_run_final_v1"));
            if (!version || !endpoint || version() != kAe3MicroVuFinalV1 + sizeof(Ae3MicroVuBlockV1) + sizeof(Ae3MicroVuFinalResultV1) * 3u)
                Api::fail("missing or incompatible final-v1 export", AE3_MICROVU_DLL_PATH);
            return endpoint;
        }();
        return run;
    }

#if defined(PS2X_VU1_DIRTY_COPY)
    using RunFinalDirtyV1 = uint32_t (*)(const Ae3MicroVuState*, const uint8_t*, uint64_t,
        const uint8_t*, uint32_t, uint32_t, Ae3MicroVuDescribeV1, void*, Ae3MicroVuFinalResultV1*,
        uint64_t, uint64_t, uint64_t*);

    inline RunFinalDirtyV1 finalDirtyV1()
    {
        static const auto run = [] {
            // Check the base Final1 version and layout before resolving the extension.
            (void)finalV1();
            auto* module = LoadLibraryW(AE3_MICROVU_DLL_WPATH);
            const auto endpoint = reinterpret_cast<RunFinalDirtyV1>(
                GetProcAddress(module, "ae3mv_run_final_dirty_v1"));
            if (!endpoint)
                Api::fail("missing final-dirty-v1 export", AE3_MICROVU_DLL_PATH);
            return endpoint;
        }();
        return run;
    }
#endif
}

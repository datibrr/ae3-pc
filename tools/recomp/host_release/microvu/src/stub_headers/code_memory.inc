#include <algorithm>
#include <cstdio>
#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

// All generated RIP-relative accesses must be able to reach this module.
static VirtualMemoryManagerPtr nearCodeMemory()
{
	constexpr size_t size = 256 * _1mb;
	const auto code = reinterpret_cast<uptr>(&nearCodeMemory);
#ifdef _WIN32
	// Leave 512 MiB of headroom within the signed 32-bit displacement range.
	constexpr uptr reach = 0x60000000u;
	SYSTEM_INFO info{};
	GetSystemInfo(&info);
	const auto minAddress = reinterpret_cast<uptr>(info.lpMinimumApplicationAddress);
	const auto addressEnd = reinterpret_cast<uptr>(info.lpMaximumApplicationAddress) + 1;
	const uptr granularity = info.dwAllocationGranularity;
	if (granularity == 0 || code >= addressEnd)
		return nullptr;
	const uptr lower = std::max(minAddress, code > reach ? code - reach : uptr{0});
	const uptr upper = code + std::min(reach, addressEnd - code);

	for (uptr cursor = lower; cursor < upper && size <= upper - cursor;)
	{
		MEMORY_BASIC_INFORMATION region{};
		if (VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region)) != sizeof(region))
			break;
		const auto regionEnd = reinterpret_cast<uptr>(region.BaseAddress) + region.RegionSize;
		if (regionEnd <= cursor)
			break;
		const auto base = (cursor + granularity - 1) / granularity * granularity;
		const auto end = std::min(upper, regionEnd);
		if (region.State == MEM_FREE && base < end && size <= end - base)
		{
			auto manager = std::make_shared<VirtualMemoryManager>("ae3 microVU code", nullptr, base, size, upper, true);
			if (manager->IsOk())
				return manager;
		}
		cursor = regionEnd;
	}
#else
	constexpr sptr stride = 1 << 28;
	const uptr codeBase = code / stride * stride;
	for (int offset = 4; offset >= -6; offset--)
	{
		const uptr base = codeBase + offset * stride;
		if (static_cast<sptr>(base) < 0 || static_cast<sptr>(base + size - 1) < 0)
			continue;
		auto manager = std::make_shared<VirtualMemoryManager>("ae3 microVU code", nullptr, base, size, 0, true);
		if (manager->IsOk())
			return manager;
	}
#endif
	return nullptr;
}

// Code memory for the recompiler cache. The stand-alone VU1 engine uses only CodeMemory().
SysMainMemory& GetVmMemory()
{
	struct Layout { VirtualMemoryManagerPtr main, code; };
	static Layout layout{nullptr, nearCodeMemory()};
	return *reinterpret_cast<SysMainMemory*>(&layout);
}

bool ae3MicroVuPrepareCodeMemory()
{
	if (GetVmMemory().CodeMemory())
		return true;
	std::fputs("[microvu] unable to reserve nearby memory for the VU1 code cache\n", stderr);
	return false;
}

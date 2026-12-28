// For the pinned x64 units only. Keep the existing macro path for devices,
// aliases and wrapped RAM. These expansions must precede the replacements.
template <class T>
static __declspec(noinline) T burstOtherRead(uint8_t* rdram, R5900Context* ctx,
                                             PS2Runtime* runtime, uint32_t address)
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 ||
                  sizeof(T) == 8 || sizeof(T) == 16);
    if constexpr (sizeof(T) == 1) return READ8(address);
    else if constexpr (sizeof(T) == 2) return READ16(address);
    else if constexpr (sizeof(T) == 4) return READ32(address);
    else if constexpr (sizeof(T) == 8) return READ64(address);
    else return READ128(address);
}

template <class T>
static __declspec(noinline) void burstOtherWrite(uint8_t* rdram, R5900Context* ctx,
                                                 PS2Runtime* runtime, uint32_t address, T value)
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 ||
                  sizeof(T) == 8 || sizeof(T) == 16);
    if constexpr (sizeof(T) == 1) WRITE8(address, value);
    else if constexpr (sizeof(T) == 2) WRITE16(address, value);
    else if constexpr (sizeof(T) == 4) WRITE32(address, value);
    else if constexpr (sizeof(T) == 8) WRITE64(address, value);
    else WRITE128(address, value);
}

template <class T>
static __forceinline T burstOneRead(uint8_t* rdram, R5900Context* ctx,
                                   PS2Runtime* runtime, uint32_t address)
{
    if (address <= PS2_RAM_SIZE - sizeof(T))
        return burstRead<T>(rdram + address);
    return burstOtherRead<T>(rdram, ctx, runtime, address);
}

// Values in these units are register reads or precomputed locals. The host
// write observer cannot change the value source in the verified build.
template <class T>
static __forceinline void burstOneWrite(uint8_t* rdram, R5900Context* ctx,
                                      PS2Runtime* runtime, uint32_t address, T value, const char* op)
{
    if (address <= PS2_RAM_SIZE - sizeof(T))
        burstWrite<T>(rdram, ctx, address, value, op);
    else
        burstOtherWrite<T>(rdram, ctx, runtime, address, value);
}

#undef READ8
#define READ8(addr) burstOneRead<uint8_t>(rdram, ctx, runtime, (uint32_t)(addr))
#undef WRITE8
#define WRITE8(addr, val) do { \
    const uint32_t burstAddress_ = (addr); \
    burstOneWrite<uint8_t>(rdram, ctx, runtime, burstAddress_, (val), "WRITE8"); \
} while (0)

#undef READ16
#define READ16(addr) burstOneRead<uint16_t>(rdram, ctx, runtime, (uint32_t)(addr))
#undef WRITE16
#define WRITE16(addr, val) do { \
    const uint32_t burstAddress_ = (addr); \
    burstOneWrite<uint16_t>(rdram, ctx, runtime, burstAddress_, (val), "WRITE16"); \
} while (0)

#undef READ32
#define READ32(addr) burstOneRead<uint32_t>(rdram, ctx, runtime, (uint32_t)(addr))
#undef WRITE32
#define WRITE32(addr, val) do { \
    const uint32_t burstAddress_ = (addr); \
    burstOneWrite<uint32_t>(rdram, ctx, runtime, burstAddress_, (val), "WRITE32"); \
} while (0)

#undef READ64
#define READ64(addr) burstOneRead<uint64_t>(rdram, ctx, runtime, (uint32_t)(addr))
#undef WRITE64
#define WRITE64(addr, val) do { \
    const uint32_t burstAddress_ = (addr); \
    burstOneWrite<uint64_t>(rdram, ctx, runtime, burstAddress_, (val), "WRITE64"); \
} while (0)

#undef READ128
#define READ128(addr) burstOneRead<__m128i>(rdram, ctx, runtime, (uint32_t)(addr))
#undef WRITE128
#define WRITE128(addr, val) do { \
    const uint32_t burstAddress_ = (addr); \
    burstOneWrite<__m128i>(rdram, ctx, runtime, burstAddress_, (val), "WRITE128"); \
} while (0)

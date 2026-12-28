// Private translation-unit overlay for x64. Only for proven ordinary RAM spans.
static_assert(PS2_RAM_SIZE == 0x02000000u && PS2_RAM_BASE == 0 && PS2_RAM_MASK == PS2_RAM_SIZE-1);
static_assert(PS2_BIOS_BASE >= PS2_RAM_SIZE && PS2_SCRATCHPAD_BASE >= PS2_RAM_SIZE);
static_assert(PS2_IO_BASE >= PS2_RAM_SIZE && PS2_GS_PRIV_REG_BASE >= PS2_RAM_SIZE);
static_assert(PS2_VU0_DATA_BASE >= PS2_RAM_SIZE && PS2_KSEG0_BASE >= PS2_RAM_SIZE);

template <typename T>
static __forceinline T burstRead(const uint8_t* addr) noexcept
{
    T result;
    std::memcpy(&result, addr, sizeof(T));
    return result;
}

template <typename T>
static __forceinline void burstWrite(uint8_t* mem, const R5900Context* ctx,
                                     uint32_t offset, T value, const char* op)
{
    static_assert(sizeof(T) <= 16);
    uint64_t bits[2]{};
    std::memcpy(bits, &value, sizeof(T));
    ps2TraceGuestWrite(mem, offset, sizeof(T), bits[0], bits[1], op, ctx);
    std::memcpy(mem + offset, &value, sizeof(T));
}

#ifndef PS2_VU_FMAC_H
#define PS2_VU_FMAC_H

#include <array>
#include <cstdint>

// Private L1 arithmetic boundary shared by VU0 macro and micro execution.
// All payloads are words, including finite PS2 E=255 and signed-zero inputs.
struct Ps2VuFmacState
{
    std::array<uint32_t, 4> left{}, right{}, accumulator{}, result{};
    uint32_t q = 0, i = 0;
    uint32_t mac = 0, current = 0, sticky = 0;
    uint8_t accOverflow = 0; // lane bits x=8, y=4, z=2, w=1
};

// Returns false for an instruction outside the FMAC family; state unchanged.
// The upper instruction bits 0..24 match macro encoding and micro encoding.
bool Ps2VuFmacCalculate(uint32_t instruction, Ps2VuFmacState &state);

// Form13's verified sequence uses only full-width multiply and multiply-add.
// Its caller supplies the already broadcast right operand and owns one FP scope.
enum class Ps2VuForm13Operation : uint8_t { Multiply, MultiplyAdd };
class Ps2VuForm13Rounding
{
    uint32_t savedMxcsr_;

public:
    Ps2VuForm13Rounding() noexcept;
    ~Ps2VuForm13Rounding() noexcept;
    Ps2VuForm13Rounding(const Ps2VuForm13Rounding &) = delete;
    Ps2VuForm13Rounding &operator=(const Ps2VuForm13Rounding &) = delete;
};
void Ps2VuFmacCalculateForm13(Ps2VuForm13Operation operation, bool accumulatorDestination,
                             Ps2VuFmacState &state) noexcept;

enum class Ps2VuFdivOperation { Divide, SquareRoot, ReciprocalSquareRoot };
struct Ps2VuFdivResult { uint32_t word = 0, current = 0; };
// False means unresolved RSQRT zero/zero; the caller reports the instruction.
bool Ps2VuFdivCalculate(Ps2VuFdivOperation operation, uint32_t numerator,
                       uint32_t denominator, Ps2VuFdivResult &result);

#endif

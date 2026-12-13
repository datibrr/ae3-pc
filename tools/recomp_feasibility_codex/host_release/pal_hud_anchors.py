"""Use the PAL draw routine's original anchors for the two HUD owners."""

from hashlib import sha256


BODY_NAME = "FUN_005205d8_0x5205d8.cpp"
INPUT_SHA256 = "75dcdb87f8761f52ae4624d04f2c9908650fe338dfa8eef057177b12613370a6"
OUTPUT_SHA256 = "3ba29986586fefbacbeb1744ef5771f2c8f7dbb112dc31444cf57eaa65aba850"
MASK_TESTS = (0x520BC8, 0x520C10, 0x5210B4, 0x5210FC, 0x521080, 0x521130)

# The batch still processes all other quads and honors flags already placed
# there by the game. Identify our two groups through their current UIS owners.
HUD_CODE = r"""
#include <cstring>

namespace {
uint32_t readHudWord(const uint8_t* memory, uint32_t address) {
    uint32_t value = 0;
    if (address != 0 && address <= 0x02000000u - sizeof(value)) {
        std::memcpy(&value, memory + address, sizeof(value));
    }
    return value;
}

uint32_t mainHudLeftAnchor(const uint8_t* memory, const R5900Context* ctx) {
    const uint32_t batch = readHudWord(memory, 0x650f98u);
    if ((GPR_U32(ctx, 23) & 0x1c0000u) != 0 || !batch || GPR_U32(ctx, 22) != batch) {
        return 0;
    }
    const uint32_t owner = readHudWord(memory, 0x6a36d8u);
    const uint32_t sprites = owner && owner <= 0x02000000u - 0x5cu
        ? readHudWord(memory, owner + 0x58u) : 0;
    if (!sprites || sprites > 0x02000000u - 12) {
        return 0;
    }
    const uint32_t asset = readHudWord(memory, sprites);
    const uint32_t slots = readHudWord(memory, sprites + 8);
    constexpr uint32_t count = 72;
    constexpr uint32_t stride = 24;
    if (!asset || asset > 0x02000000u - 21 || readHudWord(memory, asset + 16) != 0x65726966u
        || memory[asset + 20] != 0 || !slots || slots > 0x02000000u - count * stride) {
        return 0;
    }
    const uint32_t quad = GPR_U32(ctx, 30);
    for (uint32_t index = 0; index < count; ++index) {
        if (quad && readHudWord(memory, slots + index * stride) == quad) {
            return 0x40000u;
        }
    }
    return 0;
}
}


namespace {
uint32_t gadgetHudRightAnchor(const uint8_t* memory, const R5900Context* ctx) {
    const uint32_t batch = readHudWord(memory, 0x650f94u);
    if ((GPR_U32(ctx, 23) & 0x1c0000u) != 0 || !batch || GPR_U32(ctx, 22) != batch) {
        return 0;
    }
    constexpr uint32_t ramSize = 0x02000000u;
    const uint32_t owner = readHudWord(memory, 0x6a36dcu);
    if (!owner || owner > ramSize - 0x1f8 || owner != readHudWord(memory, 0x6923b0u)) {
        return 0;
    }
    const uint32_t ui = readHudWord(memory, owner);
    if (!ui || ui > ramSize - 12) {
        return 0;
    }
    const uint32_t asset = readHudWord(memory, ui);
    const uint32_t slots = readHudWord(memory, ui + 8);
    if (!asset || asset > ramSize - 5 || readHudWord(memory, asset) != 0x02736975u) {
        return 0;
    }
    const uint32_t count = memory[asset + 4];
    constexpr uint32_t stride = 24;
    if (!count || count >= 64 || !slots || slots > ramSize - stride * count) {
        return 0;
    }
    const uint32_t quad = GPR_U32(ctx, 30);
    if (!quad) {
        return 0;
    }
    for (uint32_t index = 0; index < count; ++index) {
        if (readHudWord(memory, slots + index * stride) == quad) {
            return 0x100000u;
        }
    }
    for (uint32_t index = 0; index < 12; ++index) {
        if (readHudWord(memory, owner + 0x1c8 + index * 4) == quad) {
            return 0x100000u;
        }
    }
    return 0;
}
}

"""


def apply_pal_hud_anchors(raw):
    if sha256(raw).hexdigest() != INPUT_SHA256:
        raise ValueError(f"{BODY_NAME} does not match the reviewed PAL HUD source")
    text = raw.decode("utf-8").replace("\r\n", "\n")
    marker = "// Function: FUN_005205d8"
    if text.count(marker) != 1:
        raise ValueError(f"{BODY_NAME} does not have the expected function marker")
    text = text.replace(marker, HUD_CODE + marker, 1)

    # Apply the flags only while evaluating the six original mask tests.
    # The game's source register and its copy in the quad stay intact.
    for pc in MASK_TESTS:
        line = f"    ctx->pc = 0x{pc:x}u;\n"
        original = line + "    SET_GPR_U64(ctx, 15, GPR_U64(ctx, 23) & GPR_U64(ctx, 15));"
        patched = (line + "    SET_GPR_U64(ctx, 15, (GPR_U64(ctx, 23) | mainHudLeftAnchor(rdram, ctx)"
                   " | gadgetHudRightAnchor(rdram, ctx)) & GPR_U64(ctx, 15));")
        if text.count(original) != 1:
            raise ValueError(f"{BODY_NAME} does not have a unique mask test at 0x{pc:x}")
        text = text.replace(original, patched, 1)

    output = text.replace("\n", "\r\n").encode("utf-8")
    if sha256(output).hexdigest() != OUTPUT_SHA256:
        raise ValueError(f"{BODY_NAME} does not match the checked widescreen build")
    return output

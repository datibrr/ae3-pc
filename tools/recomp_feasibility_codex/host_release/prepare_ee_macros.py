"""Reproduce the checked compact EE macros from a local Host source replay."""
import argparse
import hashlib
import json
from pathlib import Path


HEADER = Path("ps2xRuntime/include/ps2_runtime_macros.h")
BASE_SHA = "d2c2462b28f9f9a57f3b02d40d4bf75632d130f78728e3efae972cec90d99006"
COMPACT_SHA = "dcac588c0c63b8055bcd77196e01a670318d0c9c5bfcb754b12820b89562fd5e"
READ_BEGIN = b"static inline __m128i Ps2FastRead128"
READ_END = b"static inline void Ps2FastWrite8"
LOW64_BEFORE = (
    b"ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), "
    b"_mm_castsi128_pd(new_low)));"
)
LOW64_AFTER = b"_mm_storel_epi64(&ctx->r[reg], new_low);"

COMPACT_READ = """#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static inline __m128i Ps2ReadWrapped128(const uint8_t *rdram, uint32_t offset)
{
    alignas(16) uint8_t wrapped[sizeof(__m128i)];
    for (uint32_t i = 0; i < sizeof(__m128i); ++i)
    {
        wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
    }
    __m128i value;
    std::memcpy(&value, wrapped, sizeof(value));
    return value;
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static inline __m128i Ps2FastRead128(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        return Ps2ReadWrapped128(rdram, offset);
    }

    __m128i value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

""".encode("ascii").replace(b"\n", b"\r\n")


def compact(before):
    if hashlib.sha256(before).hexdigest() != BASE_SHA:
        raise ValueError(f"Unexpected Host replay header, expected SHA-256 {BASE_SHA}")
    if any(before.count(marker) != 1 for marker in (READ_BEGIN, READ_END, LOW64_BEFORE)):
        raise ValueError("Expected one read helper and one low-register store")
    start = before.index(READ_BEGIN)
    stop = before.index(READ_END, start)
    after = (before[:start] + COMPACT_READ + before[stop:]).replace(LOW64_BEFORE, LOW64_AFTER)
    if hashlib.sha256(after).hexdigest() != COMPACT_SHA:
        raise ValueError(f"Unexpected result, expected SHA-256 {COMPACT_SHA}")
    return after


def prepare(host_source, output):
    source = host_source / HEADER
    before = source.read_bytes()
    after = compact(before)
    output.mkdir(parents=True, exist_ok=False)
    target = output / HEADER.name
    target.write_bytes(after)
    (output / "report.json").write_text(json.dumps({
        "complete": True,
        "source": {"path": str(source), "sha256": BASE_SHA, "bytes": len(before)},
        "runtime_macros": {"path": str(target), "sha256": COMPACT_SHA, "bytes": len(after)},
    }, indent=2) + "\n", encoding="utf-8")
    print(target)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-source", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        prepare(args.host_source.resolve(strict=True), args.out.resolve())
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")

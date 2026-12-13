#ifndef AE3_NATIVE_ABI_H
#define AE3_NATIVE_ABI_H

#include <stdint.h>

#if defined(_WIN32) && defined(AE3_NATIVE_DLL_BUILD)
#define AE3_NATIVE_API __declspec(dllexport)
#else
#define AE3_NATIVE_API
#endif

#ifdef __cplusplus
struct R5900Context;
class PS2Runtime;
#else
typedef struct R5900Context R5900Context;
typedef struct PS2Runtime PS2Runtime;
#endif

typedef void (*Ae3NativeFunctionV1)(uint8_t *, R5900Context *, PS2Runtime *);

#pragma pack(push, 8)
typedef struct Ae3NativeEntryV1
{
    uint32_t ee_address;
    uint32_t reserved;
    Ae3NativeFunctionV1 function;
} Ae3NativeEntryV1;

typedef struct Ae3NativeDescriptorV1
{
    uint32_t version;
    uint32_t descriptor_bytes;
    uint8_t elf_sha256[32];
    uint8_t public_headers_sha256[32];
    uint32_t context_bytes;
    uint32_t context_alignment;
    uint32_t entry_count;
    uint32_t reserved;
    const Ae3NativeEntryV1 *entries;
} Ae3NativeDescriptorV1;
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif
#ifdef __cplusplus
typedef const Ae3NativeDescriptorV1 *(*Ae3GetNativeDescriptorV1Fn)(void) noexcept(false);
#else
typedef const Ae3NativeDescriptorV1 *(*Ae3GetNativeDescriptorV1Fn)(void);
#endif
// The DLL exports precisely this C symbol; it never starts a guest body here.
#ifdef __cplusplus
AE3_NATIVE_API const Ae3NativeDescriptorV1 *ae3GetNativeDescriptorV1(void) noexcept(false);
#else
AE3_NATIVE_API const Ae3NativeDescriptorV1 *ae3GetNativeDescriptorV1(void);
#endif
#ifdef __cplusplus
}
#endif

#endif

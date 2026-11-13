#ifndef PS2_RUNTIME_MACROS_H
#define PS2_RUNTIME_MACROS_H
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <bit>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX intrinsics
#endif

#include "ps2_runtime.h"

static inline int32_t Ps2ExtractEpi32(__m128i v, int index)
{
    switch (index & 3)
    {
    case 0:
        return _mm_extract_epi32(v, 0);
    case 1:
        return _mm_extract_epi32(v, 1);
    case 2:
        return _mm_extract_epi32(v, 2);
    default:
        return _mm_extract_epi32(v, 3);
    }
}

static inline int64_t Ps2ExtractEpi64(__m128i v, int index)
{
    if ((index & 1) == 0)
    {
        return _mm_cvtsi128_si64(v);
    }
    else
    {
        return _mm_extract_epi64(v, 1);
    }
}

static inline uint32_t ps2_clz32(uint32_t x)
{
    return static_cast<uint32_t>(std::countl_zero(x));
}

static inline uint64_t Ps2HiLoToU64(uint64_t hi, uint64_t lo)
{
    return ((hi & 0xFFFFFFFFull) << 32) | (lo & 0xFFFFFFFFull);
}

static inline uint64_t Ps2SignExt32ToU64(uint32_t v)
{
    return (uint64_t)(int64_t)(int32_t)v;
}

// PLZCW: Count leading bits that match the sign bit, minus 1.
// For positive values: count leading zeros minus 1 (excludes sign bit).
// For negative values: count leading ones minus 1 (excludes sign bit).
// Special cases: 0x00000000 -> 31, 0xFFFFFFFF -> 31.
static inline uint32_t ps2_plzcw32(uint32_t x)
{
    if (x == 0 || x == 0xFFFFFFFF)
        return 31;
    if (x & 0x80000000u)
        x = ~x; // If sign bit set, invert to count leading ones as zeros
    return static_cast<uint32_t>(std::countl_zero(x)) - 1;
}

#define PS2_BLENDV_PS(a, b, mask) _mm_blendv_ps((a), (b), (mask))
#define PS2_MIN_EPI32(a, b) _mm_min_epi32((a), (b))
#define PS2_MAX_EPI32(a, b) _mm_max_epi32((a), (b))
#define PS2_SHUFFLE_EPI8(v, mask) _mm_shuffle_epi8((v), (mask))

#define PS2_EXTRACT_EPI32(v, i) Ps2ExtractEpi32((v), (i))
#define PS2_EXTRACT_EPI64(v, i) Ps2ExtractEpi64((v), (i))

#define PS2_EXTRACT_EPI32_0(v) Ps2ExtractEpi32((v), 0)
#define PS2_EXTRACT_EPI32_1(v) Ps2ExtractEpi32((v), 1)
#define PS2_EXTRACT_EPI32_2(v) Ps2ExtractEpi32((v), 2)
#define PS2_EXTRACT_EPI32_3(v) Ps2ExtractEpi32((v), 3)

#define PS2_EXTRACT_EPI64_0(v) Ps2ExtractEpi64((v), 0)
#define PS2_EXTRACT_EPI64_1(v) Ps2ExtractEpi64((v), 1)

// Basic MIPS arithmetic operations
#define ADD32(a, b) ((uint32_t)((a) + (b)))
#define ADD32_OV(rs, rt, result32, overflow)              \
    do                                                    \
    {                                                     \
        int32_t _a = (int32_t)(rs);                       \
        int32_t _b = (int32_t)(rt);                       \
        int32_t _r = _a + _b;                             \
        overflow = (((_a ^ _b) >= 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                          \
    } while (0);
#define SUB32(a, b) ((uint32_t)((a) - (b)))
#define SUB32_OV(rs, rt, result32, overflow)             \
    do                                                   \
    {                                                    \
        int32_t _a = (int32_t)(rs);                      \
        int32_t _b = (int32_t)(rt);                      \
        int32_t _r = _a - _b;                            \
        overflow = (((_a ^ _b) < 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                         \
    } while (0);
#define MUL32(a, b) ((uint32_t)((a) * (b)))
#define DIV32(a, b) ((uint32_t)((a) / (b)))
#define AND32(a, b) ((uint32_t)((a) & (b)))
#define OR32(a, b) ((uint32_t)((a) | (b)))
#define XOR32(a, b) ((uint32_t)((a) ^ (b)))
#define NOR32(a, b) ((uint32_t)(~((a) | (b))))
#define SLL32(a, b) ((uint32_t)((a) << (b)))
#define SRL32(a, b) ((uint32_t)((a) >> (b)))
#define SRA32(a, b) ((uint32_t)((int32_t)(a) >> (b)))
#define SLT32(a, b) ((uint32_t)((int32_t)(a) < (int32_t)(b) ? 1 : 0))
#define SLTU32(a, b) ((uint32_t)((a) < (b) ? 1 : 0))

// PS2-specific 128-bit MMI operations
#define PS2_PEXTLW(a, b) _mm_unpacklo_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUW(a, b) _mm_unpackhi_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLH(a, b) _mm_unpacklo_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUH(a, b) _mm_unpackhi_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLB(a, b) _mm_unpacklo_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUB(a, b) _mm_unpackhi_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PADDW(a, b) _mm_add_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSUBW(a, b) _mm_sub_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PMAXW(a, b) PS2_MAX_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PMINW(a, b) PS2_MIN_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PADDH(a, b) _mm_add_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PSUBH(a, b) _mm_sub_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMAXH(a, b) _mm_max_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMINH(a, b) _mm_min_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PADDB(a, b) _mm_add_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PSUBB(a, b) _mm_sub_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PAND(a, b) _mm_and_si128((__m128i)(a), (__m128i)(b))
#define PS2_POR(a, b) _mm_or_si128((__m128i)(a), (__m128i)(b))
#define PS2_PXOR(a, b) _mm_xor_si128((__m128i)(a), (__m128i)(b))
#define PS2_PNOR(a, b) _mm_xor_si128(_mm_or_si128((__m128i)(a), (__m128i)(b)), _mm_set1_epi32(0xFFFFFFFF))

// PS2 VU (Vector Unit) operations
#define PS2_VADD(a, b) _mm_add_ps((__m128)(a), (__m128)(b))
#define PS2_VSUB(a, b) _mm_sub_ps((__m128)(a), (__m128)(b))
#define PS2_VMUL(a, b) _mm_mul_ps((__m128)(a), (__m128)(b))
#define PS2_VDIV(a, b) _mm_div_ps((__m128)(a), (__m128)(b))
#define PS2_VMULQ(a, q) _mm_mul_ps((__m128)(a), _mm_set1_ps(q))
#define PS2_VBLEND(a, b, mask) PS2_BLENDV_PS((__m128)(a), (__m128)(b), (__m128)(mask))

// LOCAL PATCH: VU0 macro-mode flag and division semantics (the translated code used to leave the MAC flags at 0, so
// the clip tests that read them with `cfc2 $vi17` never saw a vertex outside the near plane, and x/0 gave 0).
// MAC flag layout: zero bits 3..0 = X..W, sign bits 7..4, underflow 11..8, overflow 15..12.
// PS2X_VU0_MAC=0 turns the update off (for bisecting problems); read once.
static inline bool ps2_vu0_mac_enabled()
{
    static const bool s_enabled = []()
    {
        const char *value = std::getenv("PS2X_VU0_MAC");
        return !(value && value[0] == '0');
    }();
    return s_enabled;
}

static inline void ps2_vu0_mac_update(uint32_t *macFlags, uint16_t *status, __m128 res, __m128i mask)
{
    if (!ps2_vu0_mac_enabled())
        return;
    // Branch-free: classify the four lanes with SIMD, then move the lane bits (x = lane 0) to MAC bit 3 - lane.
    static const uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const __m128i bits = _mm_castps_si128(res);
    const __m128i expo = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
    const __m128i isZero = _mm_cmpeq_epi32(expo, _mm_setzero_si128());  // zero or denormal (flushed)
    const __m128i isSpecial = _mm_cmpeq_epi32(expo, _mm_set1_epi32(0xFF)); // inf/nan -> overflow
    const __m128i negative = _mm_srai_epi32(bits, 31);
    const __m128i noMantissa = _mm_cmpeq_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x007FFFFF)), _mm_setzero_si128());
    const unsigned zero = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(isZero, mask))));
    const unsigned sign = static_cast<unsigned>(
        _mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(_mm_andnot_si128(isZero, negative), mask))));
    const unsigned under = static_cast<unsigned>(
        _mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(_mm_andnot_si128(noMantissa, isZero), mask))));
    const unsigned over = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(isSpecial, mask))));
    const uint32_t mac = static_cast<uint32_t>(kReverse4[zero]) | (static_cast<uint32_t>(kReverse4[sign]) << 4) |
                         (static_cast<uint32_t>(kReverse4[under]) << 8) | (static_cast<uint32_t>(kReverse4[over]) << 12);
    *macFlags = mac;
    const uint32_t z = zero ? 1u : 0u;
    const uint32_t s = sign ? 1u : 0u;
    const uint32_t u = under ? 1u : 0u;
    const uint32_t o = over ? 1u : 0u;
    uint32_t st = *status;
    st = (st & ~0x000Fu) | z | (s << 1) | (u << 2) | (o << 3);
    st |= (z << 6) | (s << 7) | (u << 8) | (o << 9);
    *status = static_cast<uint16_t>(st);
}
#define PS2_VU0_MAC(ctx, res, mask) ps2_vu0_mac_update(&(ctx)->vu0_mac_flags, &(ctx)->vu0_status, (res), (mask))

static inline float ps2_vu_max_float(bool negative)
{
    const uint32_t bits = negative ? 0xFF7FFFFFu : 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static inline float ps2_vu0_div(float fs, float ft)
{
    uint32_t a;
    uint32_t b;
    std::memcpy(&a, &fs, sizeof(a));
    std::memcpy(&b, &ft, sizeof(b));
    if (((b >> 23) & 0xFFu) == 0u) // divisor is zero (or denormal): +-max float, sign from both operands
        return ps2_vu_max_float(((a ^ b) & 0x80000000u) != 0u);
    const float q = fs / ft;
    uint32_t qb;
    std::memcpy(&qb, &q, sizeof(qb));
    return ((qb >> 23) & 0xFFu) == 0xFFu ? ps2_vu_max_float((qb & 0x80000000u) != 0u) : q;
}

static inline float ps2_vu0_sqrt(float ft)
{
    return sqrtf(fabsf(ft));
}

static inline float ps2_vu0_rsqrt(float fs, float ft)
{
    return ps2_vu0_div(fs, sqrtf(fabsf(ft)));
}

// Memory access helpers - Hybrid Fast/Slow Path
// Fast path: Direct RDRAM access (masked).
// Slow path: Full runtime->Load/Store

static inline bool Ps2FastRangeIsContiguous(uint32_t offset, uint32_t bytes)
{
    return offset <= (PS2_RAM_SIZE - bytes);
}

static inline uint8_t Ps2FastRead8(const uint8_t *rdram, uint32_t addr)
{
    return rdram[addr & PS2_RAM_MASK];
}

static inline uint16_t Ps2FastRead16(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint16_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint16_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline uint32_t Ps2FastRead32(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint32_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint32_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline uint64_t Ps2FastRead64(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint64_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint64_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline __m128i Ps2FastRead128(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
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

    __m128i value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline void Ps2FastWrite8(uint8_t *rdram, uint32_t addr, uint8_t value)
{
    rdram[addr & PS2_RAM_MASK] = value;
}

static inline void Ps2FastWrite16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite32(uint8_t *rdram, uint32_t addr, uint32_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite128(uint8_t *rdram, uint32_t addr, __m128i value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        alignas(16) uint8_t wrapped[sizeof(__m128i)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(__m128i); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

#define FAST_READ8(addr) Ps2FastRead8(rdram, (uint32_t)(addr))
#define FAST_READ16(addr) Ps2FastRead16(rdram, (uint32_t)(addr))
#define FAST_READ32(addr) Ps2FastRead32(rdram, (uint32_t)(addr))
#define FAST_READ64(addr) Ps2FastRead64(rdram, (uint32_t)(addr))
#define FAST_READ128(addr) Ps2FastRead128(rdram, (uint32_t)(addr))

#define FAST_WRITE8(addr, val) Ps2FastWrite8(rdram, (uint32_t)(addr), (uint8_t)(val))
#define FAST_WRITE16(addr, val) Ps2FastWrite16(rdram, (uint32_t)(addr), (uint16_t)(val))
#define FAST_WRITE32(addr, val) Ps2FastWrite32(rdram, (uint32_t)(addr), (uint32_t)(val))
#define FAST_WRITE64(addr, val) Ps2FastWrite64(rdram, (uint32_t)(addr), (uint64_t)(val))
#define FAST_WRITE128(addr, val) Ps2FastWrite128(rdram, (uint32_t)(addr), (val))

#define READ8(addr) ([&]() -> uint8_t {                       \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load8(rdram, ctx, _addr)                   \
        : FAST_READ8(_addr); }())

#define READ16(addr) ([&]() -> uint16_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load16(rdram, ctx, _addr)                  \
        : FAST_READ16(_addr); }())

#define READ32(addr) ([&]() -> uint32_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load32(rdram, ctx, _addr)                  \
        : FAST_READ32(_addr); }())

#define READ64(addr) ([&]() -> uint64_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load64(rdram, ctx, _addr)                  \
        : FAST_READ64(_addr); }())

#define READ128(addr) ([&]() -> __m128i {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load128(rdram, ctx, _addr)                 \
        : FAST_READ128(_addr); }())

#define WRITE8(addr, val)                                                            \
    do                                                                               \
    {                                                                                \
        uint32_t _addr = (addr);                                                     \
        if (PS2Runtime::isSpecialAddress(_addr))                                     \
            runtime->Store8(rdram, ctx, _addr, (val));                               \
        else                                                                         \
        {                                                                            \
            ps2TraceGuestWrite(rdram, _addr, 1u, (uint8_t)(val), 0u, "WRITE8", ctx); \
            FAST_WRITE8(_addr, (val));                                               \
        }                                                                            \
    } while (0)

#define WRITE16(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store16(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 2u, (uint16_t)(val), 0u, "WRITE16", ctx); \
            FAST_WRITE16(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE32(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store32(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 4u, (uint32_t)(val), 0u, "WRITE32", ctx); \
            FAST_WRITE32(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE64(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store64(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 8u, (uint64_t)(val), 0u, "WRITE64", ctx); \
            FAST_WRITE64(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE128(addr, val)                                                          \
    do                                                                               \
    {                                                                                \
        uint32_t _addr = (addr);                                                     \
        __m128i _value = (val);                                                      \
        if (PS2Runtime::isSpecialAddress(_addr))                                     \
            runtime->Store128(rdram, ctx, _addr, _value);                            \
        else                                                                         \
        {                                                                            \
            const uint64_t _lo = static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(_value)); \
            const uint64_t _hi = static_cast<uint64_t>(PS2_EXTRACT_EPI64_1(_value)); \
            ps2TraceGuestWrite(rdram, _addr, 16u, _lo, _hi, "WRITE128", ctx);        \
            FAST_WRITE128(_addr, _value);                                            \
        }                                                                            \
    } while (0)

// Packed Compare Greater Than (PCGT)
#define PS2_PCGTW(a, b) _mm_cmpgt_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCGTH(a, b) _mm_cmpgt_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCGTB(a, b) _mm_cmpgt_epi8((__m128i)(a), (__m128i)(b))

// Packed Add with Signed Saturation Word (PADDSW)
inline __m128i ps2_paddsw(__m128i a, __m128i b)
{

    __m128i sum = _mm_add_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, sum),
                                     _mm_xor_si128(b, sum));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(sum, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, sum));
    #endif
}
#define PS2_PADDSW(a, b) ps2_paddsw((__m128i)(a), (__m128i)(b))

// Packed Subtract with Signed Saturation Word (PSUBSW)
inline __m128i ps2_psubsw(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, b),
                                     _mm_xor_si128(a, diff));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(diff, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, diff));
    #endif

}
#define PS2_PSUBSW(a, b) ps2_psubsw((__m128i)(a), (__m128i)(b))

// Packed Compare Equal (PCEQ)
#define PS2_PCEQW(a, b) _mm_cmpeq_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCEQH(a, b) _mm_cmpeq_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCEQB(a, b) _mm_cmpeq_epi8((__m128i)(a), (__m128i)(b))

// Packed Absolute (PABS)
#define PS2_PABSW(a) _mm_abs_epi32((__m128i)(a))
#define PS2_PABSH(a) _mm_abs_epi16((__m128i)(a))
#define PS2_PABSB(a) _mm_abs_epi8((__m128i)(a))

// Packed Pack (PPAC) - Packs larger elements into smaller ones
inline __m128i ps2_paddu32(__m128i a, __m128i b)
{
    __m128i sum = _mm_add_epi32(a, b);
    __m128i overflow = _mm_cmpgt_epi32(_mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)),
                                       _mm_xor_si128(sum, _mm_set1_epi32(INT32_MIN)));
    return _mm_or_si128(sum, overflow); // overflow lanes become all-1s
}
inline __m128i ps2_psubu32(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Underflow if a < b (unsigned). Clamp to 0.
    __m128i underflow = _mm_cmpgt_epi32(_mm_xor_si128(b, _mm_set1_epi32(INT32_MIN)),
                                        _mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)));
    return _mm_andnot_si128(underflow, diff); // underflow lanes become 0
}

inline __m128i ps2_ppacw(__m128i rs, __m128i rt)
{
    // rs = [rs3 rs2 rs1 rs0], rt = [rt3 rt2 rt1 rt0]
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(rt), _mm_castsi128_ps(rs), _MM_SHUFFLE(2, 0, 2, 0)));
}
#define PS2_PPACW(a, b) ps2_ppacw((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppach(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 1, 4, 5, 8, 9, 12, 13,  // from rt: halfwords 0,2,4,6
        0, 1, 4, 5, 8, 9, 12, 13); // from rs: halfwords 0,2,4,6
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACH(a, b) ps2_ppach((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppacb(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14,  // from rt: bytes 0,2,4,6,8,10,12,14
        0, 2, 4, 6, 8, 10, 12, 14); // from rs
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACB(a, b) ps2_ppacb((__m128i)(a), (__m128i)(b))

// Packed Interleave (PINT)
#define PS2_PINTH(a, b) _mm_unpacklo_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))
#define PS2_PINTEH(a, b) _mm_unpackhi_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))

// Packed Multiply-Add (PMADD)
#define PS2_PMADDW(a, b) _mm_add_epi32(_mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(1, 0, 3, 2)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(1, 0, 3, 2))), _mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0))))

// Packed Variable Shifts
#define PS2_PSLLVW(a, b) _mm_custom_sllv_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSRLVW(a, b) _mm_custom_srlv_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSRAVW(a, b) _mm_custom_srav_epi32((__m128i)(a), (__m128i)(b))

inline __m128i _mm_custom_sllv_epi32(__m128i a, __m128i count)
{
    alignas(16) int32_t a_arr[4];
    alignas(16) int32_t count_arr[4];
    alignas(16) int32_t result[4];

    std::memcpy(a_arr, &a, sizeof(a));
    std::memcpy(count_arr, &count, sizeof(count));

    for (int i = 0; i < 4; i++)
    {
        result[i] = a_arr[i] << (count_arr[i] & 0x1F);
    }

    __m128i out;
    std::memcpy(&out, result, sizeof(out));
    return out;
}

inline __m128i _mm_custom_srlv_epi32(__m128i a, __m128i count)
{
    int32_t a_arr[4], count_arr[4], result[4];
    _mm_storeu_si128((__m128i *)a_arr, a);
    _mm_storeu_si128((__m128i *)count_arr, count);
    for (int i = 0; i < 4; i++)
    {
        result[i] = (uint32_t)a_arr[i] >> (count_arr[i] & 0x1F);
    }
    return _mm_loadu_si128((__m128i *)result);
}

inline __m128i _mm_custom_srav_epi32(__m128i a, __m128i count)
{
    int32_t a_arr[4], count_arr[4], result[4];
    _mm_storeu_si128((__m128i *)a_arr, a);
    _mm_storeu_si128((__m128i *)count_arr, count);
    for (int i = 0; i < 4; i++)
    {
        result[i] = a_arr[i] >> (count_arr[i] & 0x1F);
    }
    return _mm_loadu_si128((__m128i *)result);
}

// PMFHL function implementations
inline __m128i ps2_u64_to_epi64_pair(uint64_t value)
{
    return _mm_set1_epi64x(static_cast<long long>(value));
}

#define PS2_PMFHL_LW(hi, lo) _mm_unpacklo_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_UW(hi, lo) _mm_unpackhi_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_SLW(hi, lo) _mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_LH(hi, lo) _mm_shuffle_epi32(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0))
#define PS2_PMFHL_SH(hi, lo) _mm_shufflehi_epi16(_mm_shufflelo_epi16(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0)), _MM_SHUFFLE(3, 1, 2, 0))

// FPU (COP1) operations
#define FPU_SET_ACC(ctx, res) (ctx->f_acc = res)
#define FPU_ADD_S(a, b) ((float)(a) + (float)(b))
#define FPU_SUB_S(a, b) ((float)(a) - (float)(b))
#define FPU_MUL_S(a, b) ((float)(a) * (float)(b))
#define FPU_DIV_S(a, b) ((float)(a) / (float)(b))
#define FPU_SQRT_S(a) sqrtf((float)(a))
#define FPU_ABS_S(a) fabsf((float)(a))
#define FPU_MOV_S(a) ((float)(a))
#define FPU_NEG_S(a) (-(float)(a))
#define FPU_ROUND_L_S(a) ((int64_t)roundf((float)(a)))
#define FPU_TRUNC_L_S(a) ((int64_t)(float)(a))
#define FPU_CEIL_L_S(a) ((int64_t)ceilf((float)(a)))
#define FPU_FLOOR_L_S(a) ((int64_t)floorf((float)(a)))
#define FPU_ROUND_W_S(a) ((int32_t)nearbyintf((float)(a)))
#define FPU_TRUNC_W_S(a) ((int32_t)(float)(a))
#define FPU_CEIL_W_S(a) ((int32_t)ceilf((float)(a)))
#define FPU_FLOOR_W_S(a) ((int32_t)floorf((float)(a)))
#define FPU_CVT_S_W(a) ((float)(int32_t)(a))
#define FPU_CVT_S_L(a) ((float)(int64_t)(a))
// The EE FPU only rounds toward zero: CVT.W.S truncates regardless of the host
// rounding mode, and values with |x| >= 2^31 saturate to INT32_MAX/INT32_MIN.
inline int32_t ps2_fpu_cvt_w_s(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    if ((bits & 0x7F800000u) >= 0x4F000000u)
        return (bits & 0x80000000u) != 0u ? INT32_MIN : INT32_MAX;
    return static_cast<int32_t>(value);
}
#define FPU_CVT_W_S(a) ps2_fpu_cvt_w_s((float)(a))

// The EE FPU has no infinities or NaNs. Division by zero (or a denormal, which
// it treats as zero) returns +-FLT_MAX with the quotient's sign and raises D
// (I for 0/0); square roots of negative values use |x| and raise I.
constexpr uint32_t kPs2FpuFlagsInvalid = 0x00020040u; // I | SI
constexpr uint32_t kPs2FpuFlagsDivide = 0x00010020u;  // D | SD

inline float ps2_fpu_signed_max(uint32_t sign)
{
    const uint32_t bits = (sign & 0x80000000u) | 0x7F7FFFFFu;
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline float ps2_fpu_div_s(R5900Context *ctx, float num, float den)
{
    uint32_t n, d;
    std::memcpy(&n, &num, sizeof(n));
    std::memcpy(&d, &den, sizeof(d));
    if ((d & 0x7F800000u) == 0u)
    {
        ctx->fcr31 |= (n & 0x7F800000u) == 0u ? kPs2FpuFlagsInvalid : kPs2FpuFlagsDivide;
        return ps2_fpu_signed_max(n ^ d);
    }
    return num / den;
}

inline float ps2_fpu_sqrt_s(R5900Context *ctx, float value)
{
    uint32_t v;
    std::memcpy(&v, &value, sizeof(v));
    if ((v & 0x7F800000u) == 0u)
    {
        const uint32_t zero = v & 0x80000000u;
        float result;
        std::memcpy(&result, &zero, sizeof(result));
        return result;
    }
    if ((v & 0x80000000u) != 0u)
    {
        ctx->fcr31 |= kPs2FpuFlagsInvalid;
        return std::sqrt(std::fabs(value));
    }
    return std::sqrt(value);
}

inline float ps2_fpu_rsqrt_s(R5900Context *ctx, float num, float den)
{
    uint32_t n, d;
    std::memcpy(&n, &num, sizeof(n));
    std::memcpy(&d, &den, sizeof(d));
    if ((d & 0x7F800000u) == 0u)
    {
        ctx->fcr31 |= kPs2FpuFlagsDivide;
        return ps2_fpu_signed_max(n ^ d);
    }
    if ((d & 0x80000000u) != 0u)
    {
        ctx->fcr31 |= kPs2FpuFlagsInvalid;
        return num / std::sqrt(std::fabs(den));
    }
    return num / std::sqrt(den);
}
#define FPU_CVT_L_S(a) ((int64_t)(float)(a))
#define FPU_C_F_S(a, b) (0)
#define FPU_C_UN_S(a, b) (isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_EQ_S(a, b) ((float)(a) == (float)(b))
#define FPU_C_UEQ_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_OLT_S(a, b) ((float)(a) < (float)(b))
#define FPU_C_ULT_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_OLE_S(a, b) ((float)(a) <= (float)(b))
#define FPU_C_ULE_S(a, b) ((float)(a) <= (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_SF_S(a, b) (0)
#define FPU_C_NGLE_S(a, b) (isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_SEQ_S(a, b) ((float)(a) == (float)(b))
#define FPU_C_NGL_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_LT_S(a, b) ((float)(a) < (float)(b))
#define FPU_C_NGE_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_LE_S(a, b) ((float)(a) <= (float)(b))
#define FPU_C_NGT_S(a, b) ((float)(a) <= (float)(b) || isnan((float)(a)) || isnan((float)(b)))

// QFSRV: Quadword Funnel Shift Right Variable
// Concatenates rs || rt (256 bits) and right-shifts by SA bits, taking lower 128 bits.
inline __m128i ps2_qfsrv(__m128i rs, __m128i rt, uint32_t sa)
{
    if (sa == 0)
        return rt;
    if (sa >= 128)
    {
        if (sa >= 256)
            return _mm_setzero_si128();
        uint32_t shift = sa - 128;
        if (shift == 0)
            return rs;
        // Shift rs right by (sa-128) bits
        uint32_t byteShift = shift / 8;
        uint32_t bitShift = shift % 8;
        // Byte shift rs right
        alignas(16) uint8_t buf[16] = {};
        alignas(16) uint8_t src[16];
        _mm_store_si128((__m128i *)src, rs);
        for (uint32_t i = 0; i + byteShift < 16; i++)
            buf[i] = src[i + byteShift];
        __m128i result = _mm_load_si128((__m128i *)buf);
        if (bitShift > 0)
            result = _mm_or_si128(_mm_srli_epi64(result, bitShift),
                                  _mm_slli_epi64(_mm_bsrli_si128(result, 8), 64 - bitShift));
        return result;
    }
    // sa is 1..127: result = (rs || rt) >> sa, lower 128 bits
    uint32_t byteShift = sa / 8;
    uint32_t bitShift = sa % 8;
    alignas(16) uint8_t combined[32];
    _mm_store_si128((__m128i *)(combined), rt);      // low 128 bits
    _mm_store_si128((__m128i *)(combined + 16), rs); // high 128 bits
    // Shift right by byteShift bytes
    alignas(16) uint8_t shifted[16];
    for (uint32_t i = 0; i < 16; i++)
        shifted[i] = (i + byteShift < 32) ? combined[i + byteShift] : 0;
    __m128i result = _mm_load_si128((__m128i *)shifted);
    if (bitShift > 0)
    {
        uint8_t extra = (byteShift + 16 < 32) ? combined[byteShift + 16] : 0;
        __m128i hi_byte = _mm_insert_epi8(_mm_setzero_si128(), extra, 15);
        alignas(16) uint8_t src32[32];
        for (uint32_t i = 0; i < 32; i++)
            src32[i] = combined[i];
        uint64_t lo0, lo1, hi0, hi1;
        std::memcpy(&lo0, src32, 8);
        std::memcpy(&lo1, src32 + 8, 8);
        std::memcpy(&hi0, src32 + 16, 8);
        std::memcpy(&hi1, src32 + 24, 8);
        // 256-bit right shift by sa bits
        uint64_t r0, r1;
        if (sa < 64)
        {
            r0 = (lo0 >> sa) | (lo1 << (64 - sa));
            r1 = (lo1 >> sa) | (hi0 << (64 - sa));
        }
        else if (sa < 128)
        {
            uint32_t s = sa - 64;
            if (s == 0)
            {
                r0 = lo1;
                r1 = hi0;
            }
            else
            {
                r0 = (lo1 >> s) | (hi0 << (64 - s));
                r1 = (hi0 >> s) | (hi1 << (64 - s));
            }
        }
        else
        {
            r0 = 0;
            r1 = 0; // handled above
        }
        result = _mm_set_epi64x((long long)r1, (long long)r0);
    }
    return result;
}
#define PS2_QFSRV(rs, rt, sa) ps2_qfsrv((__m128i)(rs), (__m128i)(rt), (uint32_t)(sa))
#define PS2_PCPYLD(rs, rt) _mm_unpacklo_epi64(rt, rs)
// LOCAL FIX: these three shuffles were wrong (checked against the R5900 definitions):
//   PEXEH: halfwords 0<->2 and 4<->6 swap (1,3,5,7 stay)   PEXEW: words 0<->2 swap (1,3 stay)
//   PROT3W: words 0..2 rotate (w0,w1,w2) -> (w1,w2,w0), word 3 stays
#define PS2_PEXEH(rs) _mm_shufflelo_epi16(_mm_shufflehi_epi16(rs, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2))
#define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 1, 2))
#define PS2_PROT3W(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 2, 1))

// Additional VU0 operations
#define PS2_VSQRT(x) sqrtf(x)
#define PS2_VRSQRT(x) (1.0f / sqrtf(x))

#define GPR_U32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0U : static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx])))
#define GPR_S32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0 : PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx]))
#define GPR_U64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0ULL : static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx])))
#define GPR_S64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0LL : PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx]))
#define GPR_VEC(ctx_ptr, reg_idx) ((reg_idx == 0) ? _mm_setzero_si128() : ctx_ptr->r[reg_idx])

static inline void Ps2SetGprLow64(R5900Context *ctx, int reg, __m128i new_low)
{
    if (reg != 0)
    {
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), _mm_castsi128_pd(new_low)));
    }
}

#define SET_GPR_U32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
                                                                          \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)


#define SET_GPR_ZE32(ctx_ptr, reg_idx, val)                               \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(uint32_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_S32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_U64(ctx_ptr, reg_idx, val)                       \
    do                                                           \
    {                                                            \
        if ((reg_idx) != 0)                                      \
        {                                                        \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);           \
        }                                                        \
    } while (0)

#define SET_GPR_S64(ctx_ptr, reg_idx, val) SET_GPR_U64(ctx_ptr, reg_idx, val)

#define SET_GPR_VEC(ctx_ptr, reg_idx, val) \
    do                                     \
    {                                      \
        if (reg_idx != 0)                  \
            ctx_ptr->r[reg_idx] = (val);   \
    } while (0)

// LOCAL FIX: the R5900 HI and LO registers are 128 bits wide (ctx->lo / ctx->hi hold bits 0-63, ctx->lo1 / ctx->hi1 bits
// 64-127, the same halves MULT1/DIV1 use). The halfword multiply(-add) instructions keep eight separate 32-bit sums in them
// and return four of them; the old code added all products into one 64-bit number (.hack's ccMorpher::Modify, the face
// and body morphs, came out wrong: the stretched polygons at the crystal and the broken mouth).
//   PMULTH/PMADDH/PMSUBH: LO.w0 (+/-)= a0*b0, LO.w1 = a1*b1, HI.w0 = a2*b2, HI.w1 = a3*b3,
//                          LO.w2 = a4*b4, LO.w3 = a5*b5, HI.w2 = a6*b6, HI.w3 = a7*b7;  rd = (LO.w0, HI.w0, LO.w2, HI.w2)
static inline __m128i ps2_pmulth_family(R5900Context *ctx, __m128i rs, __m128i rt, int mode /* 0 mult, 1 add, -1 sub */)
{
    alignas(16) int16_t a[8];
    alignas(16) int16_t b[8];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    _mm_store_si128(reinterpret_cast<__m128i *>(b), rt);
    uint32_t lo[4] = {static_cast<uint32_t>(ctx->lo), static_cast<uint32_t>(ctx->lo >> 32),
                      static_cast<uint32_t>(ctx->lo1), static_cast<uint32_t>(ctx->lo1 >> 32)};
    uint32_t hi[4] = {static_cast<uint32_t>(ctx->hi), static_cast<uint32_t>(ctx->hi >> 32),
                      static_cast<uint32_t>(ctx->hi1), static_cast<uint32_t>(ctx->hi1 >> 32)};
    uint32_t *dst[8] = {&lo[0], &lo[1], &hi[0], &hi[1], &lo[2], &lo[3], &hi[2], &hi[3]};
    for (int i = 0; i < 8; ++i)
    {
        const uint32_t p = static_cast<uint32_t>(static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]));
        *dst[i] = mode == 0 ? p : (mode > 0 ? *dst[i] + p : *dst[i] - p);
    }
    ctx->lo = static_cast<uint64_t>(lo[0]) | (static_cast<uint64_t>(lo[1]) << 32);
    ctx->lo1 = static_cast<uint64_t>(lo[2]) | (static_cast<uint64_t>(lo[3]) << 32);
    ctx->hi = static_cast<uint64_t>(hi[0]) | (static_cast<uint64_t>(hi[1]) << 32);
    ctx->hi1 = static_cast<uint64_t>(hi[2]) | (static_cast<uint64_t>(hi[3]) << 32);
    return _mm_set_epi32(static_cast<int>(hi[2]), static_cast<int>(lo[2]), static_cast<int>(hi[0]), static_cast<int>(lo[0]));
}

static inline void ps2_pmthi(R5900Context *ctx, __m128i v)
{
    ctx->hi = static_cast<uint64_t>(_mm_cvtsi128_si64(v));
    ctx->hi1 = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v, 8)));
}

static inline void ps2_pmtlo(R5900Context *ctx, __m128i v)
{
    ctx->lo = static_cast<uint64_t>(_mm_cvtsi128_si64(v));
    ctx->lo1 = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v, 8)));
}

// LOCAL FIX: the rest of the MMI multiply / divide family on the 128-bit HI/LO (word i of LO = bits 32i..32i+31 of
// lo:lo1, the same for HI). Per the EE core manual; the old translations summed lanes into one 64-bit number.
static inline void ps2_hilo_load(const R5900Context *ctx, uint32_t lo[4], uint32_t hi[4])
{
    lo[0] = static_cast<uint32_t>(ctx->lo); lo[1] = static_cast<uint32_t>(ctx->lo >> 32);
    lo[2] = static_cast<uint32_t>(ctx->lo1); lo[3] = static_cast<uint32_t>(ctx->lo1 >> 32);
    hi[0] = static_cast<uint32_t>(ctx->hi); hi[1] = static_cast<uint32_t>(ctx->hi >> 32);
    hi[2] = static_cast<uint32_t>(ctx->hi1); hi[3] = static_cast<uint32_t>(ctx->hi1 >> 32);
}
static inline void ps2_hilo_store(R5900Context *ctx, const uint32_t lo[4], const uint32_t hi[4])
{
    ctx->lo = static_cast<uint64_t>(lo[0]) | (static_cast<uint64_t>(lo[1]) << 32);
    ctx->lo1 = static_cast<uint64_t>(lo[2]) | (static_cast<uint64_t>(lo[3]) << 32);
    ctx->hi = static_cast<uint64_t>(hi[0]) | (static_cast<uint64_t>(hi[1]) << 32);
    ctx->hi1 = static_cast<uint64_t>(hi[2]) | (static_cast<uint64_t>(hi[3]) << 32);
}
// PMULTW / PMULTUW / PMADDW / PMADDUW / PMSUBW: words 0 and 2. mode 0 mult, 1 add, -1 sub. LO.d = sext(low half),
// HI.d = sext(high half) of each 64-bit result (the accumulated value is HI.w:LO.w of that lane); rd.d = the result.
static inline __m128i ps2_pmultw_family(R5900Context *ctx, __m128i rs, __m128i rt, bool isSigned, int mode)
{
    alignas(16) uint32_t a[4], b[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    _mm_store_si128(reinterpret_cast<__m128i *>(b), rt);
    uint32_t lo[4], hi[4];
    ps2_hilo_load(ctx, lo, hi);
    uint64_t out[2];
    for (int lane = 0; lane < 2; ++lane)
    {
        const int w = lane * 2;
        const uint64_t product = isSigned ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a[w])) *
                                                                  static_cast<int64_t>(static_cast<int32_t>(b[w])))
                                          : static_cast<uint64_t>(a[w]) * static_cast<uint64_t>(b[w]);
        const uint64_t acc = (static_cast<uint64_t>(hi[w]) << 32) | lo[w];
        const uint64_t r = mode == 0 ? product : mode > 0 ? acc + product : acc - product;
        lo[w] = static_cast<uint32_t>(r);
        lo[w + 1] = (static_cast<int32_t>(lo[w]) < 0) ? 0xFFFFFFFFu : 0u;
        hi[w] = static_cast<uint32_t>(r >> 32);
        hi[w + 1] = (static_cast<int32_t>(hi[w]) < 0) ? 0xFFFFFFFFu : 0u;
        out[lane] = r;
    }
    ps2_hilo_store(ctx, lo, hi);
    return _mm_set_epi64x(static_cast<long long>(out[1]), static_cast<long long>(out[0]));
}
// PDIVW / PDIVUW: words 0 and 2; LO.d = sext(quotient), HI.d = sext(remainder).
static inline void ps2_pdivw_family(R5900Context *ctx, __m128i rs, __m128i rt, bool isSigned)
{
    alignas(16) uint32_t a[4], b[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    _mm_store_si128(reinterpret_cast<__m128i *>(b), rt);
    uint32_t lo[4], hi[4];
    ps2_hilo_load(ctx, lo, hi);
    for (int w = 0; w < 4; w += 2)
    {
        uint32_t q, r;
        if (isSigned)
        {
            const int32_t n = static_cast<int32_t>(a[w]), d = static_cast<int32_t>(b[w]);
            if (d == 0) { q = n < 0 ? 1u : 0xFFFFFFFFu; r = static_cast<uint32_t>(n); }
            else if (d == -1 && n == INT32_MIN) { q = static_cast<uint32_t>(INT32_MIN); r = 0u; }
            else { q = static_cast<uint32_t>(n / d); r = static_cast<uint32_t>(n % d); }
        }
        else
        {
            if (b[w] == 0u) { q = 0xFFFFFFFFu; r = a[w]; }
            else { q = a[w] / b[w]; r = a[w] % b[w]; }
        }
        lo[w] = q; lo[w + 1] = static_cast<int32_t>(q) < 0 ? 0xFFFFFFFFu : 0u;
        hi[w] = r; hi[w + 1] = static_cast<int32_t>(r) < 0 ? 0xFFFFFFFFu : 0u;
    }
    ps2_hilo_store(ctx, lo, hi);
}
// PDIVBW: each word of rs by halfword 0 of rt; LO.w = quotients, HI.w = sext(16-bit remainders).
static inline void ps2_pdivbw(R5900Context *ctx, __m128i rs, __m128i rt)
{
    alignas(16) int32_t a[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    const int32_t d = static_cast<int16_t>(_mm_cvtsi128_si32(rt) & 0xFFFF);
    uint32_t lo[4], hi[4];
    for (int w = 0; w < 4; ++w)
    {
        if (d == 0) { lo[w] = a[w] < 0 ? 1u : 0xFFFFFFFFu; hi[w] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(a[w]))); }
        else if (d == -1 && a[w] == INT32_MIN) { lo[w] = static_cast<uint32_t>(INT32_MIN); hi[w] = 0u; }
        else { lo[w] = static_cast<uint32_t>(a[w] / d); hi[w] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(a[w] % d))); }
    }
    ps2_hilo_store(ctx, lo, hi);
}
// PHMADH / PHMSBH: rd.w0 = LO.w0 = h1*h1 +/- h0*h0, rd.w1 = HI.w0 = h3,h2, rd.w2 = LO.w2 = h5,h4, rd.w3 = HI.w2 = h7,h6.
static inline __m128i ps2_phmadh(R5900Context *ctx, __m128i rs, __m128i rt, bool subtract)
{
    alignas(16) int16_t a[8], b[8];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    _mm_store_si128(reinterpret_cast<__m128i *>(b), rt);
    uint32_t lo[4], hi[4];
    ps2_hilo_load(ctx, lo, hi);
    uint32_t r[4];
    for (int i = 0; i < 4; ++i)
    {
        const int32_t high = static_cast<int32_t>(a[2 * i + 1]) * b[2 * i + 1];
        const int32_t low = static_cast<int32_t>(a[2 * i]) * b[2 * i];
        r[i] = static_cast<uint32_t>(subtract ? high - low : high + low);
    }
    lo[0] = r[0]; hi[0] = r[1]; lo[2] = r[2]; hi[2] = r[3];
    ps2_hilo_store(ctx, lo, hi);
    return _mm_set_epi32(static_cast<int>(r[3]), static_cast<int>(r[2]), static_cast<int>(r[1]), static_cast<int>(r[0]));
}
static inline int32_t ps2_sat32(int64_t v) { return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : static_cast<int32_t>(v); }
static inline int16_t ps2_sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : static_cast<int16_t>(v); }
// PMFHL: 0 LW, 1 UW, 2 SLW, 3 LH, 4 SH.
static inline __m128i ps2_pmfhl(const R5900Context *ctx, int fmt)
{
    uint32_t lo[4], hi[4];
    ps2_hilo_load(ctx, lo, hi);
    switch (fmt)
    {
    case 0: return _mm_set_epi32(static_cast<int>(hi[2]), static_cast<int>(lo[2]), static_cast<int>(hi[0]), static_cast<int>(lo[0]));
    case 1: return _mm_set_epi32(static_cast<int>(hi[3]), static_cast<int>(lo[3]), static_cast<int>(hi[1]), static_cast<int>(lo[1]));
    case 2:
    {
        const int64_t v0 = static_cast<int64_t>((static_cast<uint64_t>(hi[0]) << 32) | lo[0]);
        const int64_t v1 = static_cast<int64_t>((static_cast<uint64_t>(hi[2]) << 32) | lo[2]);
        return _mm_set_epi64x(ps2_sat32(v1), ps2_sat32(v0));
    }
    case 3:
        return _mm_set_epi16(static_cast<short>(hi[3]), static_cast<short>(hi[2]), static_cast<short>(lo[3]), static_cast<short>(lo[2]),
                             static_cast<short>(hi[1]), static_cast<short>(hi[0]), static_cast<short>(lo[1]), static_cast<short>(lo[0]));
    default:
        return _mm_set_epi16(ps2_sat16(static_cast<int32_t>(hi[3])), ps2_sat16(static_cast<int32_t>(hi[2])),
                             ps2_sat16(static_cast<int32_t>(lo[3])), ps2_sat16(static_cast<int32_t>(lo[2])),
                             ps2_sat16(static_cast<int32_t>(hi[1])), ps2_sat16(static_cast<int32_t>(hi[0])),
                             ps2_sat16(static_cast<int32_t>(lo[1])), ps2_sat16(static_cast<int32_t>(lo[0])));
    }
}
// PMTHL.LW: LO.w0 = rs.w0, HI.w0 = rs.w1, LO.w2 = rs.w2, HI.w2 = rs.w3.
static inline void ps2_pmthl_lw(R5900Context *ctx, __m128i rs)
{
    alignas(16) uint32_t a[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(a), rs);
    uint32_t lo[4], hi[4];
    ps2_hilo_load(ctx, lo, hi);
    lo[0] = a[0]; hi[0] = a[1]; lo[2] = a[2]; hi[2] = a[3];
    ps2_hilo_store(ctx, lo, hi);
}

#endif // PS2_RUNTIME_MACROS_H

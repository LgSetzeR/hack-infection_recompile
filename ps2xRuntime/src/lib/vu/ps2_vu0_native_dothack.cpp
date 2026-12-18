// LOCAL PATCH (.hack//INFECTION): the game's VU0 bounding-box micro programs in C++.
//
// _ccCheckBoundingBoxEx (0x13e9e0) runs one of two VU0 micro programs with VCALLMSR, many times a frame on the game
// thread: CheckBoundingBox (VU0 0x0f8, the 8 corners of a box) and CheckBoundingBoxShadow (VU0 0x000, two boxes). Each
// transforms the corners by the matrix in vf1..vf4, compares the results against the view planes in vf13..vf16 and
// answers in vi1: 0 = some corner inside, 1 = every corner beyond the same plane, 2 = otherwise. The interpreter took
// ~10% of the game thread for them.
//
// Here they run as plain code that leaves the same state the interpreter does (registers, ACC, MAC and status flags,
// the corners written to VU0 data memory), bit for bit: the interpreter computes in IEEE floats and only treats
// results at the edges of the float range specially, so the native code declines (the interpreter runs instead)
// when an operand is denormal, infinite or NaN, or a sum is. Products too small or too large become what the VU makes
// of them (the shadow matrix has a column of about 1e-37 that makes such products for every character). It also declines when VU0 code memory does not hold
// exactly the game's micro program (hash of 0x000..0x2d0).
//
// PS2X_VU0_NATIVE=0 turns it off; PS2X_VU0_NATIVE_CHECK=1 runs both and reports any difference.
#include "ps2_vu0_native_dothack.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace ps2x::vu0n
{
    std::atomic<uint64_t> g_runs{0};
    std::atomic<uint64_t> g_declined{0};
    std::atomic<uint64_t> g_mismatches{0};

    namespace
    {
        constexpr uint32_t kCodeBytes = 0x2d0u;
        constexpr uint64_t kCodeHash = 0xdedbc4c0077a2cf1ull; // FNV-1a 64 of the game's micro program at 0x000..0x2d0
        constexpr uint32_t kEndPc = 0x2d0u;                     // where the interpreter's PC is after the E bit

        uint64_t fnv(const uint8_t *p, uint32_t n)
        {
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t i = 0; i < n; ++i)
                h = (h ^ p[i]) * 0x100000001b3ull;
            return h;
        }

        // The code is checked once by hash, then by comparing with that copy (VU0 code memory may be reloaded).
        bool codeMatches(const uint8_t *code)
        {
            static uint8_t s_known[kCodeBytes];
            static bool s_haveKnown = false;
            if (s_haveKnown)
                return std::memcmp(code, s_known, kCodeBytes) == 0;
            if (fnv(code, kCodeBytes) != kCodeHash)
                return false;
            std::memcpy(s_known, code, kCodeBytes);
            s_haveKnown = true;
            return true;
        }

        uint32_t bitsOf(float v)
        {
            uint32_t b;
            std::memcpy(&b, &v, 4);
            return b;
        }

        // A value the interpreter uses as is: zero or a normal float.
        bool plain(float v)
        {
            const uint32_t e = (bitsOf(v) >> 23) & 0xFFu;
            return e != 0xFFu && (e != 0u || (bitsOf(v) & 0x7FFFFFFFu) == 0u);
        }

        // Z = 1, S = 2 of a result the interpreter takes as is.
        uint32_t laneFlags(float v)
        {
            return ((bitsOf(v) & 0x80000000u) ? 2u : 0u) | ((bitsOf(v) & 0x7FFFFFFFu) == 0u ? 1u : 0u);
        }

        constexpr uint32_t kLane[4] = {8u, 4u, 2u, 1u}; // MAC bit of x, y, z, w

        // vf0.x as the interpreter adds it: a value the compiler cannot fold away (/fp:fast drops x + 0.0f, which turns
        // -0 into +0 under the VU rounding).
        volatile float g_zero = 0.0f;

        // Flags of a result whose exact value is known, and the value the VU keeps: tiny becomes zero (Z and U), huge
        // the largest float (O). The interpreter's normalizeFmacExactResult.
        uint32_t settle(float &value, double exact)
        {
            const uint32_t e = (bitsOf(value) >> 23) & 0xFFu;
            if (e >= 2u && e <= 253u)
                return (bitsOf(value) & 0x80000000u) ? 2u : 0u;
            const bool negative = std::signbit(exact);
            const double magnitude = std::fabs(exact);
            uint32_t flags = negative ? 2u : 0u, bits = negative ? 0x80000000u : 0u;
            if (magnitude == 0.0)
                flags |= 1u;
            else if (magnitude > static_cast<double>(std::numeric_limits<float>::max()))
            {
                flags |= 8u;
                bits |= 0x7F7FFFFFu;
            }
            else if (magnitude < static_cast<double>(std::numeric_limits<float>::min()))
                flags |= 5u;
            else
                return flags;
            std::memcpy(&value, &bits, 4);
            return flags;
        }

        struct Flags
        {
            uint32_t status; // the VU status register as it goes
            uint32_t mac = 0;
            bool bad = false;

            // One FMAC instruction: per written lane the result flags; extraSticky from product-sum products.
            void op(const float *result, uint32_t dest, uint32_t extraSticky = 0u, const uint32_t *exactFlags = nullptr)
            {
                uint32_t m = 0, current = 0;
                for (uint32_t c = 0; c < 4; ++c)
                {
                    if (!(dest & kLane[c]))
                        continue;
                    if (!plain(result[c]))
                        bad = true;
                    const uint32_t f = exactFlags ? exactFlags[c] : laneFlags(result[c]);
                    if (f & 1u)
                        m |= kLane[c];
                    if (f & 2u)
                        m |= kLane[c] << 4;
                    if (f & 4u)
                        m |= kLane[c] << 8;
                    if (f & 8u)
                        m |= kLane[c] << 12;
                    current |= f;
                }
                mac = m;
                status = (status & 0xFF0u) | (current & 0xFu) | (((current | extraSticky) & 0xFu) << 6);
            }
        };

        // acc + a * b for one lane as the interpreter computes it, with its flags: the IEEE result, except that a
        // result of zero takes its flags from the exact sum (the interpreter's exact path for small results).
        float productSum(float acc, float a, float b, uint32_t &flags, uint32_t &sticky)
        {
            float product = a * b;
            // The build compiles the interpreter with /fp:fast /arch:AVX2, so its acc + a * b is one fused multiply-add.
            float result = std::fma(a, b, acc);
            sticky |= settle(product, static_cast<double>(a) * static_cast<double>(b));
            const uint32_t expResult = (bitsOf(result) >> 23) & 0xFFu;
            const uint32_t expAcc = (bitsOf(acc) >> 23) & 0xFFu;
            if (expResult >= 2u && expResult <= 253u && expAcc <= expResult + 16u)
            {
                flags = laneFlags(result);
                return result;
            }
            const double exact = std::fma(static_cast<double>(a), static_cast<double>(b), static_cast<double>(acc));
            if (exact != 0.0 && expResult >= 2u && expResult <= 253u)
            {
                flags = std::signbit(exact) ? 2u : 0u;
                return result;
            }
            if (exact == 0.0)
                result = 0.0f;
            flags = settle(result, exact);
            return result;
        }

        float lane(const __m128 &v, int c)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            return f[c];
        }

        void setLane(__m128 &v, int c, float value)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            f[c] = value;
            v = _mm_load_ps(f);
        }

        bool plainVec(const __m128 &v, uint32_t lanes)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            for (int c = 0; c < 4; ++c)
                if ((lanes & kLane[c]) && !plain(f[c]))
                    return false;
            return true;
        }
    }

    bool enabled()
    {
        static const bool s_enabled = []()
        {
            const char *v = std::getenv("PS2X_VU0_NATIVE");
            return !(v && v[0] == '0');
        }();
        return s_enabled;
    }

    bool checking()
    {
        static const bool s_check = std::getenv("PS2X_VU0_NATIVE_CHECK") != nullptr;
        return s_check;
    }

    bool run(R5900Context *ctx, const uint8_t *code, uint8_t *data, uint32_t startPC)
    {
        // The VU rounds toward zero; the interpreter computes with MXCSR set that way, and so does this.
        struct RoundTowardZero
        {
            const unsigned int saved = _mm_getcsr();
            RoundTowardZero() { _mm_setcsr((saved & ~0x6000u) | 0x6000u); }
            ~RoundTowardZero() { _mm_setcsr(saved); }
        } rounding;
        const bool shadow = startPC == 0x000u;
        // LOCAL DEBUG: PS2X_VU0_NATIVE_WHY=1 counts why programs are left to the interpreter.
        static const bool s_why = std::getenv("PS2X_VU0_NATIVE_WHY") != nullptr;
        const auto decline = [&](int reason, const float *v = nullptr)
        {
            if (s_why)
            {
                static uint64_t s_count[6] = {}, s_all = 0;
                ++s_count[reason];
                if (v && s_count[reason] <= 12u)
                    std::fprintf(stderr, "[vu0-why] reason %d start %03x values %.9g %.9g %.9g %.9g\n", reason, startPC, v[0], v[1], v[2], v[3]);
                if (++s_all % 20000u == 0u)
                    std::fprintf(stderr, "[vu0-why] other program %llu, code differs %llu, inputs %llu, corner %llu, result %llu | ran %llu\n",
                                 (unsigned long long)s_count[0], (unsigned long long)s_count[1], (unsigned long long)s_count[2],
                                 (unsigned long long)s_count[3], (unsigned long long)s_count[4], (unsigned long long)g_runs.load());
            }
            return false;
        };
        if (!shadow && startPC != 0x0f8u)
            return decline(0);
        if (!codeMatches(code))
            return decline(1);
        for (int r : {1, 2, 3, 4, 13, 14, 15, 16})
            if (!plainVec(ctx->vu0_vf[r], 0xFu))
                return decline(2, reinterpret_cast<const float *>(&ctx->vu0_vf[r]));
        for (int r : {18, 19})
            if (!plainVec(ctx->vu0_vf[r], 0xEu))
                return decline(2, reinterpret_cast<const float *>(&ctx->vu0_vf[r]));
        if (shadow && (!plainVec(ctx->vu0_vf[20], 0xFu) || !plainVec(ctx->vu0_vf[21], 0xEu) ||
                       !plainVec(ctx->vu0_vf[19], 0x1u) || !plainVec(ctx->vu0_vf[18], 0x1u)))
            return decline(2);

        Flags fl;
        fl.status = ctx->vu0_status;
        __m128 vf[32];
        for (int r = 0; r < 32; ++r)
            vf[r] = ctx->vu0_vf[r];
        vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);

        // The corners: x from the first or second box vector by bit 0 of the index, y by bit 1, z by bit 2.
        const uint32_t count = shadow ? 16u : 8u;
        const __m128 boxA[2] = {vf[18], vf[20]};
        const __m128 boxB[2] = {vf[19], vf[21]};
        if (shadow)
        {
            float r[4] = {0, 0, 0, lane(vf[19], 3) + lane(vf[20], 3)}; // ADD.w vf21, vf19, vf20
            fl.op(r, 1u);
            setLane(vf[21], 3, r[3]);
            float r2[4] = {0, 0, 0, lane(vf[18], 3) + lane(vf[20], 3)}; // ADD.w vf20, vf18, vf20
            fl.op(r2, 1u);
            setLane(vf[20], 3, r2[3]);
        }
        for (uint32_t i = 0; i < count; ++i)
        {
            const __m128 &a = boxA[i >> 3];
            const __m128 &b = boxB[i >> 3];
            float xyz[3] = {lane((i & 1u) ? b : a, 0), lane((i & 2u) ? b : a, 1), lane((i & 4u) ? b : a, 2)};
            std::memcpy(data + i * 16u, xyz, sizeof(xyz));
        }
        // ADDx.w vf28..vf31, vf13..vf16, vf0x
        for (int k = 0; k < 4; ++k)
        {
            float r[4] = {0, 0, 0, lane(vf[13 + k], 3) + g_zero};
            fl.op(r, 1u);
            setLane(vf[28 + k], 3, r[3]);
        }

        uint32_t vi9 = 0xd0u, vi10 = 0u, vi11 = 0u, vi12 = 0u;
        // MAC of the four SUBAs of the previous instruction group, read by the FMANDs four cycles later.
        float acc[4];
        _mm_storeu_ps(acc, ctx->vu0_acc);
        for (uint32_t i = 0; i < count; ++i)
        {
            float v[4];
            std::memcpy(v, data + i * 16u, 16);
            vf[20] = _mm_loadu_ps(v); // LQI.xyzw vf20, (vi2++)
            if (!plain(v[0]) || !plain(v[1]) || !plain(v[2]))
                return decline(3, v);
            float m1[4], m2[4], m3[4], m4[4];
            _mm_storeu_ps(m1, vf[1]);
            _mm_storeu_ps(m2, vf[2]);
            _mm_storeu_ps(m3, vf[3]);
            _mm_storeu_ps(m4, vf[4]);
            // MULAx.xyzw ACC, vf1, vf20x
            uint32_t productFlags[4];
            for (int c = 0; c < 4; ++c)
            {
                acc[c] = m1[c] * v[0];
                productFlags[c] = settle(acc[c], static_cast<double>(m1[c]) * static_cast<double>(v[0]));
            }
            fl.op(acc, 0xFu, 0u, productFlags);
            // MADDAy.xyzw ACC, vf2, vf20y and MADDAz.xyzw ACC, vf3, vf20z
            for (const auto &[col, s] : {std::pair<const float *, float>{m2, v[1]}, std::pair<const float *, float>{m3, v[2]}})
            {
                uint32_t flags[4], sticky = 0;
                float r[4];
                for (int c = 0; c < 4; ++c)
                    r[c] = productSum(acc[c], col[c], s, flags[c], sticky);
                fl.op(r, 0xFu, sticky, flags);
                std::memcpy(acc, r, sizeof(r));
            }
            // MADDw.xyzw vf21, vf4, vf0w
            float t[4];
            {
                uint32_t flags[4], sticky = 0;
                for (int c = 0; c < 4; ++c)
                    t[c] = productSum(acc[c], m4[c], 1.0f, flags[c], sticky);
                fl.op(t, 0xFu, sticky, flags);
                vf[21] = _mm_loadu_ps(t);
            }
            // MULw.xy vf28..vf31, vf13..vf16, vf21w
            for (int k = 0; k < 4; ++k)
            {
                float r[4];
                _mm_storeu_ps(r, vf[28 + k]);
                const float s[2] = {lane(vf[13 + k], 0), lane(vf[13 + k], 1)};
                for (int c = 0; c < 2; ++c)
                {
                    r[c] = s[c] * t[3];
                    productFlags[c] = settle(r[c], static_cast<double>(s[c]) * static_cast<double>(t[3]));
                }
                fl.op(r, 0xCu, 0u, productFlags);
                vf[28 + k] = _mm_loadu_ps(r);
            }
            // SUBA.xyw: vf28 - vf21, vf21 - vf29, vf30 - vf21, vf21 - vf31
            uint32_t mac[4];
            for (int k = 0; k < 4; ++k)
            {
                float p[4], q[4], r[4];
                const bool plane = (k & 1) == 0;
                _mm_storeu_ps(p, plane ? vf[28 + k] : vf[21]);
                _mm_storeu_ps(q, plane ? vf[21] : vf[28 + k]);
                for (int c = 0; c < 4; ++c)
                    r[c] = p[c] - q[c];
                fl.op(r, 0xDu);
                acc[0] = r[0];
                acc[1] = r[1];
                acc[3] = r[3];
                mac[k] = fl.mac;
            }
            vi9 &= mac[0];
            vi9 &= mac[1];
            vi11 = 0xd0u & mac[2];
            vi12 = (0xd0u & mac[3]) << 4;
            vi10 |= vi11 | vi12;
        }
        if (fl.bad)
            return decline(4, acc);

        const uint32_t vi1 = vi10 != 0xdd0u ? 0u : (vi9 == 0xd0u ? 1u : 2u);
        for (int r = 1; r < 32; ++r)
            ctx->vu0_vf[r] = vf[r];
        ctx->vu0_acc = _mm_loadu_ps(acc);
        ctx->vi[1] = static_cast<uint16_t>(vi1);
        ctx->vi[2] = static_cast<uint16_t>(count);
        ctx->vi[3] = static_cast<uint16_t>(count);
        ctx->vi[9] = static_cast<uint16_t>(vi9);
        ctx->vi[10] = static_cast<uint16_t>(vi10);
        ctx->vi[11] = static_cast<uint16_t>(vi11);
        ctx->vi[12] = static_cast<uint16_t>(vi12);
        ctx->vi[13] = 0xd0u;
        ctx->vi[14] = 0xdd0u;
        ctx->vi[0] = 0;
        ctx->vu0_mac_flags = fl.mac;
        ctx->vu0_status = static_cast<uint16_t>(fl.status);
        // What copyVu0StateToContext leaves in the rest.
        alignas(16) uint32_t rWords[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(0x3F800000u | (rWords[0] & 0x007FFFFFu))));
        ctx->vu0_clip_flags2 = ctx->vu0_clip_flags;
        ctx->vu0_pc = kEndPc;
        ctx->vu0_tpc = kEndPc;
        ctx->vu0_vpu_stat &= 0xFF00u;
        ctx->vu0_vpu_stat2 = 0;
        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        return true;
    }

    // Compares what the native code and the interpreter left; prints the first differences.
    bool compare(const R5900Context &n, const R5900Context &r, const uint8_t *nData, const uint8_t *rData, uint32_t startPC)
    {
        char what[256] = {};
        for (int i = 0; i < 32 && !what[0]; ++i)
            if (std::memcmp(&n.vu0_vf[i], &r.vu0_vf[i], 16) != 0)
                std::snprintf(what, sizeof(what), "vf%d native=(%.9g %.9g %.9g %.9g) interpreter=(%.9g %.9g %.9g %.9g)", i,
                              lane(n.vu0_vf[i], 0), lane(n.vu0_vf[i], 1), lane(n.vu0_vf[i], 2), lane(n.vu0_vf[i], 3),
                              lane(r.vu0_vf[i], 0), lane(r.vu0_vf[i], 1), lane(r.vu0_vf[i], 2), lane(r.vu0_vf[i], 3));
        for (int i = 0; i < 16 && !what[0]; ++i)
            if (n.vi[i] != r.vi[i])
                std::snprintf(what, sizeof(what), "vi%d native=%x interpreter=%x", i, (unsigned)n.vi[i], (unsigned)r.vi[i]);
        if (!what[0] && std::memcmp(&n.vu0_acc, &r.vu0_acc, 16) != 0)
            std::snprintf(what, sizeof(what), "acc native=(%.9g %.9g %.9g %.9g) interpreter=(%.9g %.9g %.9g %.9g)",
                          lane(n.vu0_acc, 0), lane(n.vu0_acc, 1), lane(n.vu0_acc, 2), lane(n.vu0_acc, 3),
                          lane(r.vu0_acc, 0), lane(r.vu0_acc, 1), lane(r.vu0_acc, 2), lane(r.vu0_acc, 3));
        if (!what[0] && n.vu0_mac_flags != r.vu0_mac_flags)
            std::snprintf(what, sizeof(what), "mac native=%x interpreter=%x", (unsigned)n.vu0_mac_flags, (unsigned)r.vu0_mac_flags);
        if (!what[0] && n.vu0_status != r.vu0_status)
            std::snprintf(what, sizeof(what), "status native=%x interpreter=%x", (unsigned)n.vu0_status, (unsigned)r.vu0_status);
        if (!what[0] && (n.vu0_clip_flags != r.vu0_clip_flags || n.vu0_clip_flags2 != r.vu0_clip_flags2))
            std::snprintf(what, sizeof(what), "clip");
        if (!what[0] && (n.vu0_pc != r.vu0_pc || n.vu0_tpc != r.vu0_tpc))
            std::snprintf(what, sizeof(what), "pc native=%x interpreter=%x tpc %x/%x", (unsigned)n.vu0_pc, (unsigned)r.vu0_pc,
                          (unsigned)n.vu0_tpc, (unsigned)r.vu0_tpc);
        if (!what[0] && (std::memcmp(&n.vu0_r, &r.vu0_r, 16) != 0 || n.vu0_q != r.vu0_q))
            std::snprintf(what, sizeof(what), "r/q");
        if (!what[0] && (n.vu0_vpu_stat != r.vu0_vpu_stat || n.vu0_vpu_stat2 != r.vu0_vpu_stat2))
            std::snprintf(what, sizeof(what), "vpu_stat native=%x interpreter=%x", (unsigned)n.vu0_vpu_stat, (unsigned)r.vu0_vpu_stat);
        for (uint32_t q = 0; q < 256u && !what[0]; ++q)
            if (std::memcmp(nData + q * 16u, rData + q * 16u, 16) != 0)
                std::snprintf(what, sizeof(what), "data qword %u", q);
        if (!what[0])
            return true;
        const uint64_t count = ++g_mismatches;
        if (count <= 8u)
            std::fprintf(stderr, "[vu0-native] MISMATCH #%llu start=0x%03x: %s\n", (unsigned long long)count, startPC, what);
        return false;
    }
}

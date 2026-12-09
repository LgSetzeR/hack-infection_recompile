// LOCAL PATCH: native C++ versions of the hottest .hack//INFECTION VU1 micro routines.
//
// The translated program (vu1rec.py) models every instruction one by one: each FMAC queues its MAC/status flags, every
// register lives in the Exec register file, every pair checks the cycle budget. The routines below do the same work
// per vertex with registers in SSE locals, flags only where the program reads them (FMAND/FSAND and the program end)
// and the sticky bits gathered like fmacLite. Results, memory, GIF packets, flags, Q and cycle counts are meant to be
// identical to the translated program: the replay benchmark checks it (PS2X_VU1_BENCH, CHECKSUM must not change; with
// PS2X_VU1_NATIVE_CHECK=1 it compares every run against the translated program and reports the first differences).
//
// PS2X_VU1_NATIVE=0 turns the native routines off.
//
// Covered: micro program vu1prog_01a987d85c2055b4 (field / towns), MSCAL 0x0170 and 0x0130 (batch dispatch) when the
// batch jumps to 0x07f0 (clip-aware vertex loop: transform, perspective divide, fog, ST, colour, ADC flags). When the
// batch needs the clipper (vi6 != 0 at the end) the translated program continues at 0x0da0. MSCAL 0x2198 (skinned
// meshes: bone blending, then transform + lighting), 0x26f0 and 0x27d0 (rigid lit meshes, loop at 0x27f0); runs with
// fewer than 2 vertices or vf16.y != 0 stay translated.
//
// The skinning routines only check the stalls vu1rec.py could not prove at compile time (the first reads after a
// branch target, FDIV / EFU / XGKICK waits): the others are always satisfied, and checking them made the cycle count
// a long dependency chain.
#include "runtime/ps2_vu1_compiled.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace ps2x::vu1c
{
    bool g_vu1NativeEnabled = []
    {
        const char *e = std::getenv("PS2X_VU1_NATIVE");
        return !(e && e[0] == '0');
    }();
    std::atomic<uint64_t> g_vu1NativeRuns{0};
    std::atomic<uint64_t> g_vu1NativeDeclined{0};
    // Why runs were declined: 0 pending work, 1 ready cycles, 2 jump target, 3 count/budget.
    std::atomic<uint64_t> g_vu1NativeDeclinedWhy[4]{};

    namespace
    {
        ProgramFn s_translatedRun = nullptr;
        Program s_wrapped{};

        // Ready cycle of each component (x, y, z, w) of a register written in the routine.
        struct Ready
        {
            uint64_t c[4] = {0, 0, 0, 0};
        };

        // Component masks in vector order: x = 1, y = 2, z = 4, w = 8 (the _mm_blend_ps immediate).
        template <unsigned kMask>
        PS2X_VU1C_INLINE uint64_t stall(uint64_t t, const Ready &r)
        {
            if constexpr ((kMask & 1u) != 0u) t = std::max(t, r.c[0]);
            if constexpr ((kMask & 2u) != 0u) t = std::max(t, r.c[1]);
            if constexpr ((kMask & 4u) != 0u) t = std::max(t, r.c[2]);
            if constexpr ((kMask & 8u) != 0u) t = std::max(t, r.c[3]);
            return t;
        }

        template <unsigned kMask>
        PS2X_VU1C_INLINE void written(Ready &r, uint64_t ready)
        {
            if constexpr ((kMask & 1u) != 0u) r.c[0] = ready;
            if constexpr ((kMask & 2u) != 0u) r.c[1] = ready;
            if constexpr ((kMask & 4u) != 0u) r.c[2] = ready;
            if constexpr ((kMask & 8u) != 0u) r.c[3] = ready;
        }

        // _mm_blend_ps as a function (the macro splits template arguments of its operands).
        template <int kImm>
        PS2X_VU1C_INLINE __m128 blend(__m128 a, __m128 b)
        {
            return _mm_blend_ps(a, b, kImm);
        }

        PS2X_VU1C_INLINE uint64_t maxReady(const Ready &r)
        {
            return std::max(std::max(r.c[0], r.c[1]), std::max(r.c[2], r.c[3]));
        }

        PS2X_VU1C_INLINE __m128 bcast(__m128 v, int component)
        {
            switch (component)
            {
            case 0: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0));
            case 1: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1));
            case 2: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
            default: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3));
            }
        }

        PS2X_VU1C_INLINE float lanef(__m128 v, int component)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            return f[component];
        }

        // ITOF0 / ITOF12 on all four lanes (static_cast<float>(int) [/ 4096.0f], same rounding mode).
        PS2X_VU1C_INLINE __m128 itof0(__m128 v) { return _mm_cvtepi32_ps(_mm_castps_si128(v)); }
        PS2X_VU1C_INLINE __m128 itof12(__m128 v)
        {
            return _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(v)), _mm_set1_ps(1.0f / 4096.0f));
        }

        // FTOI0 / FTOI4: floatToInt(norm(v), scale) on four lanes. scale is a power of two, so the float product is
        // the double one (or overflows to infinity, which saturates the same way); 2^31 is the first float at or above
        // INT32_MAX, and cvttps gives INT32_MIN for every lane at or below -2^31.
        PS2X_VU1C_INLINE __m128 ftoi(__m128 v, float scale)
        {
            const __m128 scaled = _mm_mul_ps(norm4(v), _mm_set1_ps(scale));
            const __m128i truncated = _mm_cvttps_epi32(scaled);
            const __m128 high = _mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f));
            return _mm_castsi128_ps(_mm_blendv_epi8(truncated, _mm_set1_epi32(0x7FFFFFFF), _mm_castps_si128(high)));
        }

        // A run of the routine, with the Exec it belongs to.
        struct Batch
        {
            Exec &x;
            uint64_t lastStore = 0;
            __m128i signAcc = _mm_setzero_si128();
            __m128i minAbsAcc = _mm_set1_epi32(-1);

            explicit Batch(Exec &exec) : x(exec) {}

            PS2X_VU1C_INLINE __m128 load(int32_t base, int32_t offset)
            {
                const uint32_t address = x.address(base, offset);
                x.noteMemRead(address);
                return _mm_loadu_ps(reinterpret_cast<const float *>(x.mem + address));
            }

            // Exec::store: DEST lanes (VU order, x = 8) of value, after the PATH1 copies of cycles <= t.
            PS2X_VU1C_INLINE void store(uint64_t t, uint32_t address, __m128i value, uint8_t dest)
            {
                if (x.xgActive)
                    x.xgProgressSlow(t);
                x.noteMemWrite(address, dest);
                uint8_t *target = x.mem + address;
                const __m128i current = _mm_loadu_si128(reinterpret_cast<const __m128i *>(target));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(target),
                                 _mm_blendv_epi8(current, value, laneMask4(destLaneBits(dest))));
                lastStore = t + 1u;
            }

            PS2X_VU1C_INLINE void storeVf(uint64_t t, uint32_t address, __m128 value, uint8_t dest)
            {
                store(t, address, _mm_castps_si128(value), dest);
            }

            // ISW.w: the low 16 bits of the VI register, zero-extended.
            PS2X_VU1C_INLINE void storeViW(uint64_t t, uint32_t address, int32_t value)
            {
                store(t, address, _mm_set1_epi32(static_cast<int32_t>(static_cast<uint16_t>(value & 0xFFFF))), 1u);
            }

            template <int kKind, bool kProductSum>
            PS2X_VU1C_INLINE __m128 lite(uint8_t dest, __m128 left, __m128 right, __m128 acc)
            {
                return x.fmacLite<kKind, kProductSum>(dest, left, right, acc, signAcc, minAbsAcc);
            }

            template <int kKind, bool kProductSum>
            PS2X_VU1C_INLINE __m128 queued(uint64_t t, uint8_t dest, __m128 left, __m128 right, __m128 acc)
            {
                return x.fmacVec<kKind, kProductSum>(t, dest, left, right, acc);
            }
        };

        // MSCAL 0x0170 / 0x0130 with vf16.z -> 0x07f0. Returns false (nothing done) when the run is not in the state the
        // routine expects; the translated program then runs it.
        bool batch07f0(Exec &x, uint32_t entryPc)
        {
            // ---- preconditions: nothing in flight, nothing that makes the translated program hand off.
            if (x.flagCount != 0u || x.fdivPending || x.xgActive || x.viBackupValid || x.efuValid[0] || x.efuValid[1] ||
                x.liteSticky != 0u)
            {
                g_vu1NativeDeclinedWhy[0].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            const uint64_t start = x.cycle;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t c = 0; c < 4u; ++c)
                    if (x.vfReady[reg][c] > start)
                    {
                        g_vu1NativeDeclinedWhy[1].fetch_add(1u, std::memory_order_relaxed);
                        return false;
                    }
            for (uint32_t reg = 0; reg < 16u; ++reg)
                if (x.viReady[reg] > start)
                {
                    g_vu1NativeDeclinedWhy[1].fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
            for (uint32_t c = 0; c < 4u; ++c)
                if (x.accReady[c] > start)
                {
                    g_vu1NativeDeclinedWhy[1].fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
            uint32_t zBits = 0;
            std::memcpy(&zBits, &x.vf[16][2], sizeof(zBits));
            const uint32_t target = (zBits & 0xFFFFu) * 8u & 0x3FFFu;
            if (target != 0x07f0u && target != 0x0318u)
            {
                g_vu1NativeDeclinedWhy[2].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            const int32_t top = static_cast<int32_t>(x.top & 0x3FFu);
            const int32_t count = static_cast<int16_t>(x.loadVi(x.address(top, 0), 8u)) & 0x7FFF;
            // Generous upper bound of the run's cycles: the translated program would hand off at the budget.
            if (count == 0 || start + 96u + 48u * static_cast<uint64_t>(count) >= x.budgetEnd)
            {
                g_vu1NativeDeclinedWhy[3].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }

            Batch b(x);
            const __m128 v0 = _mm_loadu_ps(x.vf[0]);
            const __m128 v1 = _mm_loadu_ps(x.vf[1]);
            const __m128 v2 = _mm_loadu_ps(x.vf[2]);
            const __m128 v3 = _mm_loadu_ps(x.vf[3]);
            const __m128 v4 = _mm_loadu_ps(x.vf[4]);
            const __m128 v13 = _mm_loadu_ps(x.vf[13]);
            const __m128 v14 = _mm_loadu_ps(x.vf[14]);
            const __m128 v15 = _mm_loadu_ps(x.vf[15]);
            const __m128 v16 = _mm_loadu_ps(x.vf[16]);
            const __m128 zero = _mm_setzero_ps();
            const float vf0w = x.vf[0][3];
            __m128 v8 = _mm_loadu_ps(x.vf[8]);
            __m128 v18 = _mm_loadu_ps(x.vf[18]);
            __m128 v20 = _mm_loadu_ps(x.vf[20]);
            __m128 v21 = _mm_loadu_ps(x.vf[21]);
            __m128 v22 = _mm_loadu_ps(x.vf[22]);
            __m128 v23 = _mm_loadu_ps(x.vf[23]);
            __m128 v24 = _mm_loadu_ps(x.vf[24]);
            __m128 v25 = _mm_loadu_ps(x.vf[25]);
            __m128 v26 = _mm_loadu_ps(x.vf[26]);
            __m128 acc = _mm_loadu_ps(x.acc);
            int32_t vi[16];
            std::memcpy(vi, x.vi, sizeof(vi));
            Ready r8, r18, r20, r21, r22, r23, r24, r25, r26, racc;

            // Q: the last committed value and the DIV in flight.
            float q = x.q;
            float qPending = 0.0f;
            uint64_t qReady = kNever;
            uint32_t diLast = 0u, diSticky = 0u;
            bool divided = false;
            const auto currentQ = [&](uint64_t t) -> float
            {
                if (qReady <= t)
                {
                    q = qPending;
                    qReady = kNever;
                }
                return q;
            };
            // The FDIV unit takes a DIV once the previous result is out.
            const auto divWait = [&](uint64_t t) -> uint64_t { return qReady != kNever ? std::max(t, qReady) : t; };
            // DIV Q, vf0w, <den> issued at t.
            const auto divide = [&](uint64_t t, float den)
            {
                const float lnum = norm(vf0w);
                const float lden = norm(den);
                uint32_t ldi = 0u;
                float lq = 0.0f;
                if (lden == 0.0f)
                {
                    ldi = lnum == 0.0f ? 0x10u : 0x20u;
                    lq = std::signbit(lnum) != std::signbit(lden) ? -std::numeric_limits<float>::max()
                                                                   : std::numeric_limits<float>::max();
                }
                else
                    lq = lnum / lden;
                uint32_t ignored = 0u;
                lq = normResult(lq, ignored);
                currentQ(t);
                qPending = normResult(lq, ignored);
                qReady = t + 7u;
                diLast = ldi & 0x30u;
                diSticky |= diLast;
                divided = true;
            };

            uint64_t c = start; // issue cycle of the next pair
            uint64_t t = 0;
            Batch &bb = b;
            // Registers, Q and the D/I bits back into the Exec; the latest ready cycle for Exec::end.
            const auto writeBack = [&]()
            {
                _mm_storeu_ps(x.vf[8], v8);
                _mm_storeu_ps(x.vf[18], v18);
                _mm_storeu_ps(x.vf[20], v20);
                _mm_storeu_ps(x.vf[21], v21);
                _mm_storeu_ps(x.vf[22], v22);
                _mm_storeu_ps(x.vf[23], v23);
                _mm_storeu_ps(x.vf[24], v24);
                _mm_storeu_ps(x.vf[25], v25);
                _mm_storeu_ps(x.vf[26], v26);
                _mm_storeu_ps(x.acc, acc);
                std::memcpy(x.vi, vi, sizeof(vi));
                x.foldLite(bb.signAcc, bb.minAbsAcc);
                uint64_t lastReady = std::max(bb.lastStore, maxReady(racc));
                for (const Ready *r : {&r8, &r18, &r20, &r21, &r22, &r23, &r24, &r25, &r26})
                    lastReady = std::max(lastReady, maxReady(*r));
                if (qReady != kNever)
                    lastReady = std::max(lastReady, qReady);
                x.noteReady(lastReady);
                if (divided)
                {
                    // The last DIV lands by the end (Exec::end waits for lastReady) or long before 0x0da0: Q and the
                    // D/I bits. FMAC commits only touch status bits 0-3 and OR into the sticky bits, so the order does
                    // not matter (Exec::commitQ).
                    currentQ(kNever - 1u);
                    x.q = q;
                    x.status = (x.status & 0xFCFu) | diLast | (diSticky << 6);
                    x.effects |= kEffectDivide;
                }
                x.viBackupValid = false;
                g_vu1NativeRuns.fetch_add(1u, std::memory_order_relaxed);
            };

            // ---- batch dispatch (0x0130 / 0x0170 .. 0x01c8)
            if (entryPc == 0x0130u)
            {
                vi[7] = 0; vi[8] = 0; vi[10] = 0;     // 0130, 0138, 0140
                c += 3u;
                t = c; vi[2] = top; c = t + 1u;       // 0148 XTOP vi2
                t = c;                                // 0150 LQ.xzw vf18, 0(vi2)
                v18 = blend<0xD>(v18, b.load(vi[2], 0));
                written<0xD>(r18, t + 4u);
                c = t + 1u;
                t = c;                                // 0158 MOVE.y vf18, vf17 (vf17 ready at entry)
                v18 = blend<0x2>(v18, _mm_loadu_ps(x.vf[17]));
                written<0x2>(r18, t + 4u);
                c = t + 1u;
                c += 2u;                              // 0160 B L0180, 0168 delay slot
            }
            else
            {
                t = c; vi[2] = top; c = t + 1u;       // 0170 XTOP vi2
                t = c;                                // 0178 LQ.xyzw vf18, 0(vi2)
                v18 = b.load(vi[2], 0);
                written<0xF>(r18, t + 4u);
                c = t + 1u;
            }
            t = c;                                    // 0180 LQ.xyzw vf8, 0(vi2)
            v8 = b.load(vi[2], 0);
            written<0xF>(r8, t + 4u);
            c = t + 1u;
            t = c; vi[3] = static_cast<int16_t>(x.loadVi(x.address(vi[2], 0), 8u)); c = t + 1u; // 0188 ILW.x vi3
            t = c; vi[15] = static_cast<int16_t>(zBits & 0xFFFFu); c = t + 1u;                    // 0190 MTIR vi15, vf16z
            t = c; vi[4] = static_cast<int16_t>(vi[2] + 201); c = t + 1u;                       // 0198
            t = c; vi[2] = static_cast<int16_t>(vi[2] + 9); c = t + 1u;                         // 01a0
            t = c; vi[1] = 0x7FFF; c = t + 1u;                                                    // 01a8
            t = c; vi[3] = static_cast<int16_t>(vi[3] & vi[1]); c = t + 1u;                     // 01b0
            t = stall<0xF>(c, r18);                                                               // 01b8 SQI vf18, (vi4++)
            b.storeVf(t, x.addressU16(vi[4]), v18, 15u);
            vi[4] = static_cast<int16_t>(vi[4] + 1);
            c = t + 1u;
            c += 2u;                                                                              // 01c0 JR vi15, 01c8 delay

            if (target == 0x0318u)
            {
                // ---- 0x0318: vertex loop without clipping (software-pipelined: transform of vertex k+1 while
                // vertex k is projected and stored). No flag reads: every FMAC is lite but the program's last one.
                t = c; vi[5] = static_cast<int16_t>(vi[4] - 1); c = t + 1u;                       // 0318 ISUBIU vi5, vi4, 1
                t = c; v25 = blend<0x7>(v25, b.load(vi[2], 0)); written<0x7>(r25, t + 4u); c = t + 1u; // 0320 LQ.xyz vf25
                t = c; v26 = b.load(vi[2], 1); written<0xF>(r26, t + 4u); c = t + 1u;            // 0328 LQ.xyzw vf26
                t = c; vi[1] = static_cast<int16_t>(x.loadVi(x.address(vi[2], 0), 1u)); c = t + 1u; // 0330 ILW.w vi1
                t = stall<0x7>(c, r25);                                                           // 0338 ITOF12.xyz vf20, vf25
                v20 = blend<0x7>(v20, itof12(v25));
                written<0x7>(r20, t + 4u);
                c = t + 1u;
                t = stall<0xF>(c, r26);                                                           // 0340 ITOF0.xyzw vf21, vf26
                v21 = itof0(v26);
                written<0xF>(r21, t + 4u);
                c = t + 1u;
                t = stall<0x1>(c, r20);                                                           // 0348 MULAx ACC, vf1, vf20x
                acc = b.lite<kFmacMul, false>(15u, v1, bcast(v20, 0), zero);
                written<0xF>(racc, t + 1u);
                vi[11] = static_cast<int16_t>(vi[1] + 32767);                                     //      IADDIU vi11, vi1, 0x7fff
                c = t + 1u;
                t = stall<0xF>(stall<0x2>(c, r20), racc);                                         // 0350 MADDAy ACC, vf2, vf20y
                acc = b.lite<kFmacMadd, true>(15u, v2, bcast(v20, 1), acc);
                written<0xF>(racc, t + 1u);
                v22 = blend<0x7>(v22, b.load(vi[2], 2));                                          //      LQ.xyz vf22, 2(vi2)
                written<0x7>(r22, t + 4u);
                c = t + 1u;
                t = stall<0xF>(stall<0x4>(c, r20), racc);                                         // 0358 MADDAz ACC, vf3, vf20z
                acc = b.lite<kFmacMadd, true>(15u, v3, bcast(v20, 2), acc);
                written<0xF>(racc, t + 1u);
                v25 = blend<0x7>(v25, b.load(vi[2], 4));                                          //      LQ.xyz vf25, 4(vi2)
                written<0x7>(r25, t + 4u);
                c = t + 1u;
                t = stall<0xF>(c, racc);                                                          // 0360 MADDw vf23, vf4, vf0w
                v23 = b.lite<kFmacMadd, true>(15u, v4, bcast(v0, 3), acc);
                written<0xF>(r23, t + 4u);
                v26 = b.load(vi[2], 5);                                                           //      LQ.xyzw vf26, 5(vi2)
                written<0xF>(r26, t + 4u);
                c = t + 1u;
                t = stall<0x8>(c, r21);                                                           // 0368 MUL.w vf24, vf21, vf16
                v24 = blend<0x8>(v24, b.lite<kFmacMul, false>(1u, v21, v16, zero));
                written<0x8>(r24, t + 4u);
                vi[1] = static_cast<int16_t>(x.loadVi(x.address(vi[2], 4), 1u));                 //      ILW.w vi1, 4(vi2)
                c = t + 1u;
                t = stall<0x7>(stall<0x3>(c, r22), r21);                                          // 0370 ITOF12.xy vf22, vf22
                v22 = blend<0x3>(v22, itof12(v22));
                v24 = blend<0x7>(v24, v21);                                                       //      MOVE.xyz vf24, vf21
                written<0x3>(r22, t + 4u);
                written<0x7>(r24, t + 4u);
                c = t + 1u;
                t = c;                                                                            // 0378 MULAz.w ACC, vf0, vf15z
                acc = blend<0x8>(acc, b.lite<kFmacMul, false>(1u, v0, bcast(v15, 2), zero));
                written<0x8>(racc, t + 1u);
                c = t + 1u;
                t = divWait(stall<0x8>(stall<0x8>(c, r23), racc));                                // 0380 MADDw.w vf18, vf23, vf15w
                v18 = blend<0x8>(v18, b.lite<kFmacMadd, true>(1u, v23, bcast(v15, 3), acc));
                written<0x8>(r18, t + 4u);
                divide(t, lanef(v23, 3));                                                         //      DIV Q, vf0w, vf23w
                c = t + 1u;
                for (;;)
                {
                    t = stall<0x8>(c, r18);                                                       // 0388 MAXx.w vf18, vf18, vf15x
                    {
                        const float s = norm(lanef(v18, 3));
                        const float o = norm(lanef(v15, 0));
                        v18 = blend<0x8>(v18, _mm_set1_ps(s > o ? s : o));
                    }
                    written<0x8>(r18, t + 4u);
                    vi[2] = static_cast<int16_t>(vi[2] + 4);                                      //      IADDIU vi2, vi2, 4
                    c = t + 1u;
                    t = stall<0x7>(c, r25);                                                       // 0390 ITOF12.xyz vf20, vf25
                    v20 = blend<0x7>(v20, itof12(v25));
                    written<0x7>(r20, t + 4u);
                    vi[4] = static_cast<int16_t>(vi[4] + 4);                                      //      IADDIU vi4, vi4, 4
                    c = t + 1u;
                    t = stall<0xF>(c, r26);                                                       // 0398 ITOF0.xyzw vf21, vf26
                    v21 = itof0(v26);
                    written<0xF>(r21, t + 4u);
                    vi[3] = static_cast<int16_t>(vi[3] - 1);                                      //      ISUBIU vi3, vi3, 1
                    c = t + 1u;
                    t = stall<0x7>(c, r23);                                                       // 03a0 MULq.xyz vf23, vf23, Q
                    v23 = blend<0x7>(v23, b.lite<kFmacMul, false>(14u, v23, _mm_set1_ps(currentQ(t)), zero));
                    written<0x7>(r23, t + 4u);
                    b.storeViW(t, x.address(vi[4], -1), vi[11]);                                  //      ISW.w vi11, -1(vi4)
                    c = t + 1u;
                    t = stall<0x8>(c, r18);                                                       // 03a8 MINIy.w vf18, vf18, vf15y
                    {
                        const float s = norm(lanef(v18, 3));
                        const float o = norm(lanef(v15, 1));
                        v18 = blend<0x8>(v18, _mm_set1_ps(s < o ? s : o));
                    }
                    written<0x8>(r18, t + 4u);
                    vi[11] = static_cast<int16_t>(vi[1] + 32767);                                 //      IADDIU vi11, vi1, 0x7fff
                    c = t + 1u;
                    t = stall<0x7>(c, r22);                                                       // 03b0 MULq.xyz vf22, vf22, Q
                    v22 = blend<0x7>(v22, b.lite<kFmacMul, false>(14u, v22, _mm_set1_ps(currentQ(t)), zero));
                    written<0x7>(r22, t + 4u);
                    v25 = blend<0x7>(v25, b.load(vi[2], 4));                                      //      LQ.xyz vf25, 4(vi2)
                    written<0x7>(r25, t + 4u);
                    c = t + 1u;
                    t = stall<0xF>(c, r24);                                                       // 03b8 FTOI0.xyzw vf24, vf24
                    v24 = ftoi(v24, 1.0f);
                    written<0xF>(r24, t + 4u);
                    v26 = b.load(vi[2], 5);                                                       //      LQ.xyzw vf26, 5(vi2)
                    written<0xF>(r26, t + 4u);
                    c = t + 1u;
                    t = stall<0x7>(c, r23);                                                       // 03c0 FTOI4.xyz vf23, vf23
                    v23 = blend<0x7>(v23, ftoi(v23, 16.0f));
                    written<0x7>(r23, t + 4u);
                    vi[1] = static_cast<int16_t>(x.loadVi(x.address(vi[2], 4), 1u));             //      ILW.w vi1, 4(vi2)
                    c = t + 1u;
                    t = stall<0x8>(c, r18);                                                       // 03c8 FTOI4.w vf18, vf18
                    v18 = blend<0x8>(v18, ftoi(v18, 16.0f));
                    written<0x8>(r18, t + 4u);
                    c = t + 1u;
                    t = stall<0x7>(stall<0x1>(c, r20), r22);                                      // 03d0 MULAx ACC, vf1, vf20x
                    acc = b.lite<kFmacMul, false>(15u, v1, bcast(v20, 0), zero);
                    written<0xF>(racc, t + 1u);
                    b.storeVf(t, x.address(vi[4], -3), v22, 14u);                                 //      SQ.xyz vf22, -3(vi4)
                    c = t + 1u;
                    t = stall<0xF>(stall<0x2>(c, r20), racc);                                     // 03d8 MADDAy ACC, vf2, vf20y
                    acc = b.lite<kFmacMadd, true>(15u, v2, bcast(v20, 1), acc);
                    written<0xF>(racc, t + 1u);
                    v22 = blend<0x7>(v22, b.load(vi[2], 2));                                      //      LQ.xyz vf22, 2(vi2)
                    written<0x7>(r22, t + 4u);
                    c = t + 1u;
                    t = stall<0x7>(stall<0xF>(stall<0x4>(c, r20), racc), r23);                    // 03e0 MADDAz ACC, vf3, vf20z
                    acc = b.lite<kFmacMadd, true>(15u, v3, bcast(v20, 2), acc);
                    written<0xF>(racc, t + 1u);
                    b.storeVf(t, x.address(vi[4], -1), v23, 14u);                                 //      SQ.xyz vf23, -1(vi4)
                    c = t + 1u;
                    t = stall<0xF>(stall<0xF>(c, racc), r24);                                     // 03e8 MADDw vf23, vf4, vf0w
                    v23 = b.lite<kFmacMadd, true>(15u, v4, bcast(v0, 3), acc);
                    written<0xF>(r23, t + 4u);
                    b.storeVf(t, x.address(vi[4], -2), v24, 15u);                                 //      SQ.xyzw vf24, -2(vi4)
                    c = t + 1u;
                    t = stall<0x8>(stall<0x8>(c, r21), r18);                                      // 03f0 MUL.w vf24, vf21, vf16
                    v24 = blend<0x8>(v24, b.lite<kFmacMul, false>(1u, v21, v16, zero));
                    written<0x8>(r24, t + 4u);
                    b.storeVf(t, x.address(vi[4], -4), v18, 1u);                                  //      SQ.w vf18, -4(vi4)
                    c = t + 1u;
                    t = stall<0x7>(stall<0x3>(c, r22), r21);                                      // 03f8 ITOF12.xy vf22, vf22
                    v22 = blend<0x3>(v22, itof12(v22));
                    v24 = blend<0x7>(v24, v21);                                                   //      MOVE.xyz vf24, vf21
                    written<0x3>(r22, t + 4u);
                    written<0x7>(r24, t + 4u);
                    c = t + 1u;
                    t = c;                                                                        // 0400 MULAz.w ACC, vf0, vf15z
                    acc = blend<0x8>(acc, b.lite<kFmacMul, false>(1u, v0, bcast(v15, 2), zero));
                    written<0x8>(racc, t + 1u);
                    const bool loop = static_cast<int16_t>(vi[3]) != 0;                           //      IBNE vi3, vi0, L0388
                    c = t + 1u;
                    t = divWait(stall<0x8>(stall<0x8>(c, r23), racc));                            // 0408 (delay) MADDw.w vf18
                    const __m128 product = loop ? b.lite<kFmacMadd, true>(1u, v23, bcast(v15, 3), acc)
                                                : b.queued<kFmacMadd, true>(t, 1u, v23, bcast(v15, 3), acc);
                    v18 = blend<0x8>(v18, product);
                    written<0x8>(r18, t + 4u);
                    divide(t, lanef(v23, 3));                                                     //      DIV Q, vf0w, vf23w
                    c = t + 1u;
                    if (!loop)
                        break;
                }
                t = c; x.xgkick(t, vi[5]); c = t + 1u;                                            // 0410 XGKICK vi5
                c += 2u;                                                                          // 0418 [E], 0420 delay slot
                writeBack();
                x.cycle = c;
                x.end(c - 1u, 0x0428u);
                return true;
            }

            // ---- 0x07f0 prologue: first vertex
            t = c;                                                                                // 07f0
            v22 = blend<0x8>(v22, b.lite<kFmacSub, false>(1u, v0, v0, zero));              // SUB.w vf22, vf0, vf0
            v23 = blend<0x7>(v23, b.load(vi[2], 0));                                       // LQ.xyz vf23, 0(vi2)
            written<0x8>(r22, t + 4u);
            written<0x7>(r23, t + 4u);
            c = t + 1u;
            t = c;                                                                                // 07f8 LQ.xyz vf24, 2(vi2)
            v24 = blend<0x7>(v24, b.load(vi[2], 2));
            written<0x7>(r24, t + 4u);
            c = t + 1u;
            t = c;                                                                                // 0800 LQ.xyzw vf25, 1(vi2)
            v25 = b.load(vi[2], 1);
            written<0xF>(r25, t + 4u);
            c = t + 1u;
            t = stall<0x7>(c, r23);                                                               // 0808 ITOF12.xyz vf20, vf23
            v20 = blend<0x7>(v20, itof12(v23));
            written<0x7>(r20, t + 4u);
            vi[6] = 0;                                                                            //      IADDIU vi6, vi0, 0
            c = t + 1u;
            t = stall<0x3>(c, r24);                                                               // 0810 ITOF12.xy vf22, vf24
            v22 = blend<0x3>(v22, itof12(v24));
            written<0x3>(r22, t + 4u);
            vi[5] = static_cast<int16_t>(vi[4] - 1);                                              //      ISUBIU vi5, vi4, 1
            c = t + 1u;
            t = stall<0xF>(c, r25);                                                               // 0818 ITOF0.xyzw vf21, vf25
            v21 = itof0(v25);
            written<0xF>(r21, t + 4u);
            vi[13] = 0xD0;                                                                        //      IADDIU vi13, vi0, 0xd0
            c = t + 1u;
            t = stall<0x4>(c, r24);                                                               // 0820 ADD.z vf22, vf24, vf0
            v22 = blend<0x4>(v22, b.lite<kFmacAdd, false>(2u, v24, v0, zero));
            written<0x4>(r22, t + 4u);
            c = t + 1u;
            t = stall<0x1>(c, r20);                                                               // 0828 MULAx ACC, vf1, vf20x
            acc = b.lite<kFmacMul, false>(15u, v1, bcast(v20, 0), zero);
            written<0xF>(racc, t + 1u);
            c = t + 1u;
            t = stall<0xF>(stall<0x2>(c, r20), racc);                                             // 0830 MADDAy ACC, vf2, vf20y
            acc = b.lite<kFmacMadd, true>(15u, v2, bcast(v20, 1), acc);
            written<0xF>(racc, t + 1u);
            c = t + 1u;
            t = stall<0xF>(stall<0x4>(c, r20), racc);                                             // 0838 MADDAz ACC, vf3, vf20z
            acc = b.lite<kFmacMadd, true>(15u, v3, bcast(v20, 2), acc);
            written<0xF>(racc, t + 1u);
            c = t + 1u;
            t = stall<0xF>(c, racc);                                                              // 0840 MADDw vf20, vf4, vf0w
            v20 = b.lite<kFmacMadd, true>(15u, v4, bcast(v0, 3), acc);
            written<0xF>(r20, t + 4u);
            c = t + 1u;
            t = stall<0x8>(c, r21);                                                               // 0848 MUL.w vf21, vf21, vf16
            v21 = blend<0x8>(v21, b.lite<kFmacMul, false>(1u, v21, v16, zero));
            written<0x8>(r21, t + 4u);
            c = t + 1u;
            t = c;                                                                                // 0850 MULAz.w ACC, vf0, vf15z
            acc = blend<0x8>(acc, b.lite<kFmacMul, false>(1u, v0, bcast(v15, 2), zero));
            written<0x8>(racc, t + 1u);
            c = t + 1u;

            // ---- L0858: one vertex per iteration
            for (;;)
            {
                t = divWait(stall<0x8>(stall<0x8>(c, r20), racc));                                // 0858
                // MADDw.w vf18, vf20, vf15w
                v18 = blend<0x8>(v18, b.lite<kFmacMadd, true>(1u, v20, bcast(v15, 3), acc));
                written<0x8>(r18, t + 4u);
                divide(t, lanef(v20, 3));                                                         //      DIV Q, vf0w, vf20w
                c = t + 1u;
                t = c;                                                                            // 0860 ILW.w vi12, 0(vi2)
                vi[12] = static_cast<int16_t>(x.loadVi(x.address(vi[2], 0), 1u));
                c = t + 1u;
                t = stall<0xF>(c, r20);                                                           // 0868 SQ vf20, 0(vi2)
                b.storeVf(t, x.address(vi[2], 0), v20, 15u);
                c = t + 1u;
                t = stall<0xF>(c, r21);                                                           // 0870 SQ vf21, 1(vi2)
                b.storeVf(t, x.address(vi[2], 1), v21, 15u);
                c = t + 1u;
                t = stall<0xF>(c, r22);                                                           // 0878 SQ vf22, 2(vi2)
                b.storeVf(t, x.address(vi[2], 2), v22, 15u);
                c = t + 1u;
                t = stall<0x8>(c, r18);                                                           // 0880 MAXx.w vf18, vf18, vf15x
                {
                    const float s = norm(lanef(v18, 3));
                    const float o = norm(lanef(v15, 0));
                    v18 = blend<0x8>(v18, _mm_set1_ps(s > o ? s : o));
                }
                written<0x8>(r18, t + 4u);
                vi[11] = static_cast<int16_t>(vi[12] + 32767);                                    //      IADDIU vi11, vi12, 0x7fff
                c = t + 1u;
                t = c; vi[12] = static_cast<int16_t>(vi[12] - 32561); c = t + 1u;                 // 0888 ISUBIU vi12, vi12, 0x7f31
                t = stall<0x7>(c, r20);                                                           // 0890 MULq.xyz vf20, vf20, Q
                v20 = blend<0x7>(v20, b.lite<kFmacMul, false>(14u, v20, _mm_set1_ps(currentQ(t)), zero));
                v23 = blend<0x7>(v23, b.load(vi[2], 4));                                   //      LQ.xyz vf23, 4(vi2)
                written<0x7>(r20, t + 4u);
                written<0x7>(r23, t + 4u);
                c = t + 1u;
                t = stall<0x7>(c, r22);                                                           // 0898 MULq.xyz vf22, vf22, Q
                v22 = blend<0x7>(v22, b.lite<kFmacMul, false>(14u, v22, _mm_set1_ps(currentQ(t)), zero));
                v24 = blend<0x7>(v24, b.load(vi[2], 6));                                   //      LQ.xyz vf24, 6(vi2)
                written<0x7>(r22, t + 4u);
                written<0x7>(r24, t + 4u);
                c = t + 1u;
                t = stall<0x8>(c, r18);                                                           // 08a0 MINIy.w vf18, vf18, vf15y
                {
                    const float s = norm(lanef(v18, 3));
                    const float o = norm(lanef(v15, 1));
                    v18 = blend<0x8>(v18, _mm_set1_ps(s < o ? s : o));
                }
                v25 = b.load(vi[2], 5);                                                           //      LQ.xyzw vf25, 5(vi2)
                written<0x8>(r18, t + 4u);
                written<0xF>(r25, t + 4u);
                c = t + 1u;
                t = stall<0xF>(c, r21);                                                           // 08a8 FTOI0.xyzw vf21, vf21
                v21 = ftoi(v21, 1.0f);
                written<0xF>(r21, t + 4u);
                vi[3] = static_cast<int16_t>(vi[3] - 1);                                          //      ISUBIU vi3, vi3, 1
                c = t + 1u;
                t = stall<0xB>(c, r20);                                                           // 08b0 SUBA.xyw ACC, vf13, vf20
                acc = blend<0xB>(acc, b.queued<kFmacSub, false>(t, 13u, v13, v20, zero));
                written<0xB>(racc, t + 1u);
                vi[2] = static_cast<int16_t>(vi[2] + 4);                                          //      IADDIU vi2, vi2, 4
                c = t + 1u;
                t = stall<0xB>(c, r20);                                                           // 08b8 SUBA.xyw ACC, vf20, vf14
                acc = blend<0xB>(acc, b.queued<kFmacSub, false>(t, 13u, v20, v14, zero));
                written<0xB>(racc, t + 1u);
                vi[4] = static_cast<int16_t>(vi[4] + 4);                                          //      IADDIU vi4, vi4, 4
                c = t + 1u;
                t = stall<0x7>(stall<0x7>(c, r20), r22);                                          // 08c0 FTOI4.xyz vf20 | SQ.xyz vf22, -3(vi4)
                b.storeVf(t, x.address(vi[4], -3), v22, 14u);
                v20 = blend<0x7>(v20, ftoi(v20, 16.0f));
                written<0x7>(r20, t + 4u);
                c = t + 1u;
                t = stall<0xF>(stall<0x8>(c, r18), r21);                                          // 08c8 FTOI4.w vf18 | SQ vf21, -2(vi4)
                b.storeVf(t, x.address(vi[4], -2), v21, 15u);
                v18 = blend<0x8>(v18, ftoi(v18, 16.0f));
                written<0x8>(r18, t + 4u);
                c = t + 1u;
                t = stall<0x3>(c, r24);                                                           // 08d0 ITOF12.xy vf22, vf24
                x.commitTo(t);                                                                    //      FMAND vi1, vi13
                vi[1] = static_cast<int16_t>(x.mac & static_cast<uint32_t>(static_cast<uint16_t>(vi[13])));
                v22 = blend<0x3>(v22, itof12(v24));
                written<0x3>(r22, t + 4u);
                c = t + 1u;
                t = stall<0xF>(c, r25);                                                           // 08d8 ITOF0.xyzw vf21, vf25
                x.commitTo(t);                                                                    //      FMAND vi1, vi1
                vi[1] = static_cast<int16_t>(x.mac & static_cast<uint32_t>(static_cast<uint16_t>(vi[1])));
                v21 = itof0(v25);
                written<0xF>(r21, t + 4u);
                c = t + 1u;
                t = stall<0x7>(stall<0x4>(c, r24), r20);                                          // 08e0 ADD.z vf22, vf24, vf0
                v22 = blend<0x4>(v22, b.lite<kFmacAdd, false>(2u, v24, v0, zero));
                b.storeVf(t, x.address(vi[4], -1), v20, 14u);                                     //      SQ.xyz vf20, -1(vi4)
                written<0x4>(r22, t + 4u);
                c = t + 1u;
                t = stall<0x7>(c, r23);                                                           // 08e8 ITOF12.xyz vf20, vf23
                v20 = blend<0x7>(v20, itof12(v23));
                written<0x7>(r20, t + 4u);
                const bool notTaken0900 = static_cast<int16_t>(vi[13]) == static_cast<int16_t>(vi[1]); // IBNE vi1, vi13
                c = t + 1u;
                t = c; vi[10] = static_cast<int16_t>(vi[10] - 1); c = t + 1u;                     // 08f0 (delay) ISUBIU vi10
                if (notTaken0900)
                {
                    t = c; vi[10] = 2; c = t + 1u;                                                // 08f8 IADDIU vi10, vi0, 2
                }
                t = c; vi[11] = static_cast<int16_t>(vi[11] | vi[10]); c = t + 1u;                // 0900 IOR vi11, vi11, vi10
                t = c; vi[9] = static_cast<int16_t>(vi[8] & vi[1]); c = t + 1u;                   // 0908 IAND vi9, vi8, vi1
                t = stall<0x1>(c, r20);                                                           // 0910 MULAx ACC, vf1, vf20x
                acc = b.lite<kFmacMul, false>(15u, v1, bcast(v20, 0), zero);
                written<0xF>(racc, t + 1u);
                vi[8] = static_cast<int16_t>(vi[7] & vi[1]);                                      //      IAND vi8, vi7, vi1
                c = t + 1u;
                t = stall<0xF>(stall<0x2>(c, r20), racc);                                         // 0918 MADDAy ACC, vf2, vf20y
                acc = b.lite<kFmacMadd, true>(15u, v2, bcast(v20, 1), acc);
                written<0xF>(racc, t + 1u);
                vi[7] = static_cast<int16_t>(vi[1]);                                              //      IAND vi7, vi1, vi1
                c = t + 1u;
                t = stall<0x8>(c, r20);                                                           // 0920 SUBx.w vf0, vf20, vf16x
                b.queued<kFmacSub, false>(t, 1u, v20, bcast(v16, 0), zero);
                vi[1] = static_cast<int16_t>(vi[12] - vi[9]);                                     //      ISUB vi1, vi12, vi9
                c = t + 1u;
                t = stall<0xF>(stall<0x4>(c, r20), racc);                                         // 0928 MADDAz ACC, vf3, vf20z
                acc = b.lite<kFmacMadd, true>(15u, v3, bcast(v20, 2), acc);
                written<0xF>(racc, t + 1u);
                const bool taken0958 = static_cast<int16_t>(vi[13]) == static_cast<int16_t>(vi[9]); // IBEQ vi9, vi13
                c = t + 1u;
                t = stall<0xF>(c, racc);                                                          // 0930 (delay) MADDw vf20, vf4, vf0w
                v20 = b.lite<kFmacMadd, true>(15u, v4, bcast(v0, 3), acc);
                b.storeViW(t, x.address(vi[4], -1), vi[1]);                                       //      ISW.w vi1, -1(vi4)
                written<0xF>(r20, t + 4u);
                c = t + 1u;
                if (!taken0958)
                {
                    t = c;                                                                        // 0938 IBLTZ vi11, L0958
                    const bool taken = static_cast<int16_t>(vi[11]) < 0;
                    c = t + 1u;
                    t = c;                                                                        // 0940 (delay) FSAND vi1, 0x2
                    x.commitTo(t);
                    vi[1] = static_cast<int16_t>((x.status & 0xFFFu) & 0x002u);
                    c = t + 1u;
                    if (!taken)
                    {
                        t = c; b.storeViW(t, x.address(vi[2], -2), vi[1]); c = t + 1u;            // 0948 ISW.w vi1, -2(vi2)
                        t = c; vi[6] = static_cast<int16_t>(vi[6] | vi[1]); c = t + 1u;          // 0950 IOR vi6, vi6, vi1
                    }
                }
                // The program's last two FMACs set the final MAC and status: queued in the last iteration only (an
                // earlier one is overwritten by the SUBAs before any FMAND reads MAC).
                const bool loop = static_cast<int16_t>(vi[3]) != 0;                               //      IBNE vi3, vi0, L0858
                t = stall<0x8>(c, r21);                                                           // 0958 MUL.w vf21, vf21, vf16
                v21 = blend<0x8>(v21, loop ? b.lite<kFmacMul, false>(1u, v21, v16, zero)
                                           : b.queued<kFmacMul, false>(t, 1u, v21, v16, zero));
                written<0x8>(r21, t + 4u);
                c = t + 1u;
                t = stall<0x8>(c, r18);                                                           // 0960 (delay) MULAz.w ACC, vf0, vf15z
                acc = blend<0x8>(acc, loop ? b.lite<kFmacMul, false>(1u, v0, bcast(v15, 2), zero)
                                           : b.queued<kFmacMul, false>(t, 1u, v0, bcast(v15, 2), zero));
                written<0x8>(racc, t + 1u);
                b.storeVf(t, x.address(vi[4], -4), v18, 1u);                                      //      SQ.w vf18, -4(vi4)
                c = t + 1u;
                if (!loop)
                    break;
            }

            // ---- epilogue: copy the last two vertices for the next batch's strip, kick the packet
            t = c; vi[12] = static_cast<int16_t>(vi[2] - 8); c = t + 1u;                          // 0968 ISUBIU vi12, vi2, 8
            t = c; v20 = b.load(vi[12], 0); written<0xF>(r20, t + 4u); c = t + 1u;               // 0970 LQ vf20, 0(vi12)
            t = c; v21 = b.load(vi[12], 1); written<0xF>(r21, t + 4u); c = t + 1u;               // 0978
            t = c; v22 = b.load(vi[12], 2); written<0xF>(r22, t + 4u); c = t + 1u;               // 0980
            t = c; v23 = b.load(vi[12], 4); written<0xF>(r23, t + 4u); c = t + 1u;               // 0988
            t = c; v24 = b.load(vi[12], 5); written<0xF>(r24, t + 4u); c = t + 1u;               // 0990
            t = c; v25 = b.load(vi[12], 6); written<0xF>(r25, t + 4u); c = t + 1u;               // 0998
            t = c; vi[1] = static_cast<int16_t>(x.itop & 0x3FFu); c = t + 1u;                    // 09a0 XITOP vi1
            t = stall<0xF>(c, r20); b.storeVf(t, x.address(vi[1], 1), v20, 15u); c = t + 1u;     // 09a8
            t = stall<0xF>(c, r21); b.storeVf(t, x.address(vi[1], 2), v21, 15u); c = t + 1u;     // 09b0
            t = stall<0xF>(c, r22); b.storeVf(t, x.address(vi[1], 3), v22, 15u); c = t + 1u;     // 09b8
            t = stall<0xF>(c, r23); b.storeVf(t, x.address(vi[1], 5), v23, 15u); c = t + 1u;     // 09c0
            t = c; const bool noClip = static_cast<int16_t>(vi[6]) == 0; c = t + 1u;              // 09c8 IBEQ vi6, vi0, L09f0
            t = stall<0xF>(c, r24); b.storeVf(t, x.address(vi[1], 6), v24, 15u); c = t + 1u;     // 09d0 (delay)
            t = c;                                                                                // 09d8 / 09f0 XGKICK vi5
            x.xgkick(t, vi[5]);
            c = t + 1u;
            if (!noClip)
            {
                c += 1u;                                                                          // 09e0 B L0da0
            }
            t = stall<0xF>(c, r25); b.storeVf(t, x.address(vi[1], 7), v25, 15u); c = t + 1u;     // 09e8 / 09f8 SQ vf25, 7(vi1)

            writeBack();
            if (noClip)
            {
                t = c; c = t + 1u;                                                                // 0a00 (E-bit delay slot)
                x.cycle = c;
                x.end(c - 1u, 0x0a08u);
                return true;
            }
            x.cycle = c;
            s_translatedRun(x, 0x0da0u); // the clipper, translated
            return true;
        }

        // ------------------------------------------------------------------------------------------------------------
        // Skinned / lit character meshes: MSCAL 0x2198 (bone-weighted skinning, then transform + lighting), 0x26f0
        // (bone matrix setup, then the rigid lit loop at 0x27f0) and 0x27d0 (the rigid lit loop with the matrices
        // already set). Written pair by pair as the program runs, with the register file in locals: every pair issues
        // at max(next cycle, ready cycles of what it reads), VF results are ready 4 cycles later, ACC and integer
        // results 1 (ILW 4). FMACs set their flags with fmacLite, but the SUB pairs whose MAC the following FMANDs
        // read (and the program's last ones) are queued like the translated program does.
        struct Skin
        {
            Exec &x;
            Batch b;
            __m128 v[32];
            Ready r[32];
            __m128 acc;
            Ready ra;
            int32_t vi[16];
            uint64_t vr[16] = {};
            uint64_t c = 0;
            uint64_t t = 0;
            const __m128 zero = _mm_setzero_ps();
            // Q: the last committed value and the DIV in flight (as in batch07f0).
            float q = 0.0f;
            float qPending = 0.0f;
            uint64_t qReady = kNever;
            uint32_t diLast = 0u, diSticky = 0u;
            bool divided = false;

            explicit Skin(Exec &exec) : x(exec), b(exec)
            {
                for (int reg = 0; reg < 32; ++reg)
                    v[reg] = _mm_loadu_ps(x.vf[reg]);
                acc = _mm_loadu_ps(x.acc);
                std::memcpy(vi, x.vi, sizeof(vi));
                q = x.q;
                c = x.cycle;
            }

            PS2X_VU1C_INLINE void issue() { t = c; }
            PS2X_VU1C_INLINE void done() { c = t + 1u; }
            PS2X_VU1C_INLINE void nop() { c += 1u; }
            template <unsigned kMask>
            PS2X_VU1C_INLINE void needV(int reg) { t = stall<kMask>(t, r[reg]); }
            template <unsigned kMask>
            PS2X_VU1C_INLINE void needA() { t = stall<kMask>(t, ra); }
            PS2X_VU1C_INLINE void needI(int reg) { t = std::max(t, vr[reg]); }

            template <int kLane>
            PS2X_VU1C_INLINE __m128 bc(int reg) const
            {
                return _mm_shuffle_ps(v[reg], v[reg], _MM_SHUFFLE(kLane, kLane, kLane, kLane));
            }
            template <unsigned kMask>
            PS2X_VU1C_INLINE void setV(int reg, __m128 value)
            {
                if (reg == 0)
                    return;
                v[reg] = blend<static_cast<int>(kMask)>(v[reg], value);
                written<kMask>(r[reg], t + 4u);
            }
            template <unsigned kMask>
            PS2X_VU1C_INLINE void setA(__m128 value)
            {
                acc = blend<static_cast<int>(kMask)>(acc, value);
                written<kMask>(ra, t + 1u);
            }
            PS2X_VU1C_INLINE void setI(int reg, int32_t value, uint32_t latency = 1u)
            {
                vi[reg] = static_cast<int16_t>(value);
                vr[reg] = t + latency;
            }

            // Vector-order lane mask (x = 1) -> VU DEST field (x = 8).
            template <unsigned kMask>
            static constexpr uint8_t vu()
            {
                return static_cast<uint8_t>(((kMask & 1u) << 3) | ((kMask & 2u) << 1) | ((kMask & 4u) >> 1) |
                                            ((kMask & 8u) >> 3));
            }
            template <int kKind, bool kProductSum, unsigned kMask>
            PS2X_VU1C_INLINE __m128 lite(__m128 left, __m128 right, __m128 accv)
            {
                return b.lite<kKind, kProductSum>(vu<kMask>(), left, right, accv);
            }
            template <int kKind, bool kProductSum, unsigned kMask>
            PS2X_VU1C_INLINE __m128 queued(__m128 left, __m128 right, __m128 accv)
            {
                return b.queued<kKind, kProductSum>(t, vu<kMask>(), left, right, accv);
            }

            PS2X_VU1C_INLINE __m128 load(int base, int32_t offset) { return b.load(vi[base], offset); }
            PS2X_VU1C_INLINE __m128 loadU16(int32_t base)
            {
                const uint32_t address = x.addressU16(base);
                x.noteMemRead(address);
                return _mm_loadu_ps(reinterpret_cast<const float *>(x.mem + address));
            }
            PS2X_VU1C_INLINE int32_t loadVi(int base, int32_t offset, uint8_t lane)
            {
                return x.loadVi(x.address(vi[base], offset), lane);
            }
            template <unsigned kMask>
            PS2X_VU1C_INLINE void store(int reg, int base, int32_t offset)
            {
                b.storeVf(t, x.address(vi[base], offset), v[reg], vu<kMask>());
            }
            PS2X_VU1C_INLINE void storeViW(int reg, int base, int32_t offset)
            {
                b.storeViW(t, x.address(vi[base], offset), vi[reg]);
            }

            // MAX / MINI with a broadcast operand: per lane norm() then compare (no flags).
            static PS2X_VU1C_INLINE __m128 vmax(__m128 s, float o)
            {
                return _mm_max_ps(norm4(s), _mm_set1_ps(norm(o)));
            }
            static PS2X_VU1C_INLINE __m128 vmin(__m128 s, float o)
            {
                return _mm_min_ps(norm4(s), _mm_set1_ps(norm(o)));
            }

            PS2X_VU1C_INLINE float currentQ()
            {
                if (qReady <= t)
                {
                    q = qPending;
                    qReady = kNever;
                }
                return q;
            }
            // DIV Q, vf0w, <den>: waits for the FDIV unit, then issues at t.
            PS2X_VU1C_INLINE void divWait()
            {
                if (qReady != kNever)
                    t = std::max(t, qReady);
            }
            void divide(float den)
            {
                const float lnum = norm(x.vf[0][3]);
                const float lden = norm(den);
                uint32_t ldi = 0u;
                float lq = 0.0f;
                if (lden == 0.0f)
                {
                    ldi = lnum == 0.0f ? 0x10u : 0x20u;
                    lq = std::signbit(lnum) != std::signbit(lden) ? -std::numeric_limits<float>::max()
                                                                   : std::numeric_limits<float>::max();
                }
                else
                    lq = lnum / lden;
                uint32_t ignored = 0u;
                lq = normResult(lq, ignored);
                currentQ();
                qPending = normResult(lq, ignored);
                qReady = t + 7u;
                diLast = ldi & 0x30u;
                diSticky |= diLast;
                divided = true;
            }

            // ERSQRT P, <lane>: waits for the EFU, 18 cycles.
            PS2X_VU1C_INLINE void ersqrt(float value)
            {
                t = std::max(t, x.efuResource);
                const float lv = norm(value);
                float lr = lv;
                if (lr >= 0.0f)
                {
                    lr = std::sqrt(lr);
                    if (lr != 0.0f)
                        lr = 1.0f / lr;
                }
                x.queueP(t, lr, 18u);
            }
            PS2X_VU1C_INLINE void waitp()
            {
                t = std::max(t, x.efuResource);
                t = x.efuWait(t);
            }
            PS2X_VU1C_INLINE float mfp()
            {
                x.commitP(t);
                return x.p;
            }
            PS2X_VU1C_INLINE void loi(uint32_t bits)
            {
                x.i = norm(bitsFloat(bits));
                x.effects |= kEffectI;
            }
            PS2X_VU1C_INLINE void fmand(int dest, int mask)
            {
                x.commitTo(t);
                setI(dest, static_cast<int32_t>(x.mac & static_cast<uint32_t>(static_cast<uint16_t>(vi[mask]))));
            }
            PS2X_VU1C_INLINE void xgkick(int reg)
            {
                if (x.xgActive)
                    t = std::max(t, x.xgFinish());
                x.xgkick(t, vi[reg]);
            }

            // Registers, Q and the D/I bits back into the Exec, then the E-bit end (the end pair and its delay slot
            // are the last two pairs issued).
            void finish(uint32_t resumePc)
            {
                for (int reg = 1; reg < 32; ++reg)
                    _mm_storeu_ps(x.vf[reg], v[reg]);
                _mm_storeu_ps(x.acc, acc);
                std::memcpy(x.vi, vi, sizeof(vi));
                x.foldLite(b.signAcc, b.minAbsAcc);
                uint64_t lastReady = std::max(b.lastStore, maxReady(ra));
                for (int reg = 0; reg < 32; ++reg)
                    lastReady = std::max(lastReady, maxReady(r[reg]));
                for (int reg = 0; reg < 16; ++reg)
                    lastReady = std::max(lastReady, vr[reg]);
                if (qReady != kNever)
                    lastReady = std::max(lastReady, qReady);
                x.noteReady(lastReady);
                if (divided)
                {
                    t = kNever - 1u;
                    currentQ();
                    x.q = q;
                    x.status = (x.status & 0xFCFu) | diLast | (diSticky << 6);
                    x.effects |= kEffectDivide;
                }
                x.viBackupValid = false;
                g_vu1NativeRuns.fetch_add(1u, std::memory_order_relaxed);
                x.cycle = c;
                x.end(c - 1u, resumePc);
            }

            // BAL vi15, L1fb0 (after its delay slot): vf1..vf4 = [vf28..vf31 from (vi1)] x [vf1..vf4 from (vi2)];
            // JR vi15 and its delay slot.
            void bone1fb0()
            {
                for (int k = 0; k < 4; ++k)
                {
                    issue(); if (k < 3) needI(1); setV<15>(28 + k, load(1, k)); done();               // 1fb0.. LQ vf28+k, k(vi1)
                }
                for (int k = 0; k < 4; ++k)
                {
                    issue(); setV<15>(1 + k, load(2, k)); done();                // 1fd0.. LQ vf1+k, k(vi2)
                }
                for (int k = 1; k <= 4; ++k)
                {
                    issue();                                    // MULAx ACC, vf28, vfkx
                    setA<15>(lite<kFmacMul, false, 15>(v[28], bc<0>(k), zero)); done();
                    issue();                       // MADDAy ACC, vf29, vfky
                    setA<15>(lite<kFmacMadd, true, 15>(v[29], bc<1>(k), acc)); done();
                    issue();                       // MADDAz ACC, vf30, vfkz
                    setA<15>(lite<kFmacMadd, true, 15>(v[30], bc<2>(k), acc)); done();
                    issue();                       // MADDw vfk, vf31, vfkw
                    setV<15>(k, lite<kFmacMadd, true, 15>(v[31], bc<3>(k), acc)); done();
                }
                nop();                                                                      // 2070 delay slot
            }
        };

        // Shared preconditions of the skinning routines: nothing in flight, every register ready, vf16.y == 0 (no
        // branch to the 0x14c0 / 0x1a40 / 0x1a58 variants).
        bool skinReady(Exec &x)
        {
            if (x.flagCount != 0u || x.fdivPending || x.xgActive || x.viBackupValid || x.efuValid[0] ||
                x.efuValid[1] || x.liteSticky != 0u)
            {
                g_vu1NativeDeclinedWhy[0].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            const uint64_t start = x.cycle;
            bool ready = x.efuResource <= start;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t comp = 0; comp < 4u; ++comp)
                    ready = ready && x.vfReady[reg][comp] <= start;
            for (uint32_t reg = 0; reg < 16u; ++reg)
                ready = ready && x.viReady[reg] <= start;
            for (uint32_t comp = 0; comp < 4u; ++comp)
                ready = ready && x.accReady[comp] <= start;
            if (!ready)
            {
                g_vu1NativeDeclinedWhy[1].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            if ((floatBits(x.vf[16][1]) & 0xFFFFu) != 0u)
            {
                g_vu1NativeDeclinedWhy[2].fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            return true;
        }

        // Low 16 bits of a word of VU memory, sign-extended (ILW).
        int32_t memVi(const Exec &x, int32_t qword, uint32_t component)
        {
            uint32_t word = 0;
            std::memcpy(&word, x.mem + x.address(qword, 0) + component * 4u, sizeof(word));
            return static_cast<int16_t>(word & 0xFFFFu);
        }

        bool declineCount(Exec &x, bool bad)
        {
            if (bad)
                g_vu1NativeDeclinedWhy[3].fetch_add(1u, std::memory_order_relaxed);
            return bad;
        }

        // MSCAL 0x2198.
        bool skin2198(Exec &x)
        {
            if (!skinReady(x))
                return false;
            const int32_t top = static_cast<int32_t>(x.top & 0x3FFu);
            const int32_t groups = memVi(x, top, 0u) & 0x7FFF;
            if (declineCount(x, groups < 2)) // 1 vertex: the 0x2610 path
                return false;
            int32_t entries = 0;
            int32_t p = top + 1;
            for (int32_t g = 0; g < groups && entries <= 4096; ++g)
            {
                const int32_t n = memVi(x, p, 2u);
                if (n <= 0)
                {
                    entries = 1 << 30;
                    break;
                }
                entries += n;
                p += 3 * n;
            }
            if (declineCount(x, entries > 4096 ||
                                    x.cycle + 400u + 24u * static_cast<uint64_t>(entries) +
                                            96u * static_cast<uint64_t>(groups) >= x.budgetEnd))
                return false;

            Skin s(x);
            const __m128 zero = s.zero;
            __m128 *v = s.v;
            int32_t *vi = s.vi;

            s.issue(); s.setI(1, top); s.done();                                                    // 2198 XTOP vi1
            s.issue(); s.needI(1); s.setI(10, s.loadVi(1, 0, 1u), 4u); s.done();                    // 21a0 ILW.w vi10
            s.issue(); s.needI(1); s.setI(3, s.loadVi(1, 0, 8u), 4u); s.done();                     // 21a8 ILW.x vi3
            s.issue(); s.setI(4, vi[1] + 1); s.done();                                  // 21b0
            s.issue(); s.setI(11, vi[1] + 1); s.done();                                 // 21b8
            s.issue(); s.needI(1); s.needI(10); s.setI(10, vi[10] + vi[1]); s.done();               // 21c0 IADD vi10
            s.issue(); s.needV<2>(16); s.setI(1, 0); s.done();                                      // 21c8 MTIR vi1, vf16y
            s.issue(); s.setI(5, 0x7FFF); s.done();                                                 // 21d0
            s.issue(); s.needI(1); s.done();                                                        // 21d8 IBNE vi1
            s.issue(); s.needI(3); s.needI(5); s.setI(3, vi[3] & vi[5]); s.done();                  // 21e0 IAND vi3
            s.issue(); s.needI(11); s.setV<8>(24, s.load(11, 2)); s.done();                         // 21e8 LQ.w vf24
            s.issue(); s.needI(11); s.setI(5, s.loadVi(11, 0, 2u), 4u); s.done();                   // 21f0 ILW.z vi5
            s.issue(); s.needI(11); s.setI(1, s.loadVi(11, 0, 4u), 4u); s.done();                   // 21f8 ILW.y vi1
            s.issue(); s.needI(11); s.setV<1>(21, s.load(11, 0)); s.done();                         // 2200 LQ.x vf21
            s.issue(); s.needI(11); s.setV<7>(23, s.load(11, 2)); s.done();                         // 2208 LQ.xyz vf23
            s.issue(); s.needI(11); s.setV<15>(20, s.load(11, 1)); s.done();                        // 2210 LQ vf20

            // ---- phase 1: one blended position + normal per group (L2218), one bone per entry (L2238)
            for (;;)
            {
                s.issue(); s.needI(1);                                                              // 2218
                s.setV<15>(22, s.lite<kFmacAdd, false, 15>(v[0], s.bc<0>(0), zero));                // ADDx vf22, vf0, vf0x
                s.setV<15>(28, s.load(1, 0)); s.done();                                             // LQ vf28, 0(vi1)
                s.issue(); s.needI(1);                                                              // 2220
                s.setV<7>(24, s.lite<kFmacAdd, false, 7>(v[0], s.bc<0>(0), zero));                 // ADDx.xyz vf24
                s.setV<15>(29, s.load(1, 1)); s.done();                                             // LQ vf29, 1(vi1)
                s.issue(); s.needV<7>(23); s.needI(1);                                              // 2228
                s.setV<7>(25, itof0(v[23]));                                                        // ITOF0.xyz vf25, vf23
                s.setV<15>(30, s.load(1, 2)); s.done();                                             // LQ vf30, 2(vi1)
                s.issue();                                              // 2230
                s.setV<1>(21, itof12(v[21]));                                                       // ITOF12.x vf21
                s.setV<15>(31, s.load(1, 3)); s.done();                                             // LQ vf31, 3(vi1)
                for (;;)
                {
                    s.issue(); s.needV<15>(28); s.needV<1>(20); s.needI(11);                        // 2238
                    s.setA<15>(s.lite<kFmacMul, false, 15>(v[28], s.bc<0>(20), zero));              // MULAx ACC, vf28, vf20x
                    s.setI(11, vi[11] + 3); s.done();                                               // IADDIU vi11, vi11, 3
                    s.issue(); s.needV<15>(29); s.needV<2>(20); s.needI(5);          // 2240
                    s.setA<15>(s.lite<kFmacMadd, true, 15>(v[29], s.bc<1>(20), s.acc));             // MADDAy ACC, vf29, vf20y
                    s.setI(5, vi[5] - 1); s.done();                                                 // ISUBIU vi5, vi5, 1
                    s.issue(); s.needV<15>(30); s.needV<4>(20);         // 2248
                    s.setA<15>(s.lite<kFmacMadd, true, 15>(v[30], s.bc<2>(20), s.acc));             // MADDAz ACC, vf30, vf20z
                    s.setI(1, s.loadVi(11, 0, 4u), 4u); s.done();                                   // ILW.y vi1, 0(vi11)
                    s.issue();                      // 2250
                    s.setV<15>(26, s.lite<kFmacMadd, true, 15>(v[31], s.bc<3>(0), s.acc));          // MADDw vf26, vf31, vf0w
                    s.setV<1>(27, v[21]); s.done();                                                 // MOVE.x vf27, vf21
                    s.issue();                         // 2258
                    s.setA<7>(s.lite<kFmacMul, false, 7>(v[28], s.bc<0>(25), zero));                // MULAx.xyz ACC, vf28, vf25x
                    s.setV<1>(21, s.load(11, 0)); s.done();                                         // LQ.x vf21, 0(vi11)
                    s.issue();           // 2260
                    s.setA<7>(s.lite<kFmacMadd, true, 7>(v[29], s.bc<1>(25), s.acc));               // MADDAy.xyz
                    s.setV<7>(23, s.load(11, 2)); s.done();                                         // LQ.xyz vf23, 2(vi11)
                    s.issue();           // 2268
                    s.setV<7>(19, s.lite<kFmacMadd, true, 7>(v[30], s.bc<2>(25), s.acc));           // MADDz.xyz vf19
                    s.setV<15>(20, s.load(11, 1)); s.done();                                        // LQ vf20, 1(vi11)
                    s.issue();                          // 2270
                    s.setV<7>(26, s.lite<kFmacMul, false, 7>(v[26], s.bc<0>(27), zero));            // MULx.xyz vf26, vf26, vf27x
                    s.setV<15>(28, s.load(1, 0)); s.done();                                         // LQ vf28, 0(vi1)
                    s.issue();                                          // 2278
                    s.setA<7>(s.lite<kFmacAdd, false, 7>(v[24], s.bc<0>(0), zero));                 // ADDAx.xyz ACC, vf24, vf0x
                    s.setV<15>(29, s.load(1, 1)); s.done();                                         // LQ vf29, 1(vi1)
                    s.issue();                                          // 2280
                    s.setV<7>(25, itof0(v[23]));                                                    // ITOF0.xyz vf25, vf23
                    s.setV<15>(30, s.load(1, 2)); s.done();                                         // LQ vf30, 2(vi1)
                    s.issue();                                          // 2288
                    s.setV<1>(21, itof12(v[21]));                                                   // ITOF12.x vf21
                    s.setV<15>(31, s.load(1, 3)); s.done();                                         // LQ vf31, 3(vi1)
                    s.issue();                          // 2290
                    s.setV<7>(22, s.lite<kFmacAdd, false, 7>(v[22], v[26], zero));                  // ADD.xyz vf22, vf22, vf26
                    const bool more = static_cast<int16_t>(vi[5]) != 0; s.done();                   // IBNE vi5, vi0, L2238
                    s.issue();                        // 2298 (delay)
                    s.setV<7>(24, s.lite<kFmacMadd, true, 7>(v[19], s.bc<0>(27), s.acc));           // MADDx.xyz vf24
                    s.loi(0x42800000u); s.done();                                                   // LOI 64
                    if (!more)
                        break;
                }
                s.issue(); s.setV<1>(30, _mm_set1_ps(s.mfp())); s.done();                           // 22a0 MFP.x vf30, P
                s.issue(); s.needI(11); s.setI(1, s.loadVi(11, 0, 4u), 4u); s.done();               // 22a8 ILW.y vi1
                s.issue(); s.needI(11);                                                             // 22b0
                s.setV<1>(29, s.lite<kFmacAdd, false, 1>(v[0], s.bc<3>(0), zero));                  // ADDw.x vf29, vf0, vf0w
                s.setV<1>(21, s.load(11, 0)); s.done();                                             // LQ.x vf21, 0(vi11)
                s.issue();                                             // 22b8
                s.setV<7>(28, s.lite<kFmacMul, false, 7>(v[24], v[24], zero));                      // MUL.xyz vf28, vf24, vf24
                s.setV<7>(23, s.load(11, 2)); s.done();                                             // LQ.xyz vf23, 2(vi11)
                s.issue();                             // 22c0
                s.setV<7>(17, s.lite<kFmacMul, false, 7>(v[18], s.bc<0>(30), zero));                // MULx.xyz vf17, vf18, vf30x
                s.setV<15>(20, s.load(11, 1)); s.done();                                            // LQ vf20, 1(vi11)
                s.issue(); s.setV<8>(17, v[18]); s.done();                          // 22c8 MOVE.w vf17, vf18
                s.issue(); s.setV<15>(18, v[24]); s.done();                        // 22d0 MOVE vf18, vf24
                s.issue();                                             // 22d8
                s.setA<1>(s.lite<kFmacAdd, false, 1>(v[28], s.bc<1>(28), zero));                    // ADDAy.x ACC, vf28, vf28y
                s.setV<8>(24, s.load(11, 2)); s.done();                                             // LQ.w vf24, 2(vi11)
                s.issue();               // 22e0
                s.setV<1>(28, s.lite<kFmacMadd, true, 1>(v[29], s.bc<2>(28), s.acc));               // MADDz.x vf28, vf29, vf28z
                s.setI(5, s.loadVi(11, 0, 2u), 4u); s.done();                                       // ILW.z vi5, 0(vi11)
                s.issue();                             // 22e8
                s.setV<7>(17, s.lite<kFmacMul, false, 7>(v[17], _mm_set1_ps(x.i), zero));           // MULi.xyz vf17, vf17, I
                s.store<15>(22, 4, 2); s.done();                                                    // SQ vf22, 2(vi4)
                s.issue(); s.setI(3, vi[3] - 1); s.done();                              // 22f0 ISUBIU vi3
                s.issue(); s.setI(4, vi[4] + 3); s.done();                              // 22f8 IADDIU vi4
                s.issue(); s.ersqrt(lanef(v[28], 0)); s.done();                     // 2300 ERSQRT P, vf28x
                s.issue(); const bool more = static_cast<int16_t>(vi[3]) != 0; s.done(); // 2308 IBNE vi3
                s.issue(); s.store<15>(17, 4, -5); s.done();           // 2310 SQ vf17, -5(vi4)
                if (!more)
                    break;
            }
            s.issue(); s.waitp(); s.done();                                                         // 2318 WAITP
            s.issue(); s.setV<1>(30, _mm_set1_ps(s.mfp())); s.done();                               // 2320 MFP.x vf30, P
            s.issue(); s.needV<7>(18); s.needV<1>(30);                                              // 2328
            s.setV<7>(18, s.lite<kFmacMul, false, 7>(v[18], s.bc<0>(30), zero)); s.done();          // MULx.xyz vf18
            s.issue(); s.needV<7>(18);                                                              // 2330
            s.setV<7>(18, s.lite<kFmacMul, false, 7>(v[18], _mm_set1_ps(x.i), zero)); s.done();     // MULi.xyz vf18
            s.issue(); s.needV<15>(18); s.store<15>(18, 4, -2); s.done();               // 2338 SQ vf18, -2(vi4)

            // ---- phase 2: transform + lighting per vertex
            s.issue(); s.setI(2, top); s.done();                                                    // 2340 XTOP vi2
            s.issue(); s.setV<7>(24, s.load(2, 2)); s.done();                           // 2348 LQ.xyz vf24
            s.issue(); s.setV<15>(20, s.load(2, 3)); s.done();                          // 2350 LQ vf20
            s.issue(); s.setI(12, s.loadVi(2, 0, 8u), 4u); s.done();                    // 2358 ILW.x vi12
            s.issue(); s.setV<15>(1, s.load(0, 0)); s.done();                                       // 2360 LQ vf1, 0(vi0)
            s.issue();                                               // 2368
            s.setA<7>(s.lite<kFmacMul, false, 7>(v[5], s.bc<0>(24), zero));                         // MULAx.xyz ACC, vf5, vf24x
            s.setV<15>(2, s.load(0, 1)); s.done();                                                  // LQ vf2, 1(vi0)
            s.issue();                                 // 2370
            s.setA<7>(s.lite<kFmacMadd, true, 7>(v[6], s.bc<1>(24), s.acc));                        // MADDAy.xyz
            s.setV<15>(3, s.load(0, 2)); s.done();                                                  // LQ vf3, 2(vi0)
            s.issue();                                 // 2378
            s.setV<7>(24, s.lite<kFmacMadd, true, 7>(v[7], s.bc<2>(24), s.acc));                    // MADDz.xyz vf24
            s.setV<15>(4, s.load(0, 3)); s.done();                                                  // LQ vf4, 3(vi0)
            s.issue();                                              // 2380
            s.setA<15>(s.lite<kFmacMul, false, 15>(v[1], s.bc<0>(20), zero));                       // MULAx ACC, vf1, vf20x
            s.setI(1, 0x7FFF); s.done();                                                            // IADDIU vi1, vi0, 0x7fff
            s.issue();      // 2388
            s.setA<15>(s.lite<kFmacMadd, true, 15>(v[2], s.bc<1>(20), s.acc));                      // MADDAy ACC, vf2, vf20y
            s.setI(12, vi[12] & vi[1]); s.done();                                                   // IAND vi12, vi12, vi1
            s.issue();     // 2390
            s.setA<15>(s.lite<kFmacMadd, true, 15>(v[3], s.bc<2>(20), s.acc));                      // MADDAz ACC, vf3, vf20z
            s.setI(12, vi[12] + vi[10]); s.done();                                                  // IADD vi12, vi12, vi10
            s.issue();                                                // 2398
            s.setV<15>(25, Skin::vmax(v[24], x.vf[0][0]));                                          // MAXx vf25, vf24, vf0x
            s.setI(12, vi[12] - 1); s.done();                                                       // ISUBIU vi12, vi12, 1
            s.issue(); s.setI(11, vi[2] + 1); s.done();                                 // 23a0 IADDIU vi11
            s.issue(); s.done();                                          // 23a8 IBEQ (not taken)
            s.issue(); s.setV<1>(26, s.load(0, 19)); s.done();                                      // 23b0 LQ.x vf26, 19(vi0)
            s.issue(); s.needV<15>(4); s.needV<8>(20); s.needI(10);                  // 23b8
            s.setV<15>(21, s.lite<kFmacMadd, true, 15>(v[4], s.bc<3>(20), s.acc));                  // MADDw vf21, vf4, vf20w
            s.setV<15>(28, s.loadU16(vi[10])); s.setI(10, vi[10] + 1); s.done();                    // LQI vf28, (vi10++)
            s.issue(); s.needI(11); s.setI(5, s.loadVi(11, 1, 1u), 4u); s.done();                   // 23c0 ILW.w vi5
            s.issue(); s.needI(11); s.setI(11, vi[11] + 3); s.done();                               // 23c8 IADDIU vi11
            s.issue();                                              // 23d0
            s.setV<8>(26, s.lite<kFmacMul, false, 8>(v[16], s.bc<0>(26), zero));                    // MULx.w vf26, vf16, vf26x
            s.setI(13, 0xD0); s.done();                                                             // IADDIU vi13, vi0, 0xd0
            s.issue(); s.divWait();                                 // 23d8
            s.setV<3>(28, itof12(v[28]));                                                           // ITOF12.xy vf28
            s.divide(lanef(v[21], 3)); s.done();                                                    // DIV Q, vf0w, vf21w
            s.issue(); s.setV<7>(24, s.load(11, 1)); s.done();                         // 23e0 LQ.xyz vf24
            // The lighting / transform block shared by the prologue and the loop (23e8..2438 / 2488..24d8).
            const auto light = [&](bool inLoop)
            {
                s.issue();                   // MULAx.xyz ACC, vf9, vf25x
                if (inLoop) s.fmand(1, 13);                                                         //   | FMAND vi1, vi13
                s.setA<7>(s.lite<kFmacMul, false, 7>(v[9], s.bc<0>(25), zero)); s.done();
                s.issue();     // MADDAy.xyz ACC, vf10, vf25y
                if (inLoop) s.fmand(1, 1);                                                          //   | FMAND vi1, vi1
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[10], s.bc<1>(25), s.acc)); s.done();
                s.issue();               // MADDAz.xyz ACC, vf11, vf25z
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[11], s.bc<2>(25), s.acc));
                s.setV<15>(20, s.load(11, 2)); s.done();                                            //   | LQ vf20, 2(vi11)
                s.issue();                           // MADDw.xyz vf26, vf12, vf0w
                s.setV<7>(26, s.lite<kFmacMadd, true, 7>(v[12], s.bc<3>(0), s.acc));
                s.setV<15>(22, v[21]); s.done();                                                    //   | MOVE vf22, vf21
                s.issue();    // MULAx.xyz ACC, vf5, vf24x
                s.setA<7>(s.lite<kFmacMul, false, 7>(v[5], s.bc<0>(24), zero));
                if (inLoop) s.setI(9, vi[8] & vi[1]);                                               //   | IAND vi9, vi8, vi1
                s.done();
                s.issue(); 
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[6], s.bc<1>(24), s.acc));                    // MADDAy.xyz ACC, vf6, vf24y
                if (inLoop) s.setI(8, vi[7] & vi[1]);                                               //   | IAND vi8, vi7, vi1
                s.done();
                s.issue();      // MADDz.xyz vf24, vf7, vf24z
                s.setV<7>(24, s.lite<kFmacMadd, true, 7>(v[7], s.bc<2>(24), s.acc));
                if (inLoop) s.setI(7, vi[1]);                                                       //   | IADD vi7, vi0, vi1
                s.done();
                s.issue();   // MULAx ACC, vf1, vf20x
                s.setA<15>(s.lite<kFmacMul, false, 15>(v[1], s.bc<0>(20), zero));
                if (inLoop) s.setI(1, vi[6] - vi[9]);                                               //   | ISUB vi1, vi6, vi9
                s.done();
                s.issue();               // MADDAy ACC, vf2, vf20y
                s.setA<15>(s.lite<kFmacMadd, true, 15>(v[2], s.bc<1>(20), s.acc));
                s.setI(6, vi[5] - 0x7F31); s.done();                                                //   | ISUBIU vi6, vi5, 0x7f31
                s.issue();                           // MADDAz ACC, vf3, vf20z
                
                s.setA<15>(s.lite<kFmacMadd, true, 15>(v[3], s.bc<2>(20), s.acc));
                if (inLoop) s.store<15>(23, 11, -4);                                                //   | SQ vf23, -4(vi11)
                else s.loi(0x437F0000u);                                                            //   | LOI 255
                s.done();
                s.issue();            // MAXx vf25, vf24, vf0x
                s.setV<15>(25, Skin::vmax(v[24], x.vf[0][0]));
                if (inLoop) s.store<15>(27, 11, -5);                                                //   | SQ vf27, -5(vi11)
                s.done();
            };
            light(false);                                                                           // 23e8..2438
            s.issue();                                                             // 2440
            s.setV<7>(22, s.lite<kFmacMul, false, 7>(v[22], _mm_set1_ps(s.currentQ()), zero)); s.done(); // MULq.xyz vf22
            s.issue();                                    // 2448
            s.setV<7>(29, s.lite<kFmacMul, false, 7>(v[28], _mm_set1_ps(s.currentQ()), zero));      // MULq.xyz vf29, vf28, Q
            bool loop = static_cast<int16_t>(vi[12]) != static_cast<int16_t>(vi[10]); s.done();     // IBEQ vi12, vi10, L24f8
            s.issue(); s.setV<15>(27, Skin::vmin(v[26], x.i)); s.done();           // 2450 MINIi vf27, vf26, I

            // The per-vertex head shared by the loop and the tail (2458..2480 / 24f8..2520).
            const auto head = [&](bool loadNormal)
            {
                s.issue(); s.needV<15>(4); s.needV<8>(20); s.needI(10);              // MADDw vf21, vf4, vf20w
                s.setV<15>(21, s.lite<kFmacMadd, true, 15>(v[4], s.bc<3>(20), s.acc));
                s.setV<15>(28, s.loadU16(vi[10])); s.setI(10, vi[10] + 1); s.done();                //   | LQI vf28, (vi10++)
                s.issue(); s.needV<15>(22); s.needI(11);                                            // FTOI4 vf23, vf22
                s.setV<15>(23, ftoi(v[22], 16.0f));
                s.setI(5, s.loadVi(11, 1, 1u), 4u); s.done();                                       //   | ILW.w vi5, 1(vi11)
                s.issue(); s.needV<11>(22); s.needI(11);                                            // SUB.xyw vf31, vf13, vf22
                s.setV<11>(31, s.queued<kFmacSub, false, 11>(v[13], v[22], zero));
                s.setI(11, vi[11] + 3); s.done();                                                   //   | IADDIU vi11, vi11, 3
                s.issue();                                                         // SUB.xyw vf31, vf22, vf14
                s.setV<11>(31, s.queued<kFmacSub, false, 11>(v[22], v[14], zero)); s.done();
                s.issue(); s.divWait();                             // ITOF12.xy vf28, vf28
                s.setV<3>(28, itof12(v[28]));
                s.divide(lanef(v[21], 3)); s.done();                                                //   | DIV Q, vf0w, vf21w
                s.issue();                             // FTOI0 vf27, vf27
                s.setV<15>(27, ftoi(v[27], 1.0f));
                if (loadNormal) s.setV<7>(24, s.load(11, 1));                                       //   | LQ.xyz vf24, 1(vi11)
                s.done();
            };
            while (loop)
            {
                head(true);                                                                         // 2458..2480
                light(true);                                                                        // 2488..24d8
                s.issue();                            // 24e0
                s.setV<7>(22, s.lite<kFmacMul, false, 7>(v[22], _mm_set1_ps(s.currentQ()), zero));  // MULq.xyz vf22
                s.store<15>(29, 11, -6); s.done();                                                  //   | SQ vf29, -6(vi11)
                s.issue();                                // 24e8
                s.setV<7>(29, s.lite<kFmacMul, false, 7>(v[28], _mm_set1_ps(s.currentQ()), zero));  // MULq.xyz vf29, vf28, Q
                loop = static_cast<int16_t>(vi[12]) != static_cast<int16_t>(vi[10]); s.done();      //   | IBNE vi12, vi10
                s.issue();                                // 24f0 (delay)
                s.setV<15>(27, Skin::vmin(v[26], x.i));                                             // MINIi vf27, vf26, I
                s.storeViW(1, 11, -4); s.done();                                                    //   | ISW.w vi1, -4(vi11)
            }

            // ---- L24f8: the last vertex
            head(false);                                                                            // 24f8..2520
            s.issue(); s.fmand(1, 13);                  // 2528
            s.setA<7>(s.lite<kFmacMul, false, 7>(v[9], s.bc<0>(25), zero)); s.done();
            s.issue(); s.fmand(1, 1);     // 2530
            s.setA<7>(s.lite<kFmacMadd, true, 7>(v[10], s.bc<1>(25), s.acc)); s.done();
            s.issue();                                // 2538
            s.setA<7>(s.lite<kFmacMadd, true, 7>(v[11], s.bc<2>(25), s.acc)); s.done();
            s.issue();                               // 2540
            s.setV<7>(26, s.lite<kFmacMadd, true, 7>(v[12], s.bc<3>(0), s.acc));                    // MADDw.xyz vf26
            s.setV<15>(22, v[21]); s.done();                                                        //   | MOVE vf22, vf21
            s.issue(); s.setI(9, vi[8] & vi[1]); s.done();                  // 2548 IAND vi9
            s.issue(); s.setI(8, vi[7] & vi[1]); s.done();                  // 2550 IAND vi8
            s.issue(); s.setI(7, vi[1]); s.done();                                      // 2558 IADD vi7
            s.issue();                                      // 2560
            s.setV<7>(22, s.lite<kFmacMul, false, 7>(v[22], _mm_set1_ps(s.currentQ()), zero));      // MULq.xyz vf22
            s.setI(1, vi[6] - vi[9]); s.done();                                                     //   | ISUB vi1, vi6, vi9
            s.issue(); s.setI(6, vi[5] - 0x7F31); s.done();                             // 2568 ISUBIU vi6
            s.issue(); s.store<15>(29, 11, -6); s.done();             // 2570 SQ vf29, -6(vi11)
            s.issue();                                // 2578
            s.setV<7>(29, s.lite<kFmacMul, false, 7>(v[28], _mm_set1_ps(s.currentQ()), zero));      // MULq.xyz vf29
            s.store<15>(27, 11, -5); s.done();                                                      //   | SQ vf27, -5(vi11)
            s.issue();                               // 2580
            s.setV<15>(27, Skin::vmin(v[26], x.i));                                                 // MINIi vf27, vf26, I
            s.store<15>(23, 11, -4); s.done();                                                      //   | SQ vf23, -4(vi11)
            s.issue();                                    // 2588
            s.setV<15>(23, ftoi(v[22], 16.0f));                                                     // FTOI4 vf23, vf22
            s.storeViW(1, 11, -4); s.done();                                                        //   | ISW.w vi1, -4(vi11)
            s.issue();                                                // 2590
            s.setV<11>(31, s.queued<kFmacSub, false, 11>(v[13], v[22], zero));                      // SUB.xyw vf31, vf13, vf22
            s.setI(11, vi[11] + 3); s.done();                                                       //   | IADDIU vi11
            s.issue();                                                             // 2598
            s.setV<11>(31, s.queued<kFmacSub, false, 11>(v[22], v[14], zero)); s.done();            // SUB.xyw vf31, vf22, vf14
            s.issue();                               // 25a0
            s.setV<15>(27, ftoi(v[27], 1.0f));                                                      // FTOI0 vf27, vf27
            s.store<15>(29, 11, -6); s.done();                                                      //   | SQ vf29, -6(vi11)
            s.issue(); s.store<15>(23, 11, -4); s.done();             // 25a8 SQ vf23, -4(vi11)
            s.issue(); s.fmand(1, 13); s.done();                                       // 25b0 FMAND vi1, vi13
            s.issue(); s.fmand(1, 1); s.done();                                         // 25b8 FMAND vi1, vi1
            s.issue(); s.setI(9, vi[8] & vi[1]); s.done();                  // 25c0 IAND vi9
            s.issue(); s.setI(8, vi[7] & vi[1]); s.done();                  // 25c8 IAND vi8
            s.issue(); s.setI(7, vi[1]); s.done();                                      // 25d0 IADD vi7
            s.issue(); s.setI(1, vi[6] - vi[9]); s.done();                  // 25d8 ISUB vi1
            s.issue(); s.store<15>(27, 11, -5); s.done();             // 25e0 SQ vf27, -5(vi11)
            s.issue(); s.storeViW(1, 11, -4); s.done();                    // 25e8 ISW.w vi1, -4(vi11)
            s.issue(); s.xgkick(2); s.done();                                           // 25f0 XGKICK vi2
            s.nop(); s.nop(); s.nop();                                                              // 25f8, 2600 [E], 2608
            s.finish(0x2610u);
            return true;
        }

        // MSCAL 0x26f0 (entry26f0) or 0x27d0: the rigid lit vertex loop at 0x27f0.
        bool skin27f0(Exec &x, bool entry26f0)
        {
            if (!skinReady(x))
                return false;
            const int32_t top = static_cast<int32_t>(x.top & 0x3FFu);
            const int32_t count = memVi(x, top, 0u) & 0x7FFF;
            if (declineCount(x, count < 2 || // 1 vertex: the 0x2b40 path
                                    x.cycle + 600u + 48u * static_cast<uint64_t>(count) >= x.budgetEnd))
                return false;

            Skin s(x);
            const __m128 zero = s.zero;
            __m128 *v = s.v;
            int32_t *vi = s.vi;

            if (entry26f0)
            {
                s.issue(); s.setV<8>(5, s.lite<kFmacSub, false, 8>(v[0], v[0], zero));                  // 26f0 SUB.w vf5, vf0, vf0
                s.setI(3, top); s.done();                                                               //   | XTOP vi3
                s.issue(); s.setV<8>(6, s.lite<kFmacSub, false, 8>(v[0], v[0], zero));     // 26f8 SUB.w vf6
                s.setI(2, s.loadVi(3, 0, 1u), 4u); s.done();                                            //   | ILW.w vi2, 0(vi3)
                s.issue(); s.setV<8>(7, s.lite<kFmacSub, false, 8>(v[0], v[0], zero));                  // 2700 SUB.w vf7
                s.setI(15, 0x2710 / 8); s.done();                                                       //   | BAL vi15, L1fb0
                s.issue(); s.setV<15>(8, s.lite<kFmacAdd, false, 15>(v[0], s.bc<0>(0), zero));          // 2708 ADDx vf8, vf0, vf0x
                s.setI(1, 8); s.done();                                                                 //   | IADDIU vi1, vi0, 8
                s.bone1fb0();
                s.issue(); s.needV<7>(1);                                                               // 2710
                s.setV<7>(5, s.lite<kFmacAdd, false, 7>(v[1], s.bc<0>(0), zero));                       // ADDx.xyz vf5, vf1, vf0x
                s.setV<1>(21, s.load(0, 19)); s.done();                                                 //   | LQ.x vf21, 19(vi0)
                s.issue(); s.needV<2>(16); s.setI(1, 0); s.done();                                      // 2718 MTIR vi1, vf16y
                s.issue(); s.needV<7>(2);                                                               // 2720
                s.setV<7>(6, s.lite<kFmacAdd, false, 7>(v[2], s.bc<0>(0), zero));                       // ADDx.xyz vf6, vf2, vf0x
                s.setI(7, 0xD0); s.done();                                                              //   | IADDIU vi7, vi0, 0xd0
                s.issue(); s.done();                                                        // 2728 IBNE vi1 (not taken)
                s.issue();                                                               // 2730
                s.setV<7>(7, s.lite<kFmacAdd, false, 7>(v[3], s.bc<0>(0), zero));                       // ADDx.xyz vf7, vf3, vf0x
                s.setI(8, 0xD0); s.done();                                                              //   | IADDIU vi8, vi0, 0xd0
                s.issue(); s.needV<7>(5);                                                               // 2738 MULA.xyz ACC, vf5, vf5
                s.setA<7>(s.lite<kFmacMul, false, 7>(v[5], v[5], zero)); s.done();
                s.issue(); s.needV<7>(6);                                                 // 2740 MADDA.xyz ACC, vf6, vf6
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[6], v[6], s.acc)); s.done();
                s.issue(); s.needV<7>(7);                                                 // 2748 MADD.xyz vf31, vf7, vf7
                s.setV<7>(31, s.lite<kFmacMadd, true, 7>(v[7], v[7], s.acc)); s.done();
                s.issue(); s.needV<1>(31); s.ersqrt(lanef(v[31], 0)); s.done();                         // 2750 ERSQRT P, vf31x
                s.issue(); s.waitp(); s.done();                                                         // 2758 WAITP
                s.issue(); s.setV<1>(31, _mm_set1_ps(s.mfp())); s.done();                               // 2760 MFP.x vf31
                s.issue(); s.ersqrt(lanef(v[31], 1)); s.done();                         // 2768 ERSQRT P, vf31y
                s.issue(); s.waitp(); s.done();                                                         // 2770 WAITP
                s.issue(); s.setV<2>(31, _mm_set1_ps(s.mfp())); s.done();                               // 2778 MFP.y vf31
                s.issue(); s.ersqrt(lanef(v[31], 2)); s.done();                         // 2780 ERSQRT P, vf31z
                s.issue(); s.waitp(); s.done();                                                         // 2788 WAITP
                s.issue(); s.setV<4>(31, _mm_set1_ps(s.mfp())); s.done();                               // 2790 MFP.z vf31
                s.issue(); s.needV<7>(31);                                               // 2798 MUL.xyz vf5, vf5, vf31
                s.setV<7>(5, s.lite<kFmacMul, false, 7>(v[5], v[31], zero)); s.done();
                s.issue(); s.needV<7>(31);                                               // 27a0 MUL.xyz vf6
                s.setV<7>(6, s.lite<kFmacMul, false, 7>(v[6], v[31], zero)); s.done();
                s.issue(); s.needV<7>(31);                                               // 27a8 MUL.xyz vf7
                s.setV<7>(7, s.lite<kFmacMul, false, 7>(v[7], v[31], zero)); s.done();
                s.issue(); s.setI(15, 0x27c0 / 8); s.done();                                            // 27b0 BAL vi15, L1fb0
                s.issue(); s.setI(1, 0); s.done();                                                      // 27b8 IADDIU vi1, vi0, 0
                s.bone1fb0();
                s.nop();                                                                                // 27c0 B L27f0
                s.issue(); s.needV<8>(16); s.needV<1>(21); s.needI(3);                                 // 27c8
                s.setV<8>(21, s.lite<kFmacMul, false, 8>(v[16], s.bc<0>(21), zero));                    // MULx.w vf21, vf16, vf21x
                s.setI(2, s.loadVi(3, 0, 8u), 4u); s.done();                                            //   | ILW.x vi2, 0(vi3)
            }
            else
            {
                s.issue(); s.needV<2>(16); s.setI(1, 0); s.done();                                      // 27d0 MTIR vi1, vf16y
                s.issue(); s.setI(3, top); s.done();                                                    // 27d8 XTOP vi3
                s.issue(); s.needI(1); s.done();                                                        // 27e0 IBNE vi1 (not taken)
                s.issue(); s.needI(3); s.setI(2, s.loadVi(3, 0, 8u), 4u); s.done();                     // 27e8 ILW.x vi2
            }

            // ---- L27f0
            s.issue(); s.needI(3); s.setI(5, vi[3] + 1); s.done();                                      // 27f0 IADDIU vi5
            s.issue(); s.setI(1, 0x7FFF); s.done();                                                     // 27f8
            s.issue(); s.needI(2); s.setI(2, vi[2] & vi[1]); s.done();                      // 2800 IAND vi2
            s.issue(); s.setI(1, vi[2] + vi[2]); s.done();                                  // 2808 IADD vi1
            s.issue(); s.setI(2, vi[2] + vi[1]); s.done();                      // 2810 IADD vi2
            s.issue(); s.setI(2, vi[2] + vi[5]); s.done();                      // 2818 IADD vi2
            s.issue(); s.setI(13, 0xD0); s.done();                                                      // 2820
            s.issue(); s.setI(2, vi[2] - 3); s.done();                                      // 2828 ISUBIU vi2
            s.issue(); s.setV<15>(20, s.load(5, 0)); s.done();                              // 2830 LQ vf20
            s.issue(); s.setV<7>(27, s.load(5, 1)); s.done();                               // 2838 LQ.xyz vf27
            s.issue(); s.loi(0x437F0000u); s.done();                                                    // 2840 LOI 255
            s.nop();                                                                                    // 2848
            s.issue(); s.needV<7>(27); s.setV<7>(28, itof0(v[27])); s.done();                           // 2850 ITOF0.xyz vf28
            s.nop(); s.nop(); s.nop();                                                                  // 2858..2868
            // The normal transform (2870..2880 / 2918..2928 / 29c0..29d0).
            const auto normal = [&](bool inLoop) -> bool
            {
                s.issue();   // MULAx.xyz ACC, vf5, vf28x
                s.setA<7>(s.lite<kFmacMul, false, 7>(v[5], s.bc<0>(28), zero));
                if (inLoop) s.store<15>(30, 5, -5);                                                     //   | SQ vf30, -5(vi5)
                s.done();
                s.issue(); 
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[6], s.bc<1>(28), s.acc));                        // MADDAy.xyz ACC, vf6, vf28y
                const bool equal = static_cast<int16_t>(vi[2]) == static_cast<int16_t>(vi[5]); s.done(); //   | IBEQ/IBNE vi2, vi5
                s.issue(); 
                s.setV<7>(28, s.lite<kFmacMadd, true, 7>(v[7], s.bc<2>(28), s.acc));                    // MADDz.xyz vf28, vf7, vf28z
                if (inLoop) s.storeViW(6, 5, -4);                                                       //   | ISW.w vi6, -4(vi5)
                s.done();
                return equal;
            };
            // The position transform (2888..28a8 / 2930..2950 / 29d8..29f8).
            const auto position = [&](bool clipFlags)
            {
                s.issue(); s.needV<15>(1); s.needV<1>(20);                                              // MULAx ACC, vf1, vf20x
                s.setA<15>(s.lite<kFmacMul, false, 15>(v[1], s.bc<0>(20), zero)); s.done();
                s.issue(); s.needV<15>(2); s.needV<2>(20);                               // MADDAy ACC, vf2, vf20y
                s.setA<15>(s.lite<kFmacMadd, true, 15>(v[2], s.bc<1>(20), s.acc)); s.done();
                s.issue(); s.needV<15>(3); s.needV<4>(20); s.needI(5);                   // MADDAz ACC, vf3, vf20z
                s.setA<15>(s.lite<kFmacMadd, true, 15>(v[3], s.bc<2>(20), s.acc));
                s.setV<15>(22, s.load(5, 2)); s.done();                                                 //   | LQ vf22, 2(vi5)
                s.issue();                                  // MAXx vf28, vf28, vf0x
                s.setV<15>(28, Skin::vmax(v[28], x.vf[0][0]));
                if (clipFlags) s.setI(6, vi[12] - 0x7F31);                                              //   | ISUBIU vi6, vi12, 0x7f31
                s.done();
                s.issue();                   // MADDw vf24, vf4, vf20w
                s.setV<15>(24, s.lite<kFmacMadd, true, 15>(v[4], s.bc<3>(20), s.acc));
                s.setI(12, s.loadVi(5, 1, 1u), 4u); s.done();                                           //   | ILW.w vi12, 1(vi5)
            };
            // Lighting, projection and ST of the vertex (28d0..2910 / 2978..29b8 / 2a20..2a60).
            const auto light = [&](bool inLoop)
            {
                s.issue(); if (inLoop) { s.fmand(1, 13); }  // MULAx.xyz ACC, vf9, vf28x
                s.setA<7>(s.lite<kFmacMul, false, 7>(v[9], s.bc<0>(28), zero)); s.done();
                s.issue(); if (inLoop) { s.fmand(1, 1); }
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[10], s.bc<1>(28), s.acc)); s.done();             // MADDAy.xyz ACC, vf10, vf28y
                s.issue();               // MADDAz.xyz ACC, vf11, vf28z
                s.setA<7>(s.lite<kFmacMadd, true, 7>(v[11], s.bc<2>(28), s.acc));
                s.setV<15>(25, v[24]); s.done();                                                        //   | MOVE vf25, vf24
                s.issue();         // MADDw.xyz vf21, vf12, vf0w
                s.setV<7>(21, s.lite<kFmacMadd, true, 7>(v[12], s.bc<3>(0), s.acc));
                if (inLoop) s.setI(9, vi[8] & vi[1]);                                                   //   | IAND vi9, vi8, vi1
                s.done();
                s.issue();                 // ITOF12.xy vf22, vf22
                s.setV<3>(22, itof12(v[22]));
                if (inLoop) s.store<15>(29, 5, -6);                                                     //   | SQ vf29, -6(vi5)
                s.done();
                s.issue();                      // ITOF0.xyz vf28, vf27
                s.setV<7>(28, itof0(v[27]));
                if (inLoop) s.setI(8, vi[7] & vi[1]);                                                   //   | IAND vi8, vi7, vi1
                s.done();
                s.issue();                                       // MULq.xyz vf25, vf25, Q
                s.setV<7>(25, s.lite<kFmacMul, false, 7>(v[25], _mm_set1_ps(s.currentQ()), zero));
                if (inLoop) s.setI(7, vi[1]);                                                           //   | IADD vi7, vi0, vi1
                s.done();
                s.issue();                     // MINIi vf23, vf21, I
                s.setV<15>(23, Skin::vmin(v[21], x.i));
                if (inLoop) s.setI(6, vi[6] - vi[9]);                                                   //   | ISUB vi6, vi6, vi9
                s.done();
                s.issue();                 // MULq.xyz vf29, vf22, Q
                s.setV<7>(29, s.lite<kFmacMul, false, 7>(v[22], _mm_set1_ps(s.currentQ()), zero));
                if (inLoop) s.store<15>(26, 5, -4);                                                     //   | SQ vf26, -4(vi5)
                s.done();
            };
            // The clip test and packing of the previous vertex (2958..2970 / 2a00..2a18 / 2aa8..2ac0).
            // The clip test of the previous vertex (2958..2968 / 2a00..2a10 / 2aa8..2ab8): the SUB results go to vf0
            // (discarded) in the loop and to vf31 after it.
            const auto clip = [&](bool next)
            {
                s.issue();                                                 // SUB.xyw vf0|vf31, vf13, vf25
                const __m128 d0 = s.queued<kFmacSub, false, 11>(v[13], v[25], zero);
                if (!next) s.setV<11>(31, d0);
                s.setI(5, vi[5] + 3); s.done();                                                         //   | IADDIU vi5, vi5, 3
                s.issue();                                        // SUB.xyw vf0|vf31, vf25, vf14
                const __m128 d1 = s.queued<kFmacSub, false, 11>(v[25], v[14], zero);
                if (!next) s.setV<11>(31, d1);
                if (next) s.setV<7>(27, s.load(5, 1));                                                  //   | LQ.xyz vf27, 1(vi5)
                s.done();
                s.issue();                                        // FTOI4 vf26, vf25
                s.setV<15>(26, ftoi(v[25], 16.0f));
                if (next) s.setV<15>(20, s.load(5, 0));                                                 //   | LQ vf20, 0(vi5)
                s.done();
            };
            // FTOI0 vf30, vf23 (| DIV Q, vf0w, vf24w)
            const auto pack = [&](bool divide)
            {
                s.issue(); 
                if (divide) { s.divWait(); }
                s.setV<15>(30, ftoi(v[23], 1.0f));
                if (divide) s.divide(lanef(v[24], 3));
                s.done();
            };

            normal(false);                                                                              // 2870..2880
            position(false);                                                                            // 2888..28a8
            s.issue(); s.setI(5, vi[5] + 3); s.done();                                      // 28b0 IADDIU vi5
            s.issue(); s.setV<7>(27, s.load(5, 1)); s.done();                               // 28b8 LQ.xyz vf27
            s.issue(); s.setV<15>(20, s.load(5, 0)); s.done();                              // 28c0 LQ vf20
            s.issue(); s.divWait(); s.divide(lanef(v[24], 3)); s.done();               // 28c8 DIV Q, vf0w, vf24w
            light(false);                                                                               // 28d0..2910
            if (!normal(false))                                                                         // 2918..2928 (IBEQ L29d8)
            {
                for (;;)                                                                                // L2930
                {
                    position(true);                                                                     // 2930..2950
                    clip(true);                                                                         // 2958..2968
                    pack(true);                                                                         // 2970
                    light(true);                                                                        // 2978..29b8
                    if (normal(true))                                                                   // 29c0..29d0 (IBNE L2930)
                        break;
                }
            }
            // ---- L29d8: the last vertex, then the previous one's packing
            position(true);                                                                             // 29d8..29f8
            clip(false);                                                                                // 2a00..2a10
            pack(true);                                                                                 // 2a18
            light(true);                                                                                // 2a20..2a60
            s.issue(); s.store<15>(30, 5, -5); s.done();                   // 2a68 SQ vf30, -5(vi5)
            s.nop();                                                                                    // 2a70
            s.issue(); s.storeViW(6, 5, -4); s.done();                          // 2a78 ISW.w vi6
            s.nop(); s.nop(); s.nop();                                                                  // 2a80..2a90
            s.issue(); s.setI(6, vi[12] - 0x7F31); s.done();                               // 2a98 ISUBIU vi6
            s.nop();                                                                                    // 2aa0
            clip(false);                                                                                // 2aa8..2ab8
            pack(false);                                                                                // 2ac0 FTOI0 vf30
            s.issue(); s.fmand(1, 13); s.done();                                           // 2ac8 FMAND vi1, vi13
            s.issue(); s.fmand(1, 1); s.done();                                             // 2ad0 FMAND vi1, vi1
            s.issue(); s.setV<15>(25, v[24]); s.done();                                // 2ad8 MOVE vf25, vf24
            s.issue(); s.setI(9, vi[8] & vi[1]); s.done();                      // 2ae0 IAND vi9
            s.issue(); s.store<15>(29, 5, -6); s.done();                   // 2ae8 SQ vf29, -6(vi5)
            s.issue(); s.setI(8, vi[7] & vi[1]); s.done();                      // 2af0 IAND vi8
            s.issue(); s.setI(7, vi[1]); s.done();                                          // 2af8 IADD vi7
            s.issue(); s.setI(6, vi[6] - vi[9]); s.done();                      // 2b00 ISUB vi6
            s.issue(); s.store<15>(26, 5, -4); s.done();                   // 2b08 SQ vf26, -4(vi5)
            s.issue(); s.store<15>(30, 5, -5); s.done();                   // 2b10 SQ vf30, -5(vi5)
            s.issue(); s.storeViW(6, 5, -4); s.done();                          // 2b18 ISW.w vi6
            s.issue(); s.xgkick(3); s.done();                                               // 2b20 XGKICK vi3
            s.nop(); s.nop(); s.nop();                                                                  // 2b28, 2b30 [E], 2b38
            s.finish(0x2b40u);
            return true;
        }

        void runNative(Exec &x, uint32_t entryPc)
        {
            if (g_vu1NativeEnabled)
            {
                bool handled = false;
                bool covered = true;
                switch (entryPc)
                {
                case 0x0170u:
                case 0x0130u: handled = batch07f0(x, entryPc); break;
                case 0x2198u: handled = skin2198(x); break;
                case 0x26f0u: handled = skin27f0(x, true); break;
                case 0x27d0u: handled = skin27f0(x, false); break;
                default: covered = false; break;
                }
                if (handled)
                    return;
                if (covered)
                    g_vu1NativeDeclined.fetch_add(1u, std::memory_order_relaxed);
            }
            s_translatedRun(x, entryPc);
        }
    }

    // Called by registerProgram: the program to register in place of `program` (itself when nothing native covers it).
    const Program *nativeOverride(const Program *program)
    {
        if (!program || std::strcmp(program->name, "vu1prog_01a987d85c2055b4") != 0)
            return program;
        s_translatedRun = program->run;
        s_wrapped = *program;
        s_wrapped.run = runNative;
        return &s_wrapped;
    }
}

// LOCAL DEBUG: PS2X_VU0_SELFTEST=1 runs every libvu0 function twice with the same random inputs, once as the
// hand-written stub (ps2_stubs::sceVu0*) and once as the recompiled original code, and prints where they differ.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_stubs.h"
#include <ps2_recompiled_functions.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

void ps2xDothackVu0SelfTest(uint8_t *rdram, PS2Runtime *runtime)
{
    using Fn = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    struct Entry { const char *name; Fn stub; Fn real; };
    static const Entry entries[] = {
        {"sceVu0AddVector", &ps2_stubs::sceVu0AddVector, &sceVu0AddVector_0x110888},
        {"sceVu0ApplyMatrix", &ps2_stubs::sceVu0ApplyMatrix, &sceVu0ApplyMatrix_0x110668},
        {"sceVu0CameraMatrix", &ps2_stubs::sceVu0CameraMatrix, &sceVu0CameraMatrix_0x110ca0},
        {"sceVu0ClampVector", &ps2_stubs::sceVu0ClampVector, &sceVu0ClampVector_0x110c78},
        {"sceVu0ClipAll", &ps2_stubs::sceVu0ClipAll, &sceVu0ClipAll_0x1112c0},
        {"sceVu0ClipScreen3", &ps2_stubs::sceVu0ClipScreen3, &sceVu0ClipScreen3_0x111260},
        {"sceVu0ClipScreen", &ps2_stubs::sceVu0ClipScreen, &sceVu0ClipScreen_0x111218},
        {"sceVu0CopyMatrix", &ps2_stubs::sceVu0CopyMatrix, &sceVu0CopyMatrix_0x110928},
        {"sceVu0CopyVectorXYZ", &ps2_stubs::sceVu0CopyVectorXYZ, &sceVu0CopyVectorXYZ_0x1111b0},
        {"sceVu0CopyVector", &ps2_stubs::sceVu0CopyVector, &sceVu0CopyVector_0x110918},
        {"sceVu0DivVectorXYZ", &ps2_stubs::sceVu0DivVectorXYZ, &sceVu0DivVectorXYZ_0x110840},
        {"sceVu0DivVector", &ps2_stubs::sceVu0DivVector, &sceVu0DivVector_0x110820},
        {"sceVu0DropShadowMatrix", &ps2_stubs::sceVu0DropShadowMatrix, &sceVu0DropShadowMatrix_0x110f80},
        {"sceVu0FTOI0Vector", &ps2_stubs::sceVu0FTOI0Vector, &sceVu0FTOI0Vector_0x110960},
        {"sceVu0FTOI4Vector", &ps2_stubs::sceVu0FTOI4Vector, &sceVu0FTOI4Vector_0x110950},
        {"sceVu0ITOF0Vector", &ps2_stubs::sceVu0ITOF0Vector, &sceVu0ITOF0Vector_0x110980},
        {"sceVu0ITOF4Vector", &ps2_stubs::sceVu0ITOF4Vector, &sceVu0ITOF4Vector_0x110970},
        {"sceVu0InnerProduct", &ps2_stubs::sceVu0InnerProduct, &sceVu0InnerProduct_0x110700},
        {"sceVu0InterVectorXYZ", &ps2_stubs::sceVu0InterVectorXYZ, &sceVu0InterVectorXYZ_0x1111d0},
        {"sceVu0InterVector", &ps2_stubs::sceVu0InterVector, &sceVu0InterVector_0x110860},
        {"sceVu0InversMatrix", &ps2_stubs::sceVu0InversMatrix, &sceVu0InversMatrix_0x1107b0},
        {"sceVu0LightColorMatrix", &ps2_stubs::sceVu0LightColorMatrix, &sceVu0LightColorMatrix_0x110e10},
        {"sceVu0MulMatrix", &ps2_stubs::sceVu0MulMatrix, &sceVu0MulMatrix_0x110698},
        {"sceVu0MulVector", &ps2_stubs::sceVu0MulVector, &sceVu0MulVector_0x1108b8},
        {"sceVu0NormalLightMatrix", &ps2_stubs::sceVu0NormalLightMatrix, &sceVu0NormalLightMatrix_0x110d50},
        {"sceVu0Normalize", &ps2_stubs::sceVu0Normalize, &sceVu0Normalize_0x110728},
        {"sceVu0OuterProduct", &ps2_stubs::sceVu0OuterProduct, &sceVu0OuterProduct_0x1106e0},
        {"sceVu0RotMatrixX", &ps2_stubs::sceVu0RotMatrixX, &sceVu0RotMatrixX_0x110ad8},
        {"sceVu0RotMatrixY", &ps2_stubs::sceVu0RotMatrixY, &sceVu0RotMatrixY_0x110b80},
        {"sceVu0RotMatrixZ", &ps2_stubs::sceVu0RotMatrixZ, &sceVu0RotMatrixZ_0x110a30},
        {"sceVu0RotMatrix", &ps2_stubs::sceVu0RotMatrix, &sceVu0RotMatrix_0x110c28},
        {"sceVu0RotTransPersN", &ps2_stubs::sceVu0RotTransPersN, &sceVu0RotTransPersN_0x111110},
        {"sceVu0RotTransPers", &ps2_stubs::sceVu0RotTransPers, &sceVu0RotTransPers_0x111168},
        {"sceVu0ScaleVectorXYZ", &ps2_stubs::sceVu0ScaleVectorXYZ, &sceVu0ScaleVectorXYZ_0x111200},
        {"sceVu0ScaleVector", &ps2_stubs::sceVu0ScaleVector, &sceVu0ScaleVector_0x1108d0},
        {"sceVu0SubVector", &ps2_stubs::sceVu0SubVector, &sceVu0SubVector_0x1108a0},
        {"sceVu0TransMatrix", &ps2_stubs::sceVu0TransMatrix, &sceVu0TransMatrix_0x1108e8},
        {"sceVu0TransposeMatrix", &ps2_stubs::sceVu0TransposeMatrix, &sceVu0TransposeMatrix_0x110768},
        {"sceVu0UnitMatrix", &ps2_stubs::sceVu0UnitMatrix, &sceVu0UnitMatrix_0x110990},
        {"sceVu0ViewScreenMatrix", &ps2_stubs::sceVu0ViewScreenMatrix, &sceVu0ViewScreenMatrix_0x110e78},
    };
    constexpr uint32_t base = 0x01E00000u, span = 0x800u;
    std::mt19937 rng(1234);
    std::uniform_real_distribution<float> dist(-2.0f, 2.0f);
    for (const Entry &e : entries)
    {
        int bad = 0;
        for (int trial = 0; trial < 20 && bad < 3; ++trial)
        {
            std::vector<uint8_t> init(span);
            for (uint32_t i = 0; i < span; i += 4)
            {
                float f = dist(rng);
                std::memcpy(&init[i], &f, 4);
            }
            const float f12 = dist(rng), f13 = dist(rng), f14 = dist(rng), f15 = dist(rng);
            auto run = [&](Fn fn, std::vector<uint8_t> &out, uint32_t &v0, float &f0) {
                std::memcpy(rdram + base, init.data(), span);
                R5900Context ctxStore; R5900Context *ctxp = &ctxStore; R5900Context &ctx = ctxStore;
                SET_GPR_U32(ctxp, 4, base);
                SET_GPR_U32(ctxp, 5, base + 0x100u);
                SET_GPR_U32(ctxp, 6, base + 0x200u);
                const bool countArg = std::strstr(e.name, "RotTransPers") != nullptr;
                SET_GPR_U32(ctxp, 7, countArg ? 3u : base + 0x300u);
                SET_GPR_U32(ctxp, 8, base + 0x400u);
                SET_GPR_U32(ctxp, 9, base + 0x500u);
                SET_GPR_U32(ctxp, 29, base + span - 0x10u + 0x100000u); // stack well away
                SET_GPR_U32(ctxp, 31, 0u);
                ctx.f[12] = f12; ctx.f[13] = f13; ctx.f[14] = f14; ctx.f[15] = f15;
                fn(rdram, &ctx, runtime);
                out.assign(rdram + base, rdram + base + span);
                v0 = GPR_U32(ctxp, 2);
                f0 = ctx.f[0];
            };
            std::vector<uint8_t> a, b;
            uint32_t va = 0, vb = 0;
            float fa = 0, fb = 0;
            run(e.stub, a, va, fa);
            run(e.real, b, vb, fb);
            for (uint32_t i = 0; i < span; i += 4)
            {
                float x, y;
                std::memcpy(&x, &a[i], 4);
                std::memcpy(&y, &b[i], 4);
                uint32_t xi, yi;
                std::memcpy(&xi, &a[i], 4);
                std::memcpy(&yi, &b[i], 4);
                const bool same = xi == yi || (std::isfinite(x) && std::isfinite(y) && std::fabs(x - y) <= 1e-4f * std::max(1.0f, std::fabs(y)));
                if (!same)
                {
                    std::fprintf(stderr, "[vu0test] %s trial %d: +0x%03x stub=%g (%08x) real=%g (%08x)\n", e.name, trial, i, x, xi, y, yi);
                    if (++bad >= 3)
                        break;
                }
            }
            if (va != vb || (fa != fb && !(std::isnan(fa) && std::isnan(fb))))
            {
                std::fprintf(stderr, "[vu0test] %s trial %d: v0 stub=%08x real=%08x f0 stub=%g real=%g\n", e.name, trial, va, vb, fa, fb);
                ++bad;
            }
        }
        std::fprintf(stderr, "[vu0test] %-24s %s\n", e.name, bad ? "DIFFERS" : "same");
    }
}

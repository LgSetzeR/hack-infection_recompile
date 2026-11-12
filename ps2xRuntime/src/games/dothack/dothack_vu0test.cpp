// LOCAL DEBUG: PS2X_VU0_SELFTEST=1 runs every libvu0 function twice with the same random inputs, once as the
// hand-written stub (ps2_stubs::sceVu0*) and once as the recompiled original code, and prints where they differ.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_stubs.h"
#include <ps2_recompiled_functions.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <random>
#include <vector>
#include <array>
#include <utility>
#include <string>
#include <atomic>
#include <algorithm>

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
    {
        // libm (double precision, passed as 64-bit values in a0/a1 and returned in v0)
        auto d2u = [](double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; };
        auto u2d = [](uint64_t u) { double d; std::memcpy(&d, &u, 8); return d; };
        struct T { const char *n; Fn f; double a, b, expect; };
        const T tests[] = {{"atan2", &atan2_0x127d88, 1.0, 1.0, std::atan2(1.0, 1.0)}, {"fabs", &fabs_0x127008, -2.5, 0, 2.5},
                           {"sin", &sin_0x1274c8, 0.5, 0, std::sin(0.5)}, {"cos", &cos_0x126ee0, 0.5, 0, std::cos(0.5)},
                           {"sqrt", &sqrt_0x127db8, 2.0, 0, std::sqrt(2.0)}, {"atan", &atan_0x1269d0, 0.7, 0, std::atan(0.7)},
                           {"floor", &floor_0x127040, -1.5, 0, -2.0},
                           {"dpadd", &dpadd_0x12a1b0, 1.25, 2.5, 3.75}, {"dpsub", &dpsub_0x12a208, 1.25, 2.5, -1.25},
                           {"dpmul", &dpmul_0x12a270, 1.1, 3.3, 1.1 * 3.3}, {"dpdiv", &dpdiv_0x12a520, 1.0, 3.0, 1.0 / 3.0},
                           {"dpmul2", &dpmul_0x12a270, 0.123456789, 0.987654321, 0.123456789 * 0.987654321},
                           {"atan_small", &atan_0x1269d0, 0.3, 0, std::atan(0.3)}, {"atan_big", &atan_0x1269d0, 3.0, 0, std::atan(3.0)},
                           {"atan2b", &atan2_0x127d88, 1.0, 2.0, std::atan2(1.0, 2.0)}};
        for (const T &t : tests)
        {
            R5900Context cStore; R5900Context *cp = &cStore;
            SET_GPR_U64(cp, 4, d2u(t.a));
            SET_GPR_U64(cp, 5, d2u(t.b));
            SET_GPR_U32(cp, 29, 0x01F00000u);
            SET_GPR_U32(cp, 31, 0u);
            t.f(rdram, cp, runtime);
            std::fprintf(stderr, "[vu0test] libm %s -> %.9f (expect %.9f)\n", t.n, u2d(GPR_U64(cp, 2)), t.expect);
        }
    }
    std::mt19937 rng(1234);
    const float range = std::getenv("PS2X_VU0_SELFTEST_RANGE") ? std::atof(std::getenv("PS2X_VU0_SELFTEST_RANGE")) : 2.0f; std::uniform_real_distribution<float> dist(-range, range);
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
                static const int alias = std::getenv("PS2X_VU0_SELFTEST_ALIAS") ? std::atoi(std::getenv("PS2X_VU0_SELFTEST_ALIAS")) : 0;
                SET_GPR_U32(ctxp, 5, alias == 1 ? base : base + 0x100u);
                SET_GPR_U32(ctxp, 6, alias == 2 ? base : base + 0x200u);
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


// PS2X_VU0_LIVECMP=1: during play, Normalize / InnerProduct / OuterProduct / NormalLightMatrix / CameraMatrix also run
// the stub on the same input and log differences with the caller's return address (first 60).
namespace
{
    using Fn = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    struct Live { uint32_t addr; const char *name; Fn stub; Fn real; uint32_t outBytes; };
    Live g_live[] = {
        {0x110728u, "Normalize", &ps2_stubs::sceVu0Normalize, &sceVu0Normalize_0x110728, 16u},
        {0x110700u, "InnerProduct", &ps2_stubs::sceVu0InnerProduct, &sceVu0InnerProduct_0x110700, 0u},
        {0x1106e0u, "OuterProduct", &ps2_stubs::sceVu0OuterProduct, &sceVu0OuterProduct_0x1106e0, 16u},
        {0x110d50u, "NormalLightMatrix", &ps2_stubs::sceVu0NormalLightMatrix, &sceVu0NormalLightMatrix_0x110d50, 64u},
        {0x110ca0u, "CameraMatrix", &ps2_stubs::sceVu0CameraMatrix, &sceVu0CameraMatrix_0x110ca0, 64u},
        {0x1108d0u, "ScaleVector", &ps2_stubs::sceVu0ScaleVector, &sceVu0ScaleVector_0x1108d0, 16u},
        {0x111200u, "ScaleVectorXYZ", &ps2_stubs::sceVu0ScaleVectorXYZ, &sceVu0ScaleVectorXYZ_0x111200, 16u},
        {0x110e10u, "LightColorMatrix", &ps2_stubs::sceVu0LightColorMatrix, &sceVu0LightColorMatrix_0x110e10, 64u},
    };
    std::atomic<int> g_liveReports{0};
    template <int I>
    void liveCmp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        Live &l = g_live[I];
        const uint32_t dst = GPR_U32(ctx, 4) & 0x01FFFFFFu;
        const uint32_t ra = GPR_U32(ctx, 31);
        uint8_t before[64], stubOut[64];
        float in1[4], in2[4];
        std::memcpy(in1, rdram + (GPR_U32(ctx, 5) & 0x01FFFFFFu), 16);
        std::memcpy(in2, rdram + (GPR_U32(ctx, 6) & 0x01FFFFFFu), 16);
        if (l.outBytes)
            std::memcpy(before, rdram + dst, l.outBytes);
        R5900Context copy = *ctx;
        const uint32_t stubA2 = GPR_U32(ctx, 6);
        const float stubF12 = ctx->f[12];
        l.stub(rdram, &copy, runtime);
        const float stubF0 = copy.f[0];
        if (l.outBytes)
        {
            std::memcpy(stubOut, rdram + dst, l.outBytes);
            std::memcpy(rdram + dst, before, l.outBytes);
        }
        if (l.outBytes == 0u)
            std::memcpy(in1, rdram + (GPR_U32(ctx, 4) & 0x01FFFFFFu), 16), std::memcpy(in2, rdram + (GPR_U32(ctx, 5) & 0x01FFFFFFu), 16);
        l.real(rdram, ctx, runtime);
        bool differ = false;
        if (l.outBytes)
        {
            for (uint32_t i = 0; i < l.outBytes; i += 4)
            {
                float a, b;
                std::memcpy(&a, stubOut + i, 4);
                std::memcpy(&b, rdram + dst + i, 4);
                if (!(a == b || std::fabs(a - b) <= 1e-4f * std::max(1.0f, std::fabs(b))))
                    differ = true;
            }
        }
        else if (!(stubF0 == ctx->f[0] || std::fabs(stubF0 - ctx->f[0]) <= 1e-4f * std::max(1.0f, std::fabs(ctx->f[0]))))
            differ = true;
        if (differ && g_liveReports.fetch_add(1) < 400)
        {
            float o[4] = {};
            if (l.outBytes)
                std::memcpy(o, rdram + dst, 16);
            float so[4] = {};
            if (l.outBytes)
                std::memcpy(so, stubOut, 16);
            std::fprintf(stderr, "[vu0live] %s ra=%x a2=%x f12=%g in=(%g %g %g %g) in2=(%g %g %g %g) real=(%g %g %g %g) stub=(%g %g %g %g) f0 real=%g stub=%g\n",
                         l.name, ra, stubA2, stubF12, in1[0], in1[1], in1[2], in1[3], in2[0], in2[1], in2[2], in2[3], o[0], o[1], o[2], o[3],
                         so[0], so[1], so[2], so[3], ctx->f[0], stubF0);
        }
    }
}

void ps2xDothackVu0LiveCompare(PS2Runtime &runtime)
{
    runtime.replaceFunction(g_live[0].addr, &liveCmp<0>);
    runtime.replaceFunction(g_live[1].addr, &liveCmp<1>);
    runtime.replaceFunction(g_live[2].addr, &liveCmp<2>);
    runtime.replaceFunction(g_live[3].addr, &liveCmp<3>);
    runtime.replaceFunction(g_live[4].addr, &liveCmp<4>);
    runtime.replaceFunction(g_live[5].addr, &liveCmp<5>);
    runtime.replaceFunction(g_live[6].addr, &liveCmp<6>);
    runtime.replaceFunction(g_live[7].addr, &liveCmp<7>);
}


namespace
{
    struct Vu0StubEntry { const char *name; uint32_t addr; void (*stub)(uint8_t *, R5900Context *, PS2Runtime *); };
    void (*g_vu0StubFns[64])(uint8_t *, R5900Context *, PS2Runtime *) = {};
    // The generated stub wrappers return to the caller by setting pc = $ra before calling the stub; do the same.
    template <int I>
    void vu0StubWrapper(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = GPR_U32(ctx, 31);
        g_vu0StubFns[I](rdram, ctx, runtime);
    }
    template <int... Is>
    constexpr auto makeWrappers(std::integer_sequence<int, Is...>)
    {
        return std::array<void (*)(uint8_t *, R5900Context *, PS2Runtime *), sizeof...(Is)>{&vu0StubWrapper<Is>...};
    }
    const auto g_vu0StubWrappers = makeWrappers(std::make_integer_sequence<int, 64>{});
}

// PS2X_VU0_STUB=<names|all>: put the hand-written stubs back for the listed libvu0 functions (comma separated, without the
// sceVu0 prefix, e.g. "Normalize,RotMatrixX"; "rot" = every rotation function, "all" = all of them), to find which one
// changes the game's behaviour.
void ps2xDothackVu0StubSelect(PS2Runtime &runtime)
{
    const char *spec = std::getenv("PS2X_VU0_STUB");
    if (!spec || !*spec)
        return;
    static const Vu0StubEntry entries[] = {
        {"AddVector", 0x110888, &ps2_stubs::sceVu0AddVector},
        {"ApplyMatrix", 0x110668, &ps2_stubs::sceVu0ApplyMatrix},
        {"CameraMatrix", 0x110ca0, &ps2_stubs::sceVu0CameraMatrix},
        {"ClampVector", 0x110c78, &ps2_stubs::sceVu0ClampVector},
        {"ClipAll", 0x1112c0, &ps2_stubs::sceVu0ClipAll},
        {"ClipScreen3", 0x111260, &ps2_stubs::sceVu0ClipScreen3},
        {"ClipScreen", 0x111218, &ps2_stubs::sceVu0ClipScreen},
        {"CopyMatrix", 0x110928, &ps2_stubs::sceVu0CopyMatrix},
        {"CopyVectorXYZ", 0x1111b0, &ps2_stubs::sceVu0CopyVectorXYZ},
        {"CopyVector", 0x110918, &ps2_stubs::sceVu0CopyVector},
        {"DivVectorXYZ", 0x110840, &ps2_stubs::sceVu0DivVectorXYZ},
        {"DivVector", 0x110820, &ps2_stubs::sceVu0DivVector},
        {"DropShadowMatrix", 0x110f80, &ps2_stubs::sceVu0DropShadowMatrix},
        {"FTOI0Vector", 0x110960, &ps2_stubs::sceVu0FTOI0Vector},
        {"FTOI4Vector", 0x110950, &ps2_stubs::sceVu0FTOI4Vector},
        {"ITOF0Vector", 0x110980, &ps2_stubs::sceVu0ITOF0Vector},
        {"ITOF4Vector", 0x110970, &ps2_stubs::sceVu0ITOF4Vector},
        {"InnerProduct", 0x110700, &ps2_stubs::sceVu0InnerProduct},
        {"InterVectorXYZ", 0x1111d0, &ps2_stubs::sceVu0InterVectorXYZ},
        {"InterVector", 0x110860, &ps2_stubs::sceVu0InterVector},
        {"InversMatrix", 0x1107b0, &ps2_stubs::sceVu0InversMatrix},
        {"LightColorMatrix", 0x110e10, &ps2_stubs::sceVu0LightColorMatrix},
        {"MulMatrix", 0x110698, &ps2_stubs::sceVu0MulMatrix},
        {"MulVector", 0x1108b8, &ps2_stubs::sceVu0MulVector},
        {"NormalLightMatrix", 0x110d50, &ps2_stubs::sceVu0NormalLightMatrix},
        {"Normalize", 0x110728, &ps2_stubs::sceVu0Normalize},
        {"OuterProduct", 0x1106e0, &ps2_stubs::sceVu0OuterProduct},
        {"RotMatrixX", 0x110ad8, &ps2_stubs::sceVu0RotMatrixX},
        {"RotMatrixY", 0x110b80, &ps2_stubs::sceVu0RotMatrixY},
        {"RotMatrixZ", 0x110a30, &ps2_stubs::sceVu0RotMatrixZ},
        {"RotMatrix", 0x110c28, &ps2_stubs::sceVu0RotMatrix},
        {"RotTransPersN", 0x111110, &ps2_stubs::sceVu0RotTransPersN},
        {"RotTransPers", 0x111168, &ps2_stubs::sceVu0RotTransPers},
        {"ScaleVectorXYZ", 0x111200, &ps2_stubs::sceVu0ScaleVectorXYZ},
        {"ScaleVector", 0x1108d0, &ps2_stubs::sceVu0ScaleVector},
        {"SubVector", 0x1108a0, &ps2_stubs::sceVu0SubVector},
        {"TransMatrix", 0x1108e8, &ps2_stubs::sceVu0TransMatrix},
        {"TransposeMatrix", 0x110768, &ps2_stubs::sceVu0TransposeMatrix},
        {"UnitMatrix", 0x110990, &ps2_stubs::sceVu0UnitMatrix},
        {"ViewScreenMatrix", 0x110e78, &ps2_stubs::sceVu0ViewScreenMatrix},
    };
    const std::string list = std::string(",") + spec + ",";
    int count = 0;
    for (const Vu0StubEntry &e : entries)
    {
        const std::string key = std::string(",") + e.name + ",";
        const bool rot = std::strncmp(e.name, "RotMatrix", 9) == 0;
        if (list.find(",all,") != std::string::npos || list.find(key) != std::string::npos || (rot && list.find(",rot,") != std::string::npos))
        {
            g_vu0StubFns[&e - entries] = e.stub;
            runtime.replaceFunction(e.addr, g_vu0StubWrappers[&e - entries]);
            ++count;
        }
    }
    std::fprintf(stderr, "[vu0] %d libvu0 functions back on the hand-written stubs (%s)\n", count, spec);
}

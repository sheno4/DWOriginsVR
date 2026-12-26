#pragma once

#include "xr_blit.hpp"
#include "xr_session.hpp"

#include <d3d12.h>
#include <openxr/openxr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace dwvr {

struct KatanaNativeViewPair;

namespace asym_probe {

inline constexpr std::uint32_t kProbeRows = 32;
inline constexpr std::uint32_t kProbeCols = 128;
inline constexpr std::uint32_t kStableFramesBeforeProbe = 120;
inline constexpr std::uint32_t kWarmupFramesPerMode = 6;
inline constexpr std::uint32_t kMaxProbedScenes = 6;
inline constexpr std::uint64_t kBurstTimeoutMs = 2000;

enum class CaptureRole : std::uint8_t {
    None = 0,
    SymCapture = 1,
    AsymCapture = 2,
};

enum class BurstPhase : std::uint8_t {
    Idle = 0,
    SymWarmup = 1,
    SymCapture = 2,
    AsymWarmup = 3,
    AsymCapture = 4,
    WaitingGpu = 5,
};

enum class AsymHookId : std::uint8_t {
    SsaoRay1 = 0,
    SsaoRay2 = 1,
    SsaoRadiusScale = 2,
    Ssao2RayParam = 3,
    ClusterFrustum1 = 4,
    ClusterFrustum2 = 5,
    ClusterLightV2 = 6,
    OldEffectProj1 = 7,
    OldEffectProj2 = 8,
    CsmProjRestore = 9,
    CsmTanWiden = 10,
    CsmWiden = 11,
    FrustumCornerTwins = 12,
    HdrOutputInvView = 13,
    AtmosRampInvView = 14,
    VolFogInvView = 15,
    HeightFogInvView = 16,
    VolScatterInvView = 17,
    PostInvView = 18,
    ApplySubInvView = 19,
    StaticNatureFlag4 = 20,
    StaticNature264Proj = 21,
    HorizonClipA = 22,
    OceanSimMesh = 23,
    OceanSimSecondary = 24,
    BinocularCullFrustum = 25,
    MotionBlurHistory = 26,
    RadialBlurCenter = 27,
    OldEffectFrustum = 28,
    LimbDarkenning = 29,
    LensFlare2 = 30,
    Count = 31,
};

inline constexpr const char* AsymHookName(AsymHookId id) noexcept {
    switch (id) {
    case AsymHookId::SsaoRay1: return "SsaoRay1(1cf5ad8)";
    case AsymHookId::SsaoRay2: return "SsaoRay2(1cf6f96)";
    case AsymHookId::SsaoRadiusScale: return "SsaoRadiusScale(236ece7)";
    case AsymHookId::Ssao2RayParam: return "Ssao2RayParam(236f85d)";
    case AsymHookId::ClusterFrustum1: return "ClusterFrustum1(2372df4)";
    case AsymHookId::ClusterFrustum2: return "ClusterFrustum2(2373286)";
    case AsymHookId::ClusterLightV2: return "ClusterLightV2(2382a26/ee7)";
    case AsymHookId::OldEffectProj1: return "OldEffectProj1(246a744)";
    case AsymHookId::OldEffectProj2: return "OldEffectProj2(246a877)";
    case AsymHookId::CsmProjRestore: return "CsmProjRestore(7 sites)";
    case AsymHookId::CsmTanWiden: return "CsmTanWiden(6 sites)";
    case AsymHookId::CsmWiden: return "CsmWiden(23a9612)";
    case AsymHookId::FrustumCornerTwins: return "FrustumTwins(7 sites)";
    case AsymHookId::HdrOutputInvView: return "HdrOutputInvView(1cb2876)";
    case AsymHookId::AtmosRampInvView: return "AtmosRampInvView(1e8c9f7)";
    case AsymHookId::VolFogInvView: return "VolFogInvView(2661b5e/2143)";
    case AsymHookId::HeightFogInvView: return "HeightFogInvView(236b2a0/c3aa)";
    case AsymHookId::VolScatterInvView: return "VolScatterInvView(238327d)";
    case AsymHookId::PostInvView: return "PostInvView(5 sites)";
    case AsymHookId::ApplySubInvView: return "ApplySubInvView(1de3d63)";
    case AsymHookId::StaticNatureFlag4: return "StaticNatureFlag4(1ed85fc)";
    case AsymHookId::StaticNature264Proj: return "StaticNature264(264db68)";
    case AsymHookId::HorizonClipA: return "HorizonClipA(267cb5d)";
    case AsymHookId::OceanSimMesh: return "OceanSimMesh(2668b13)";
    case AsymHookId::OceanSimSecondary: return "OceanSimSecondary(266b4b2)";
    case AsymHookId::BinocularCullFrustum: return "BinocularCullFrustum(view0+3980)";
    case AsymHookId::MotionBlurHistory: return "MotionBlurHistory(289bdaa)";
    case AsymHookId::RadialBlurCenter: return "RadialBlurCenter(4 sites)";
    case AsymHookId::OldEffectFrustum: return "OldEffectFrustum(24166f1)";
    case AsymHookId::LimbDarkenning: return "LimbDarkenning(28a675a/b4e)";
    case AsymHookId::LensFlare2: return "LensFlare2(28948c1/3d53)";
    default: return "Unknown";
    }
}

inline constexpr const char* KatanaGraphClassName(std::uint32_t classId) noexcept {
    switch (classId) {
    case 0xfc64dcb6u: return "View";
    case 0xe2c0442au: return "BeginScene";
    case 0x1f7c5cf8u: return "EndScene";
    case 0x5c8b904bu: return "BeginCheckSkip";
    case 0x86a8b2fdu: return "EndCheckSkip";
    case 0xc3a7fc79u: return "OldEffect";
    case 0xcd713e46u: return "ClearScene";
    case 0xf103db00u: return "ClusteredDeferredShading2Pass";
    case 0xa82d6d40u: return "GBufferEdit";
    case 0x44b44454u: return "ClusterDecalCulling";
    case 0x1c8f048au: return "StaticTerrain";
    case 0xebfe38e8u: return "SignedDistanceField";
    case 0x93ffbe0fu: return "DeferredIndirectPass";
    case 0x97299f9cu: return "CopyColorRenderTarget";
    case 0xeba1dcf4u: return "RainDrop";
    case 0xe1fe052eu: return "MergeRLR2Pass";
    case 0x197e61c6u: return "StaticNature";
    case 0x1872e683u: return "UltraMarine";
    case 0xcde9d67du: return "MeshletResolveLODPass";
    case 0x88416cdbu: return "ReflectionProbePass";
    case 0x28916ad0u: return "HdrOutput";
    case 0x1709f9d7u: return "NatureSky";
    case 0x3e493dabu: return "MeshletGenerateHiZMap";
    case 0x7a7524f4u: return "RaytracingReflection";
    case 0xb965282du: return "RaytracingReflectionDenoiser";
    case 0x5d1e1136u: return "MergeRaytracingReflection";
    case 0xcdec80d8u: return "SnowScattering";
    case 0x9f649b3fu: return "EdgePass";
    case 0x48570415u: return "StaticScreenLayout";
    case 0x5f0a8446u: return "ViewSetting";
    case 0xcad70bc8u: return "SkyAmbient";
    case 0x7aeb0b64u: return "Player";
    case 0x9ba40b40u: return "GrassVertexDisplacement";
    case 0x1fccfa95u: return "Tree2Wind";
    case 0x3963fb49u: return "ComputeSkinning";
    case 0x9a0b24ceu: return "SimulationMeshUpdate";
    case 0xe76d8639u: return "SnowDeform";
    case 0x46a0bfbcu: return "TerrainCopyToTextureAtlas";
    case 0xfa05a5eau: return "LightPass";
    case 0x8764d2c9u: return "ClusterLasmapCulling";
    case 0x4bc3e66fu: return "PrepareAccumulatedSnow";
    case 0xc8a6c3c1u: return "Ripple";
    case 0x406cb6ffu: return "SSAO";
    case 0x8c60743du: return "ClusterLightCulling";
    case 0x3c0512c3u: return "VolumetricFogScatter";
    case 0xa033e931u: return "SSSS";
    case 0xfd1176c6u: return "PrepareStaticNatureReflaction";
    case 0x88959d48u: return "CombineHDR";
    case 0xac078655u: return "RealtimeLocalReflectionPass";
    case 0xc41f73b1u: return "PrepareThinSurfaceBSDF";
    case 0xb2d30063u: return "Apply";
    case 0x952cc20du: return "Fade";
    default: return "UnknownClass";
    }
}

inline constexpr bool IsStructuralOrComputeOnlyProbeSkipClass(std::uint32_t classId) noexcept {
    switch (classId) {
    case 0x5c8b904bu:  // BeginCheckSkip
    case 0x86a8b2fdu:  // EndCheckSkip
    case 0xe2c0442au:  // BeginScene
    case 0x1f7c5cf8u:  // EndScene
    case 0x9ba40b40u:  // GrassVertexDisplacement
    case 0x1fccfa95u:  // Tree2Wind
    case 0x3963fb49u:  // ComputeSkinning
    case 0x9a0b24ceu:  // SimulationMeshUpdate
    case 0xcde9d67du:  // MeshletResolveLODPass
    case 0x3e493dabu:  // MeshletGenerateHiZMap
        return true;
    default:
        return false;
    }
}

struct ProbeFormatInfo {
    DXGI_FORMAT copyFormat{DXGI_FORMAT_UNKNOWN};
    std::uint32_t bytesPerPixel{};
    bool isHdrFloat{};
    const char* shortName{"UNK"};
};

inline constexpr ProbeFormatInfo DescribeProbeFormat(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return {DXGI_FORMAT_B8G8R8A8_UNORM, 4, false, "BGRA8"};
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4, false, "BGRA8s"};
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return {DXGI_FORMAT_B8G8R8A8_UNORM, 4, false, "BGRA8t"};
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return {DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, "RGBA8"};
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, false, "RGBA8s"};
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return {DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, "RGBA8t"};
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return {DXGI_FORMAT_R10G10B10A2_UNORM, 4, false, "RGB10A2"};
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return {DXGI_FORMAT_R10G10B10A2_UNORM, 4, false, "RGB10A2t"};
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return {DXGI_FORMAT_R11G11B10_FLOAT, 4, true, "R11G11B10F"};
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, true, "RGBA16F"};
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, true, "RGBA16Ft"};
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return {DXGI_FORMAT_R16G16B16A16_UNORM, 8, false, "RGBA16"};
    case DXGI_FORMAT_R16G16_FLOAT:
        return {DXGI_FORMAT_R16G16_FLOAT, 4, true, "RG16F"};
    case DXGI_FORMAT_R16G16_TYPELESS:
        return {DXGI_FORMAT_R16G16_FLOAT, 4, true, "RG16Ft"};
    case DXGI_FORMAT_R8G8_UNORM:
        return {DXGI_FORMAT_R8G8_UNORM, 2, false, "RG8"};
    case DXGI_FORMAT_R8G8_TYPELESS:
        return {DXGI_FORMAT_R8G8_UNORM, 2, false, "RG8t"};
    case DXGI_FORMAT_R8_UNORM:
        return {DXGI_FORMAT_R8_UNORM, 1, false, "R8"};
    case DXGI_FORMAT_R8_TYPELESS:
        return {DXGI_FORMAT_R8_UNORM, 1, false, "R8t"};
    case DXGI_FORMAT_R16_FLOAT:
        return {DXGI_FORMAT_R16_FLOAT, 2, true, "R16F"};
    case DXGI_FORMAT_R16_TYPELESS:
        return {DXGI_FORMAT_R16_FLOAT, 2, true, "R16Ft"};
    case DXGI_FORMAT_R32_FLOAT:
        return {DXGI_FORMAT_R32_FLOAT, 4, true, "R32F"};
    case DXGI_FORMAT_R32_TYPELESS:
        return {DXGI_FORMAT_R32_FLOAT, 4, true, "R32Ft"};
    default:
        return {};
    }
}

inline float HalfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) & 0x8000u) << 16;
    const std::uint32_t exp = (static_cast<std::uint32_t>(h) >> 10) & 0x1fu;
    const std::uint32_t mant = static_cast<std::uint32_t>(h) & 0x03ffu;
    std::uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            // Subnormal half -> normalized float.
            float val = std::ldexp(static_cast<float>(mant), -24);
            return sign ? -val : val;
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out{};
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

inline float DecodeMiniFloat(std::uint32_t raw, unsigned mantBits) noexcept {
    const std::uint32_t mantMask = (1u << mantBits) - 1u;
    const std::uint32_t exp = (raw >> mantBits) & 0x1fu;
    const std::uint32_t mant = raw & mantMask;
    if (exp == 0) {
        if (mant == 0) return 0.0f;
        return std::ldexp(static_cast<float>(mant), -14 - static_cast<int>(mantBits));
    }
    if (exp == 31) {
        return 0.0f;  // Treat Inf/NaN in mini-float HDR as 0 for bounded tone compression.
    }
    return std::ldexp(1.0f + static_cast<float>(mant) / static_cast<float>(1u << mantBits),
                      static_cast<int>(exp) - 15);
}

inline float ToneCompressProbeValue(float v, bool isHdrFloat) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    if (!isHdrFloat) {
        return std::clamp(v, 0.0f, 1.0f);
    }
    // Preserve sign while compressing arbitrary HDR luminance into [-1, 1] via x / (1 + |x|).
    return v / (1.0f + std::fabs(v));
}

inline std::array<float, 3> DecodeProbePixel(const std::byte* pixel, DXGI_FORMAT copyFormat) noexcept {
    const auto u8 = [&](std::size_t off) noexcept {
        return static_cast<float>(std::to_integer<std::uint8_t>(pixel[off])) * (1.0f / 255.0f);
    };
    const auto readU16 = [&](std::size_t off) noexcept {
        std::uint16_t v{};
        std::memcpy(&v, pixel + off, sizeof(v));
        return v;
    };
    const auto readU32 = [&](std::size_t off) noexcept {
        std::uint32_t v{};
        std::memcpy(&v, pixel + off, sizeof(v));
        return v;
    };
    switch (copyFormat) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return {u8(2), u8(1), u8(0)};
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return {u8(0), u8(1), u8(2)};
    case DXGI_FORMAT_R10G10B10A2_UNORM: {
        const auto p = readU32(0);
        return {
            static_cast<float>(p & 0x3ffu) * (1.0f / 1023.0f),
            static_cast<float>((p >> 10) & 0x3ffu) * (1.0f / 1023.0f),
            static_cast<float>((p >> 20) & 0x3ffu) * (1.0f / 1023.0f),
        };
    }
    case DXGI_FORMAT_R11G11B10_FLOAT: {
        const auto p = readU32(0);
        return {
            ToneCompressProbeValue(DecodeMiniFloat(p & 0x7ffu, 6), true),
            ToneCompressProbeValue(DecodeMiniFloat((p >> 11) & 0x7ffu, 6), true),
            ToneCompressProbeValue(DecodeMiniFloat((p >> 22) & 0x3ffu, 5), true),
        };
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return {
            ToneCompressProbeValue(HalfToFloat(readU16(0)), true),
            ToneCompressProbeValue(HalfToFloat(readU16(2)), true),
            ToneCompressProbeValue(HalfToFloat(readU16(4)), true),
        };
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return {
            static_cast<float>(readU16(0)) * (1.0f / 65535.0f),
            static_cast<float>(readU16(2)) * (1.0f / 65535.0f),
            static_cast<float>(readU16(4)) * (1.0f / 65535.0f),
        };
    case DXGI_FORMAT_R16G16_FLOAT:
        return {
            ToneCompressProbeValue(HalfToFloat(readU16(0)), true),
            ToneCompressProbeValue(HalfToFloat(readU16(2)), true),
            0.0f,
        };
    case DXGI_FORMAT_R8G8_UNORM:
        return {u8(0), u8(1), 0.0f};
    case DXGI_FORMAT_R8_UNORM: {
        const float r = u8(0);
        return {r, r, r};
    }
    case DXGI_FORMAT_R16_FLOAT: {
        const float r = ToneCompressProbeValue(HalfToFloat(readU16(0)), true);
        return {r, r, r};
    }
    case DXGI_FORMAT_R32_FLOAT: {
        float v{};
        std::memcpy(&v, pixel, sizeof(v));
        const float r = ToneCompressProbeValue(v, true);
        return {r, r, r};
    }
    default:
        return {0.0f, 0.0f, 0.0f};
    }
}

inline XrBlitUvRect ComposeProbeUvRect(const XrBlitUvRect& outer, const XrBlitUvRect& inner) noexcept {
    return XrBlitUvRect{
        outer.uOffset + inner.uOffset * outer.uScale,
        outer.vOffset + inner.vOffset * outer.vScale,
        outer.uScale * inner.uScale,
        outer.vScale * inner.vScale,
    };
}

inline std::uint32_t ComputeProbeSampleRowY(std::uint32_t rowIndex, std::uint32_t height,
                                            const XrBlitUvRect& sampleRect) noexcept {
    if (height == 0) return 0;
    const float vNorm = (static_cast<float>(rowIndex) + 0.5f) / static_cast<float>(kProbeRows);
    const float vSample = sampleRect.vOffset + vNorm * sampleRect.vScale;
    const int y = static_cast<int>(std::lround(vSample * static_cast<float>(height) - 0.5f));
    return static_cast<std::uint32_t>(std::clamp(y, 0, static_cast<int>(height - 1)));
}

// Compact 32 x 128 RGB thumbnail extracted from GPU readback rows.
struct ProbeGrid {
    std::array<std::array<float, 3>, kProbeRows * kProbeCols> pixels{};
    float meanEnergy{};
    bool valid{};
};

inline ProbeGrid BuildProbeGridFromRows(const std::byte* base, std::uint32_t rowStrideBytes,
                                        std::uint32_t width, DXGI_FORMAT copyFormat,
                                        std::uint32_t bytesPerPixel,
                                        const XrBlitUvRect& sampleRect) noexcept {
    ProbeGrid grid{};
    if (!base || width == 0 || bytesPerPixel == 0 || rowStrideBytes < width * bytesPerPixel) {
        return grid;
    }
    double energySum = 0.0;
    const float maxX = static_cast<float>(width - 1);
    for (std::uint32_t r = 0; r < kProbeRows; ++r) {
        const std::byte* rowPtr = base + static_cast<std::size_t>(r) * rowStrideBytes;
        for (std::uint32_t c = 0; c < kProbeCols; ++c) {
            const float uNorm = (static_cast<float>(c) + 0.5f) / static_cast<float>(kProbeCols);
            const float uSample = sampleRect.uOffset + uNorm * sampleRect.uScale;
            const float fx = std::clamp(uSample * static_cast<float>(width) - 0.5f, 0.0f, maxX);
            const auto x0 = static_cast<std::uint32_t>(fx);
            const auto x1 = std::min(x0 + 1u, width - 1u);
            const float frac = fx - static_cast<float>(x0);
            const auto p0 = DecodeProbePixel(rowPtr + static_cast<std::size_t>(x0) * bytesPerPixel, copyFormat);
            const auto p1 = DecodeProbePixel(rowPtr + static_cast<std::size_t>(x1) * bytesPerPixel, copyFormat);
            std::array<float, 3> blended{};
            for (std::size_t ch = 0; ch < 3; ++ch) {
                blended[ch] = p0[ch] + (p1[ch] - p0[ch]) * frac;
                energySum += std::fabs(blended[ch]);
            }
            grid.pixels[r * kProbeCols + c] = blended;
        }
    }
    grid.meanEnergy = static_cast<float>(energySum / static_cast<double>(kProbeRows * kProbeCols * 3));
    grid.valid = true;
    return grid;
}

struct PassComparison {
    float meanDiff{};
    float p95Diff{};
    float leftEdgeDiff{};    // u in [0, 0.20)
    float centerDiff{};      // u in [0.20, 0.80)
    float rightEdgeDiff{};   // u in [0.80, 1.0]
    float topEdgeDiff{};     // v in [0, 0.20)
    float bottomEdgeDiff{};  // v in [0.80, 1.0]
    float bestDxPct{};       // % of image width (+ means Asym content shifted right relative to Sym)
    float bestDyPct{};       // % of image height (+ means Asym content shifted down relative to Sym)
    float bestDxPx{};        // native pixels in RT width
    float bestDyPx{};        // native pixels in RT height
    float shiftedMeanDiff{}; // meanDiff at (bestDx, bestDy) over overlapping region
    bool valid{};
};

inline PassComparison CompareProbeGrids(const ProbeGrid& sym, const ProbeGrid& asym,
                                        std::uint32_t rtWidth, std::uint32_t rtHeight) noexcept {
    PassComparison out{};
    if (!sym.valid || !asym.valid) {
        return out;
    }
    constexpr std::size_t kTotal = kProbeRows * kProbeCols;
    std::array<float, kTotal> diffs{};
    double sumAll = 0.0;
    double sumL = 0.0, sumC = 0.0, sumR = 0.0, sumT = 0.0, sumB = 0.0;
    std::size_t cntL = 0, cntC = 0, cntR = 0, cntT = 0, cntB = 0;

    for (std::uint32_t r = 0; r < kProbeRows; ++r) {
        for (std::uint32_t c = 0; c < kProbeCols; ++c) {
            const std::size_t idx = r * kProbeCols + c;
            const auto& a = asym.pixels[idx];
            const auto& s = sym.pixels[idx];
            const float d = (std::fabs(a[0] - s[0]) + std::fabs(a[1] - s[1]) + std::fabs(a[2] - s[2])) * (1.0f / 3.0f);
            diffs[idx] = d;
            sumAll += d;
            if (c < kProbeCols / 5u) {
                sumL += d;
                ++cntL;
            } else if (c >= (kProbeCols * 4u) / 5u) {
                sumR += d;
                ++cntR;
            } else {
                sumC += d;
                ++cntC;
            }
            if (r < kProbeRows / 5u) {
                sumT += d;
                ++cntT;
            } else if (r >= (kProbeRows * 4u) / 5u) {
                sumB += d;
                ++cntB;
            }
        }
    }

    out.meanDiff = static_cast<float>(sumAll / static_cast<double>(kTotal));
    std::sort(diffs.begin(), diffs.end());
    out.p95Diff = diffs[(kTotal * 95u) / 100u];
    out.leftEdgeDiff = cntL ? static_cast<float>(sumL / static_cast<double>(cntL)) : 0.0f;
    out.centerDiff = cntC ? static_cast<float>(sumC / static_cast<double>(cntC)) : 0.0f;
    out.rightEdgeDiff = cntR ? static_cast<float>(sumR / static_cast<double>(cntR)) : 0.0f;
    out.topEdgeDiff = cntT ? static_cast<float>(sumT / static_cast<double>(cntT)) : 0.0f;
    out.bottomEdgeDiff = cntB ? static_cast<float>(sumB / static_cast<double>(cntB)) : 0.0f;

    // 2D shift search: evaluate asym(r + dy, c + dx) vs sym(r, c) over overlapping
    // interior to expose any pass that dropped _31/_32 (typically +-10..15% shift).
    constexpr int kMaxDx = 24;  // +-18.75% of width
    constexpr int kMaxDy = 5;   // +-15.6% of height
    auto evalShift = [&](int dx, int dy) noexcept -> float {
        const int rStart = std::max(0, -dy);
        const int rEnd = std::min(static_cast<int>(kProbeRows), static_cast<int>(kProbeRows) - dy);
        const int cStart = std::max(0, -dx);
        const int cEnd = std::min(static_cast<int>(kProbeCols), static_cast<int>(kProbeCols) - dx);
        if (rEnd <= rStart || cEnd <= cStart) return 1.0e9f;
        double sum = 0.0;
        std::size_t count = 0;
        for (int r = rStart; r < rEnd; ++r) {
            const int ar = r + dy;
            for (int c = cStart; c < cEnd; ++c) {
                const auto& s = sym.pixels[static_cast<std::size_t>(r) * kProbeCols + static_cast<std::size_t>(c)];
                const auto& a = asym.pixels[static_cast<std::size_t>(ar) * kProbeCols + static_cast<std::size_t>(c + dx)];
                sum += (std::fabs(a[0] - s[0]) + std::fabs(a[1] - s[1]) + std::fabs(a[2] - s[2])) * (1.0 / 3.0);
                ++count;
            }
        }
        return count ? static_cast<float>(sum / static_cast<double>(count)) : 1.0e9f;
    };

    float bestErr = evalShift(0, 0);
    int bestDx = 0;
    int bestDy = 0;
    // Coarse pass (step 2 in X, step 1 in Y) then fine refinement around best.
    for (int dy = -kMaxDy; dy <= kMaxDy; ++dy) {
        for (int dx = -kMaxDx; dx <= kMaxDx; dx += 2) {
            const float err = evalShift(dx, dy);
            if (err + 1.0e-5f < bestErr) {
                bestErr = err;
                bestDx = dx;
                bestDy = dy;
            }
        }
    }
    const int coarseDx = bestDx;
    const int coarseDy = bestDy;
    for (int dy = std::max(-kMaxDy, coarseDy - 1); dy <= std::min(kMaxDy, coarseDy + 1); ++dy) {
        for (int dx = std::max(-kMaxDx, coarseDx - 2); dx <= std::min(kMaxDx, coarseDx + 2); ++dx) {
            const float err = evalShift(dx, dy);
            if (err + 1.0e-5f < bestErr) {
                bestErr = err;
                bestDx = dx;
                bestDy = dy;
            }
        }
    }

    out.shiftedMeanDiff = bestErr;
    out.bestDxPct = (static_cast<float>(bestDx) / static_cast<float>(kProbeCols)) * 100.0f;
    out.bestDyPct = (static_cast<float>(bestDy) / static_cast<float>(kProbeRows)) * 100.0f;
    out.bestDxPx = (static_cast<float>(bestDx) / static_cast<float>(kProbeCols)) * static_cast<float>(rtWidth);
    out.bestDyPx = (static_cast<float>(bestDy) / static_cast<float>(kProbeRows)) * static_cast<float>(rtHeight);
    out.valid = true;
    return out;
}

// Pure deterministic state machine driving the automatic 6-frame locked-pose A/B burst.
class BurstStateMachine {
public:
    BurstPhase Phase() const noexcept { return phase_; }
    bool IsPoseLocked() const noexcept {
        return phase_ == BurstPhase::SymWarmup || phase_ == BurstPhase::SymCapture ||
               phase_ == BurstPhase::AsymWarmup || phase_ == BurstPhase::AsymCapture;
    }
    std::uint32_t CompletedSceneCount() const noexcept { return probedSceneCount_; }
    std::uint32_t SceneEpoch() const noexcept { return sceneEpoch_; }
    const void* ActiveBurstScene() const noexcept { return burstScene_; }
    const std::array<XrView, 2>& LockedViews() const noexcept { return lockedViews_; }
    const XrPosef& LockedAnchor() const noexcept { return lockedAnchor_; }

    bool HasProbedScene(const void* scene) const noexcept {
        if (!scene) return true;
        for (std::uint32_t i = 0; i < probedSceneCount_; ++i) {
            if (probedScenes_[i].scene == scene && probedScenes_[i].epoch == sceneEpoch_) return true;
        }
        return false;
    }

    // Called from NativeStereoCoordinator::IssueRequestLocked on every issued StereoFrame.
    // Mutates frame/anchor in-place only during the short (~80ms) locked A/B burst.
    bool ApplyToIssuedFrame(StereoFrame& frame, XrPosef& anchor, const void* scene,
                            std::uint64_t nowMs) noexcept {
        if (!scene) {
            Abort();
            return false;
        }
        if (phase_ == BurstPhase::Idle) {
            if (scene != stableScene_) {
                stableScene_ = scene;
                stableFrames_ = 0;
            }
            if (probedSceneCount_ >= kMaxProbedScenes || HasProbedScene(scene)) {
                frame.symmetricProjection = false;
                return false;
            }
            if (++stableFrames_ < kStableFramesBeforeProbe) {
                frame.symmetricProjection = false;
                return false;
            }
            // Start locked-pose A/B burst for this scene.
            phase_ = BurstPhase::SymWarmup;
            burstScene_ = scene;
            burstStartMs_ = nowMs;
            lockedHead_ = frame.head;
            lockedViews_ = frame.views;
            lockedAnchor_ = anchor;
            symWarmupClaimed_ = 0;
            asymWarmupClaimed_ = 0;
            symCaptureSerial_ = 0;
            asymCaptureSerial_ = 0;
        }

        if (phase_ == BurstPhase::WaitingGpu) {
            frame.symmetricProjection = false;
            return false;
        }

        if (scene != burstScene_ || (nowMs >= burstStartMs_ && nowMs - burstStartMs_ > kBurstTimeoutMs)) {
            Abort();
            frame.symmetricProjection = false;
            return false;
        }

        frame.head = lockedHead_;
        frame.views = lockedViews_;
        anchor = lockedAnchor_;
        frame.symmetricProjection = (phase_ == BurstPhase::SymWarmup || phase_ == BurstPhase::SymCapture);
        return true;
    }

    // Called from EnterChild (render graph thread) when a Stereo pair is claimed.
    CaptureRole OnEnterWorldFrame(const void* scene, std::uint64_t frameSerial,
                                  bool symmetricProjection, std::uint64_t nowMs) noexcept {
        if (!IsPoseLocked() || !scene || scene != burstScene_ || frameSerial == 0) {
            return CaptureRole::None;
        }
        if (nowMs >= burstStartMs_ && nowMs - burstStartMs_ > kBurstTimeoutMs) {
            Abort();
            return CaptureRole::None;
        }
        if (phase_ == BurstPhase::SymWarmup) {
            if (symmetricProjection) {
                if (++symWarmupClaimed_ >= kWarmupFramesPerMode) {
                    phase_ = BurstPhase::SymCapture;
                }
            }
            return CaptureRole::None;
        }
        if (phase_ == BurstPhase::SymCapture) {
            if (symmetricProjection && symCaptureSerial_ == 0) {
                symCaptureSerial_ = frameSerial;
                return CaptureRole::SymCapture;
            }
            return CaptureRole::None;
        }
        if (phase_ == BurstPhase::AsymWarmup) {
            if (!symmetricProjection) {
                if (++asymWarmupClaimed_ >= kWarmupFramesPerMode) {
                    phase_ = BurstPhase::AsymCapture;
                }
            }
            return CaptureRole::None;
        }
        if (phase_ == BurstPhase::AsymCapture) {
            if (!symmetricProjection && asymCaptureSerial_ == 0) {
                asymCaptureSerial_ = frameSerial;
                return CaptureRole::AsymCapture;
            }
            return CaptureRole::None;
        }
        return CaptureRole::None;
    }

    // Called from LeaveWrapper when a SymCapture or AsymCapture frame finishes recording.
    bool OnLeaveWorldFrame(CaptureRole role, std::uint64_t frameSerial, bool ok) noexcept {
        if (role == CaptureRole::None) return false;
        if (role == CaptureRole::SymCapture && phase_ == BurstPhase::SymCapture &&
            frameSerial == symCaptureSerial_) {
            if (!ok) {
                Abort();
                return false;
            }
            phase_ = BurstPhase::AsymWarmup;
            asymWarmupClaimed_ = 0;
            return true;
        }
        if (role == CaptureRole::AsymCapture && phase_ == BurstPhase::AsymCapture &&
            frameSerial == asymCaptureSerial_) {
            if (!ok) {
                Abort();
                return false;
            }
            phase_ = BurstPhase::WaitingGpu;
            return true;
        }
        return false;
    }

    // Called after GPU analysis completes (or times out) to mark scene done and return to Idle.
    void CompleteWaitingGpu(bool recordSceneCompleted) noexcept {
        if (phase_ != BurstPhase::WaitingGpu) return;
        if (recordSceneCompleted && burstScene_ && !HasProbedScene(burstScene_) &&
            probedSceneCount_ < kMaxProbedScenes) {
            probedScenes_[probedSceneCount_++] = {burstScene_, sceneEpoch_};
            completedCurrentEpoch_ = true;
        }
        phase_ = BurstPhase::Idle;
        burstScene_ = nullptr;
        stableFrames_ = 0;
    }

    void Abort() noexcept {
        if (phase_ == BurstPhase::WaitingGpu) {
            return;  // GPU readback already recorded; let it finish & free cleanly.
        }
        phase_ = BurstPhase::Idle;
        burstScene_ = nullptr;
        stableFrames_ = 0;
        symWarmupClaimed_ = 0;
        asymWarmupClaimed_ = 0;
        symCaptureSerial_ = 0;
        asymCaptureSerial_ = 0;
    }

    void ResetStableCounter() noexcept {
        stableScene_ = nullptr;
        stableFrames_ = 0;
        if (IsPoseLocked()) {
            Abort();
        }
        if (completedCurrentEpoch_) {
            ++sceneEpoch_;
            completedCurrentEpoch_ = false;
        }
    }

private:
    struct ProbedSceneKey {
        const void* scene{};
        std::uint32_t epoch{};
    };

    BurstPhase phase_{BurstPhase::Idle};
    const void* stableScene_{};
    std::uint32_t stableFrames_{};
    std::uint32_t sceneEpoch_{};
    bool completedCurrentEpoch_{};
    const void* burstScene_{};
    std::uint64_t burstStartMs_{};
    XrPosef lockedHead_{};
    std::array<XrView, 2> lockedViews_{};
    XrPosef lockedAnchor_{};
    std::uint32_t symWarmupClaimed_{};
    std::uint32_t asymWarmupClaimed_{};
    std::uint64_t symCaptureSerial_{};
    std::uint64_t asymCaptureSerial_{};
    std::array<ProbedSceneKey, kMaxProbedScenes> probedScenes_{};
    std::uint32_t probedSceneCount_{};
};

}  // namespace asym_probe

// Runtime probe lifecycle & hooks (implemented in katana_asymmetric_probe.cpp).
bool InstallKatanaAsymmetricProbe(HMODULE game) noexcept;

// Called from NativeStereoCoordinator::IssueRequestLocked.
void ApplyKatanaAsymmetricProbeToRequest(StereoFrame& frame, XrPosef& anchor, const void* scene) noexcept;

// Called from NativeStereoCoordinator::Present / CancelCapture / SelectScene.
void PollKatanaAsymmetricProbe() noexcept;
void NotifyKatanaAsymmetricProbeSceneReset() noexcept;

// Called from stock_stereo_detail EnterChild / AfterWorldNode / LeaveWrapper.
asym_probe::CaptureRole OnKatanaAsymmetricProbeEnterFrame(const KatanaNativeViewPair& pair) noexcept;
void OnKatanaAsymmetricProbeAfterNode(asym_probe::CaptureRole role, const KatanaNativeViewPair& pair,
                                      std::uint32_t eye, void* writer, const void* surface,
                                      std::uint32_t fileIdx, std::uint32_t nodeId,
                                      std::uint32_t classId, bool executed) noexcept;
void OnKatanaAsymmetricProbeLeaveFrame(asym_probe::CaptureRole role, const KatanaNativeViewPair& pair,
                                       bool completedBothEyes) noexcept;

// Called from ConfirmKatanaEyeCapture on ExecuteCommandLists.
void ConfirmKatanaAsymmetricProbe(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept;

// Lightweight counter instrumentation for the 7 existing asymmetric hooks.
void RecordKatanaAsymHookEvent(asym_probe::AsymHookId id, bool applied, bool rejected = false) noexcept;
void RecordKatanaAsymCsmDiagnostic(float p31, float p32, float p34, float tanX, float tanY,
                                   float maxTanX, float maxTanY, bool validMaxTan) noexcept;
void RecordKatanaAsymHorizonDiagnostic(float copiedVfov, float eyeVfov, float copiedAspect,
                                       float eyeAspect, float p32, float p34) noexcept;

}  // namespace dwvr

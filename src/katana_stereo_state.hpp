#pragma once

#include "katana_asymmetric_probe.hpp"
#include "katana_eye_adaptation_parity.hpp"
#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "katana_water_parity.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace dwvr::stock_stereo_detail {

inline constexpr std::uint32_t kNestedView = 0x80000000;
inline constexpr std::size_t kWorldShadowRendererVtable = 0x33ef168;
inline constexpr std::size_t kSlotArray = 0x158;
inline constexpr std::size_t kSkyLight = 0x3c70;
inline constexpr std::size_t kWriter = 0x20;
inline constexpr std::size_t kTargetEntrySize = 0x268;
inline constexpr std::size_t kWriterTargets = 0x2990;
inline constexpr std::size_t kWriterTargetCount = 0x2998;
inline constexpr std::size_t kWriterTargetIndex = 0x299c;
inline constexpr std::size_t kSkyCameraPayloadOffset = 0x10;
inline constexpr std::size_t kSkyDrawReturnOffset = 0x9238;
inline constexpr std::size_t kSkyDrawResultRva = 0x1fc95ba;
inline constexpr std::size_t kExposurePublishRva = 0x1ca3728;
inline constexpr std::size_t kExposureTextureVtable = 0x35629d8;
inline constexpr std::size_t kExposureTextureSurface = 0x68;
inline constexpr std::size_t kViewSettingEyeTextures = 0x468;
inline constexpr std::size_t kPublishedExposureTexture = 0x50;
inline constexpr std::size_t kSurfaceVtable = 0x355eb78;
inline constexpr std::size_t kPushColorBinding = 0x9d8b90;
inline constexpr std::size_t kCopyColorBinding = 0x220c040;
inline constexpr std::size_t kPopColorBinding = 0x9d8060;
inline constexpr std::size_t kClearColorValue = 0x1fd80e0;
inline constexpr std::size_t kClearBindings = 0x1c7d790;
inline constexpr std::size_t kWriterSetViewport = 0xce1840;
inline constexpr std::size_t kWriterSetScissorRect = 0xce13a0;
inline constexpr std::size_t kWriterRingFlush = 0x220dfd0;

struct ColorBinding {
    std::int32_t depth{};
    const void* surface{};
};

struct TargetBinding {
    std::int32_t depth{};
    const void* colorSurface{};
    const void* depthSurface{};
};

struct Recording {
    KatanaScenePackage scene;
    std::optional<KatanaNativeViewPair> pair;
    std::uintptr_t stack{};
    const void* context{};
    const void* package{};
    const void* graph{};
    const void* rightGraphOwner{};
    void* writer{};
    std::int32_t entryDepth{};
    ColorBinding base;
    const void* beginSceneInstance{};
    std::int32_t beginScenePreDepth{-1};
    const void* beginScenePreSurface{};
    const void* primarySceneColor{};
    std::int32_t worldDepthStackIndex{-1};
    const void* worldDepthColorSurface{};
    const void* worldDepthSurface{};
    std::uint32_t depthEyes{};
    const void* primaryExposureTexture{};
    const void* primaryEa2Texture{};
    const void* primaryLensPlaneTable{};
    std::uint16_t primaryEa2Width{};
    std::uint16_t primaryEa2Height{};
    bool rightEyeUsingPrimaryEa2{};
    bool rightEyeSkipEa2Compute{};
    bool primaryLensFirstExec{};
    const void* leftShadowWrapper{};
    const void* leftShadowRenderer{};
    StereoDirectionalShadowSwap rightDirectionalShadowSwap{};
    bool rightShadowShared{};
    bool leftLocalLightShadowRendered{};
    std::uint32_t leftLocalLightShadowFlags{};
    StereoLocalLightListSwap rightLocalLightListSwap{};
    bool rightLocalLightsShared{};
    bool leftComputeSkinningRan{};
    StereoSimMeshDedupSet leftSimulatedMeshes{};
    std::optional<std::uint64_t> leftTerrainAtlasSig{};
    const void* leftSkyAmbientTexture{};
    std::optional<float> primaryApplyDeltaTime;
    std::optional<float> primaryLuminance;
    std::optional<float> primaryExposureScale;
    std::optional<float> primaryApplyExposure;
    std::optional<float> primaryToneMapScale;
    std::uint32_t slot{};
    std::uint32_t viewEyes{};
    std::uint32_t applyEyes{};
    std::uint32_t applyCompletedEyes{};
    std::uint32_t colorEyes{};
    const std::byte* skyCameraPayload{};
    std::uintptr_t skyDrawCallerStack{};
    std::uint32_t skyProjectionEyes{};
    std::uint32_t skyRayOpticsEyes{};
    std::uint32_t skyDomeOpticsEyes{};
    std::uint32_t skyCallEyes{};
    std::uint32_t skyCompositeEyes{};
    std::array<std::uint32_t, 2> skyResults{};
    std::uint32_t skyCenterMask{};
    std::array<KatanaCameraBasis, 3> primarySky{};
    KatanaSkyRays skyRays{};
    KatanaCloudSamplePair cloudSamples{};
    KatanaCloudWindPair cloudWind{};
    KatanaCloudHistoryPair cloudHistory{};
    KatanaCloudCoordinatePair cloudCoordinates{};
    std::array<std::uintptr_t, 2> cloudRenderers{};
    std::optional<std::array<float, 2>> staticNatureUv1{};
    std::optional<std::array<float, 2>> staticNatureUv2{};
    KatanaWaterParityState waterParity{};
    bool overheadSnapshotReady{};
    float overheadTanX{}, overheadTanY{};
    std::array<unsigned, 2> overheadSortZ{};
    std::array<unsigned, 2> overheadDecoded{};
    unsigned overheadUnits{}, overheadLayouts{};
    std::array<unsigned, 2> overheadWorld{};
    std::array<unsigned, 2> overheadTextOwned{};
    std::array<unsigned, 2> overheadPivotHits{};
    std::array<unsigned, 2> overheadDepthOff{};
    std::array<unsigned, 2> overheadCase6Fixed{};
    std::array<unsigned, 2> overheadEmptyList{};
    std::array<unsigned, 2> overheadBadVp{};
    std::array<unsigned, 2> overheadOffRoot{};
    std::array<unsigned, 2> overheadRawFail{};
    std::array<std::byte, 64> overheadHeadToWorld{};
    std::array<unsigned, 2> overheadMatched{};
    std::array<unsigned, 2> overheadFallback{};
    std::array<std::optional<std::uint32_t>, 2> dlssViewports{};
    bool worldPackage{};
    bool rightReflectionBindings{};
    bool hudCaptured{};
    unsigned hudClearFixes{};
    unsigned hudGlyphFlagMask{};
    unsigned hudBlurDoCopyMask{};
    std::int32_t hudBlurMaxW{};
    std::int32_t hudBlurMaxH{};
    std::array<unsigned, 2> hudCase5{};
    std::array<unsigned, 2> hudCase6{};
    std::array<unsigned, 2> hudSubRtDraws{};
    std::array<unsigned, 2> hudBlurComposites{};
    std::array<unsigned, 2> hudBlurNested{};
    std::array<unsigned, 2> hudBlurOnRoot{};
    std::array<unsigned, 2> hudBlurMatUploads{};
    std::array<unsigned, 2> hudCase8Composites{};
    std::array<unsigned, 2> hudWideQuads{};
    asym_probe::CaptureRole probeRole{};
    std::uint32_t probeNodeFileIdx{};
    std::uint32_t probeNodeId{};
    std::uint32_t probeNodeClass{};
    const void* probeLastSurface{};
};

enum class Stage : std::uint64_t {
    Graph = 1ull << 0,
    Scene = 1ull << 1,
    ColorTarget = 1ull << 2,
    Draw = 1ull << 3,
    RightOwner = 1ull << 4,
    StereoColors = 1ull << 5,
    WaterObjAUpdateSynced = 1ull << 6,
    StereoWorldBindingsMissing = 1ull << 7,
    ShadowBounds = 1ull << 8,
    BattleChildren = 1ull << 9,
    MissingBattleChild = 1ull << 10,
    StereoWorldBindingsReady = 1ull << 11,
    SharedSkyLight = 1ull << 12,
    SceneLighting = 1ull << 13,
    StereoExposure = 1ull << 14,
    RightReflectionHistory = 1ull << 15,
    StaticNatureWaterUvSynced = 1ull << 16,
    RightSceneClear = 1ull << 17,
    DlssViewports = 1ull << 18,
    RightNativeSceneClear = 1ull << 19,
    EyeExposureCopied = 1ull << 20,
    EyeExposureUnavailable = 1ull << 21,
    StereoToneMap = 1ull << 22,
    WorldExposureCopied = 1ull << 23,
    WorldExposureUnavailable = 1ull << 24,
    RightShadowCacheFixed = 1ull << 25,
    RightSubLightShadows = 1ull << 26,
    NatureSkyUpdateOptics = 1ull << 27,
    WorldShadowStaticCacheReset = 1ull << 28,
    VolumetricFogStereoFresh = 1ull << 29,
    MeshletDualViewSlotFixed = 1ull << 30,
    BattleSkyDomeOptics = 1ull << 31,
    HorizonClipUpPreserved = 1ull << 32,
    ShadowGlobalResetRearmed = 1ull << 33,
    WorldShadowKeyIsolated = 1ull << 34,
    VolFogRightSkyLight = 1ull << 35,
    VolFogRightSubLightSlot = 1ull << 36,
    VolFogSeparateStateKept = 1ull << 37,
    OldEffectRightSlot = 1ull << 38,
    ApplyAspectFixed = 1ull << 39,
    GlareAspectFixed = 1ull << 40,
    SunProjPosIsolated = 1ull << 41,
    RightGbufferCleared = 1ull << 42,
    RightDirectOcclusionCleared = 1ull << 43,
    CheckSkip10Cleared = 1ull << 44,
    CheckSkip12Bypassed = 1ull << 45,
    GetSkyLightFallback = 1ull << 46,
    DecalRoadFallback = 1ull << 47,
    VfxSlotOpacityMirrored = 1ull << 48,
    PureEyeCaptureBeforeHdrOut = 1ull << 49,
    RightSslViewRemapped = 1ull << 50,
    TransparentHudCaptureActive = 1ull << 51,
    WorldSpaceOverheadUiActive = 1ull << 52,
    StaticNatureFlag4Optics = 1ull << 53,
    CloudWindStateSynced = 1ull << 54,
    OverheadDepthDisabled = 1ull << 55,
    HudClearClipFixed = 1ull << 56,
    ApplySunLightFallback = 1ull << 57,
    RightEa2SharedReadOnly = 1ull << 58,
    RightEa2FallbackOwnUav = 1ull << 59,
    EyeAdaptation4KCBIsolated = 1ull << 60,
    DeferredPointLightShadowRight = 1ull << 61,
    LensSimulateModeIsolated = 1ull << 62,
    HudMatteClearedAfterCapture = 1ull << 63,
};

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> expected;
    void (*callback)(SafetyHookContext&) noexcept;
};

extern thread_local Recording recording;
extern std::atomic<bool> ready;
extern std::atomic<bool> packetTrackingActive;
extern const std::byte* gameImage;

bool FirstReport(Stage stage) noexcept;
bool IsKatanaStereoTraceEnabled() noexcept;
std::optional<ColorBinding> GetColorBinding(const void* writer) noexcept;
std::optional<TargetBinding> GetTargetBinding(const void* writer) noexcept;
void CaptureKatanaStereoEyeColor(Recording& work, std::uint32_t eye) noexcept;
void ReportKatanaStereoLeave(const Recording& work, bool stateRestored) noexcept;

template <typename T>
inline T Read(const void* address, std::size_t offset = 0) noexcept {
    T result{};
    std::memcpy(&result, static_cast<const std::byte*>(address) + offset, sizeof(result));
    return result;
}

template <typename T>
inline T ReadAt(std::uintptr_t address) noexcept {
    return Read<T>(reinterpret_cast<const void*>(address));
}

inline const void* View(const void* package, std::uint32_t slot) noexcept {
    return Read<const void*>(package, kSlotArray + slot * sizeof(void*));
}

inline bool IsActiveStereoGraph(std::uintptr_t context, std::uintptr_t package, std::uint32_t slot) noexcept {
    const auto& work = recording;
    return work.pair && reinterpret_cast<const void*>(context) == work.context &&
           reinterpret_cast<const void*>(package) == work.scene.package && slot == work.slot &&
           Read<std::uint32_t>(work.context, 0x788) == (kNestedView | slot);
}

inline bool IsStereoPass(std::uintptr_t context, std::uintptr_t package, std::uint32_t slot) noexcept {
    const auto& work = recording;
    return IsActiveStereoGraph(context, package, slot) &&
           work.colorEyes == (slot == 0 ? 0u : 1u);
}

inline bool HasSkyLight(const void* record) noexcept {
    return record && Read<const void*>(record, 8);
}

inline bool IsGraphNode(const void* record, const void* instance, std::uint32_t id, std::uint32_t type) noexcept {
    if (!record || Read<const void*>(record, 0x30) != instance) {
        return false;
    }
    const auto* headerRef = Read<const void*>(record, 0x20);
    const auto* header = headerRef ? Read<const void*>(headerRef) : nullptr;
    return header && Read<std::uint32_t>(header, 0x0c) == id && Read<std::uint32_t>(header, 0x10) == type;
}

inline bool IsGraphNodeClass(const void* record, const void* instance, std::uint32_t type) noexcept {
    if (!record || Read<const void*>(record, 0x30) != instance) {
        return false;
    }
    const auto* headerRef = Read<const void*>(record, 0x20);
    const auto* header = headerRef ? Read<const void*>(headerRef) : nullptr;
    return header && Read<std::uint32_t>(header, 0x10) == type;
}

std::span<const Site> GetKatanaStockStereoPassSites() noexcept;
std::span<const Site> GetKatanaStereoSkySites() noexcept;
std::span<const Site> GetKatanaStereoShadowFxSites() noexcept;
void TryActivateRightSharedShadowWrapper(Recording& work) noexcept;
void RestoreRightShadowWrapper(Recording& work) noexcept;
std::span<const Site> GetKatanaStereoExposureFxSites() noexcept;
std::span<const Site> GetKatanaStereoWaterFxSites() noexcept;
std::span<const Site> GetKatanaStereoAsymmetricFxSites() noexcept;

}  // namespace dwvr::stock_stereo_detail

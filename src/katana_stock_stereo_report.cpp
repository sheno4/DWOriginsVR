#include "katana_stereo_state.hpp"

#include "katana_eye_capture.hpp"
#include "log.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <limits>

namespace dwvr::stock_stereo_detail {

thread_local Recording recording;
std::atomic<bool> ready{};
std::atomic<bool> packetTrackingActive{};
const std::byte* gameImage{};

namespace {

std::atomic<std::uint64_t> reportedStages{};

struct SceneRenderInputs {
    const void* scene{};
    const void* atmosphere{};
    const void* cloudMaterial{};
    const void* cloudDetailMaterial{};
    bool operator==(const SceneRenderInputs&) const = default;
};

thread_local SceneRenderInputs lastReportedScene;
thread_local unsigned sceneRevision;
std::atomic<bool> reportedSelection{};

std::uint32_t ViewSubsystemMask(const std::byte* view) noexcept {
    constexpr std::array<std::size_t, 11> offsets{
        0x3cf0, 0x3cf8, 0x3d00, 0x3d08, 0x3d18, 0x3d28, 0x3d30, 0x3d78, 0x3e20, 0x3e48, 0x3e80,
    };
    std::uint32_t mask{};
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (Read<const void*>(view, offsets[i]) != nullptr) {
            mask |= 1u << i;
        }
    }
    return mask;
}

void ReportStereoPasses(const Recording& work, const SceneRenderInputs& inputs, bool restored) noexcept {
    // Count every wrapper, including ones which failed to capture both colors.
    // Trace every frame only on request. Opening the log in a draw loop can
    // otherwise cause missed handoffs on the render thread.
    const bool trace = IsKatanaStereoTraceEnabled();
    struct Counts {
        SceneRenderInputs scene{};
        unsigned frames{}, incomplete{}, unequal{}, aligned{};
        bool sawComposite{}, sawOverhead{}, sawDepth{}, sawUnits{}, sawLayouts{}, sawWorld{}, sawHistory{}, sawRestore{};
        unsigned hudDiagMask{};
        unsigned uvMatches{}, uvMisses{}, windMatches{}, windMisses{};
    };
    thread_local Counts counts;
    // PublishCompletedJob increments sceneEpoch for each package, including
    // consecutive frames of one scene. Group by the authored inputs instead.
    if (counts.scene != inputs) {
        counts = {};
        counts.scene = inputs;
    }
    const auto& samples = work.cloudSamples.inputs;
    const auto asymmetric = [](unsigned mask) {
        return (mask & 0x15u) != ((mask >> 1) & 0x15u);
    };
    const bool unequal = asymmetric(work.skyCallEyes) || asymmetric(work.skyCompositeEyes) ||
        asymmetric(work.skyProjectionEyes) || asymmetric(work.skyRayOpticsEyes) || asymmetric(work.skyRays.eyes) ||
        asymmetric(work.skyDomeOpticsEyes) || asymmetric(work.skyCenterMask) ||
        work.skyResults[0] != work.skyResults[1] || samples[0].has_value() != samples[1].has_value();
    const bool incomplete = work.colorEyes != 2 || !restored;
    const bool firstComposite = !counts.sawComposite && work.skyCompositeEyes == 3;
    const bool firstOverhead = !counts.sawOverhead &&
        (work.overheadMatched[0] || work.overheadMatched[1] || work.overheadFallback[0] || work.overheadFallback[1]);
    const bool firstDepth = !counts.sawDepth && (work.overheadDecoded[0] || work.overheadDecoded[1]);
    const auto& history = work.cloudHistory;
    const auto& uv = work.cloudCoordinates;
    const auto& wind = work.cloudWind;
    const bool firstUv = uv.aligned && !counts.uvMatches;
    const bool firstUvMiss = uv.rejected && !counts.uvMisses;
    const bool firstWind = wind.aligned && !counts.windMatches;
    const bool firstWindMiss = wind.rejected && !counts.windMisses;
    counts.uvMatches += uv.aligned != 0;
    counts.uvMisses += uv.rejected != 0;
    counts.windMatches += wind.aligned;
    counts.windMisses += wind.rejected;
    const bool firstUnits = !counts.sawUnits && work.overheadUnits;
    const bool firstLayouts = !counts.sawLayouts && work.overheadLayouts;
    const bool firstWorld = !counts.sawWorld && (work.overheadWorld[0] || work.overheadWorld[1]);
    const bool firstHistory = !counts.sawHistory && history.changed;
    const bool firstRestore = !counts.sawRestore && history.restored;
    counts.sawUnits |= firstUnits;
    counts.sawLayouts |= firstLayouts;
    counts.sawWorld |= firstWorld;
    counts.sawHistory |= firstHistory;
    counts.sawRestore |= firstRestore;
    counts.sawDepth |= firstDepth;
    counts.sawComposite |= firstComposite;
    counts.sawOverhead |= firstOverhead;
    const bool hudPassMismatch =
        work.hudCase5[0] != work.hudCase5[1] || work.hudCase6[0] != work.hudCase6[1] ||
        work.hudSubRtDraws[0] != work.hudSubRtDraws[1] ||
        work.hudBlurComposites[0] != work.hudBlurComposites[1] ||
        work.hudBlurNested[0] != work.hudBlurNested[1] ||
        work.hudBlurOnRoot[0] != work.hudBlurOnRoot[1] ||
        work.hudBlurMatUploads[0] != work.hudBlurMatUploads[1] ||
        work.hudCase8Composites[0] != work.hudCase8Composites[1] ||
        work.hudWideQuads[0] != work.hudWideQuads[1];
    const unsigned frameHudMask =
        (work.hudClearFixes ? 1u : 0u) |
        ((work.hudCase5[0] || work.hudCase5[1]) ? 2u : 0u) |
        ((work.hudCase6[0] || work.hudCase6[1]) ? 4u : 0u) |
        ((work.hudSubRtDraws[0] || work.hudSubRtDraws[1]) ? 8u : 0u) |
        ((work.hudBlurComposites[0] || work.hudBlurComposites[1]) ? 16u : 0u) |
        ((work.hudWideQuads[0] || work.hudWideQuads[1]) ? 32u : 0u) |
        ((work.hudBlurNested[0] || work.hudBlurNested[1]) ? 64u : 0u) |
        ((work.hudBlurOnRoot[0] || work.hudBlurOnRoot[1]) ? 128u : 0u) |
        ((work.hudCase8Composites[0] || work.hudCase8Composites[1]) ? 256u : 0u) |
        (hudPassMismatch ? 512u : 0u) |
        ((work.hudBlurDoCopyMask & 0xfu) << 10) |
        ((work.hudGlyphFlagMask & 0x3u) << 14);
    const bool newHudDiag = (frameHudMask & ~counts.hudDiagMask) != 0u;
    counts.hudDiagMask |= frameHudMask;
    ++counts.frames;
    counts.incomplete += incomplete;
    counts.unequal += unequal;
    counts.aligned += work.cloudSamples.aligned;
    if (!trace && counts.frames != 1 && counts.frames % 600 != 0 && !firstComposite && !firstOverhead && !firstDepth &&
        !firstUnits && !firstLayouts && !firstWorld && !firstHistory && !firstRestore && !firstUv && !firstUvMiss &&
        !firstWind && !firstWindMiss && !newHudDiag && !(incomplete && counts.incomplete == 1) && !(unequal && counts.unequal == 1) &&
        !(work.cloudSamples.aligned && counts.aligned == 1)) {
        return;
    }
    char message[1664]{};
    std::snprintf(message, sizeof(message),
        "Katana stereo passes epoch=%llu frame=%llu colors=%u depths=%#x restored=%u called=%#x pre=%u/%u "
        "optics=%#x rays=%#x dome=%#x centered=%#x composite=%#x cloudIn=%d/%d aligned=%u "
        "windSync=%u windSkip=%u windDelta=%.6g cloudUV=%#x uvDelta=%.6g uvSync=%#x uvSkip=%#x "
        "cloudVP=%#x sharedVP=%#x diffVP=%#x rewindVP=%#x units=%u layouts=%u worldUI=%u/%u textUI=%u/%u pivotUI=%u/%u depthOff=%u/%u c6Fix=%u/%u "
        "uiGates(empty=%u/%u badVp=%u/%u offRt=%u/%u rawFail=%u/%u) "
        "corners=%#x rayErr=%.6g/%.6g overhead=%u/%u fallback=%u/%u sortZ=%u/%u decodedZ=%u/%u "
        "hud(fix=%#x glyph=%#x c5=%u/%u c6=%u/%u sub=%u/%u blur=%u/%u bNest=%u/%u bRoot=%u/%u bMat=%u/%u c8=%u/%u bRect=%dx%d copy=%#x wide=%u/%u) "
        "ocean(sync=%u shared=%u unmatched=%u rejected=%u tail=%u rippleSkip=%u rippleCopy=%u fftSkip=%u/%u gpuShare=%u) "
        "totals(frames=%u incomplete=%u unequalSky=%u aligned=%u windMatches=%u uvMatches=%u uvMisses=%u).",
        static_cast<unsigned long long>(work.pair->sceneEpoch), static_cast<unsigned long long>(work.pair->frameSerial),
        work.colorEyes, work.depthEyes, static_cast<unsigned>(restored), work.skyCallEyes, work.skyResults[0], work.skyResults[1],
        work.skyProjectionEyes, work.skyRayOpticsEyes, work.skyDomeOpticsEyes, work.skyCenterMask, work.skyCompositeEyes,
        samples[0] ? static_cast<int>(samples[0]->phase) : -1, samples[1] ? static_cast<int>(samples[1]->phase) : -1,
        static_cast<unsigned>(work.cloudSamples.aligned),
        static_cast<unsigned>(wind.aligned), static_cast<unsigned>(wind.rejected), wind.maxDelta,
        uv.seen, uv.maxDelta, uv.aligned, uv.rejected,
        history.seen, history.shared, history.changed, history.restored,
        work.overheadUnits, work.overheadLayouts, work.overheadWorld[0], work.overheadWorld[1],
        work.overheadTextOwned[0], work.overheadTextOwned[1],
        work.overheadPivotHits[0], work.overheadPivotHits[1],
        work.overheadDepthOff[0], work.overheadDepthOff[1],
        work.overheadCase6Fixed[0], work.overheadCase6Fixed[1],
        work.overheadEmptyList[0], work.overheadEmptyList[1],
        work.overheadBadVp[0], work.overheadBadVp[1],
        work.overheadOffRoot[0], work.overheadOffRoot[1],
        work.overheadRawFail[0], work.overheadRawFail[1],
        work.skyRays.eyes,
        work.skyRays.inputError[0], work.skyRays.inputError[1], work.overheadMatched[0], work.overheadMatched[1],
        work.overheadFallback[0], work.overheadFallback[1], work.overheadSortZ[0], work.overheadSortZ[1],
        work.overheadDecoded[0], work.overheadDecoded[1],
        work.hudClearFixes, work.hudGlyphFlagMask,
        work.hudCase5[0], work.hudCase5[1], work.hudCase6[0], work.hudCase6[1],
        work.hudSubRtDraws[0], work.hudSubRtDraws[1],
        work.hudBlurComposites[0], work.hudBlurComposites[1],
        work.hudBlurNested[0], work.hudBlurNested[1],
        work.hudBlurOnRoot[0], work.hudBlurOnRoot[1],
        work.hudBlurMatUploads[0], work.hudBlurMatUploads[1],
        work.hudCase8Composites[0], work.hudCase8Composites[1],
        work.hudBlurMaxW, work.hudBlurMaxH, work.hudBlurDoCopyMask,
        work.hudWideQuads[0], work.hudWideQuads[1],
        work.waterParity.oceanSims.Syncs(), work.waterParity.oceanSims.SharedSkips(),
        work.waterParity.oceanSims.Unmatched(), work.waterParity.oceanSims.Rejected(),
        work.waterParity.oceanSims.TailCopies(), work.waterParity.oceanSims.RippleSkips(),
        work.waterParity.oceanSims.RippleCopies(), work.waterParity.oceanSims.FftUploadShares(),
        work.waterParity.oceanSims.CpuFftSkips(), work.waterParity.oceanSims.GpuShares(),
        counts.frames, counts.incomplete, counts.unequal, counts.aligned, counts.windMatches, counts.uvMatches, counts.uvMisses);
    Log(message);
}


}  // namespace

bool FirstReport(Stage stage) noexcept {
    const auto bit = static_cast<std::uint64_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

bool IsKatanaStereoTraceEnabled() noexcept {
    static const bool trace = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"DWORIGINSVR_STEREO_TRACE", value, 2) == 1 && value[0] == L'1';
    }();
    return trace;
}

std::optional<ColorBinding> GetColorBinding(const void* writer) noexcept {
    if (!writer) {
        return std::nullopt;
    }
    const auto* targets = Read<const std::byte*>(writer, kWriterTargets);
    const auto index = Read<std::int32_t>(writer, kWriterTargetIndex);
    if (!targets || index < 0 || index >= Read<std::int32_t>(writer, kWriterTargetCount)) {
        return std::nullopt;
    }
    const auto* target = targets + static_cast<std::size_t>(index) * kTargetEntrySize;
    const auto* surface = Read<const void*>(target, 0x10);
    if (Read<std::uint32_t>(target) != 1 || !surface) {
        return std::nullopt;
    }
    return ColorBinding{index, surface};
}

std::optional<TargetBinding> GetTargetBinding(const void* writer) noexcept {
    if (!writer) {
        return std::nullopt;
    }
    const auto* targets = Read<const std::byte*>(writer, kWriterTargets);
    const auto index = Read<std::int32_t>(writer, kWriterTargetIndex);
    if (!targets || index < 0 || index >= Read<std::int32_t>(writer, kWriterTargetCount)) {
        return std::nullopt;
    }
    const auto* target = targets + static_cast<std::size_t>(index) * kTargetEntrySize;
    const auto colorCount = Read<std::int32_t>(target);
    const auto* colorSurface = colorCount > 0 ? Read<const void*>(target, 0x10) : nullptr;
    const auto* depthSurface = Read<const void*>(target, 0x08);
    if (!colorSurface && !depthSurface) {
        return std::nullopt;
    }
    return TargetBinding{index, colorSurface, depthSurface};
}

void CaptureKatanaStereoEyeColor(Recording& work, std::uint32_t eye) noexcept {
    if (work.colorEyes != eye || (work.applyCompletedEyes & (1u << eye)) == 0u) {
        return;
    }
    const auto color = GetColorBinding(work.writer);
    const bool validTarget =
        color &&
        ((color->depth == work.base.depth && color->surface == work.base.surface) ||
         (color->depth == work.base.depth + 1 && color->surface != nullptr));
    if (!validTarget) {
        return;
    }
    ++work.colorEyes;
    if (work.pair) {
        if (!MarkKatanaEyeCapture(*work.pair, eye, work.writer, color->surface)) {
            ResetKatanaEyeCapture(work.pair->frameSerial);
            work.pair.reset();
        }
    }
}


void ReportKatanaStereoLeave(const Recording& work, bool stateRestored) noexcept {
    if (work.pair && (work.colorEyes != 2 || !stateRestored)) {
        ReportStereoPasses(work, lastReportedScene, stateRestored);
        if (FirstReport(Stage::StereoColors)) {
            char message[146]{};
            std::snprintf(message, sizeof(message),
                          "Katana paired draw incomplete: right=%u viewMask=%u applyMask=%u colorEyes=%u restored=%u.",
                          static_cast<unsigned>(work.slot == kKatanaStereoRightSlot), work.viewEyes, work.applyEyes,
                          work.colorEyes, static_cast<unsigned>(stateRestored));
            Log(message);
        }
        ResetKatanaEyeCapture(work.pair->frameSerial);
    } else if (work.pair) {
        // The native World model draw gets this count from view+0x3a90.
        // Use its overflow convention and report only after both eye draws.
        const auto worldEntries = [](const std::byte* view) {
            const auto count = Read<std::int32_t>(view, 0x3a9c);
            return count >= 0 ? static_cast<std::uint32_t>(count) :
                                std::min(static_cast<std::uint32_t>(~count), Read<std::uint32_t>(view, 0x3a98));
        };
        const auto terrain = [](const std::byte* view) {
            return static_cast<unsigned>(Read<const void*>(view, 0x3ce0) != nullptr) |
                   (static_cast<unsigned>(Read<const void*>(view, 0x3d18) != nullptr) << 1) |
                   (static_cast<unsigned>(Read<const void*>(view, 0x3d20) != nullptr) << 2);
        };
        const auto* left = work.pair->views[0];
        const auto* right = work.pair->views[1];
        const SceneRenderInputs inputs{
            work.scene.scene, Read<const void*>(left, kKatanaSkyResourceOffset),
            Read<const void*>(left, 0x23e0), Read<const void*>(left, 0x23e8),
        };
        ReportStereoPasses(work, inputs, stateRestored);
        if (inputs != lastReportedScene) {
            lastReportedScene = inputs;
            const auto skyInputs = [](const void* view) {
                const auto* environment = Read<const void*>(view, 0x3cf0);
                if (!environment) {
                    return 0u;
                }
                return static_cast<unsigned>(Read<const void*>(environment, 0x80) != nullptr) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x88) != nullptr) << 1) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x90) != nullptr) << 2) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b40) != nullptr) << 3) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b28) != nullptr) << 4) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b38) != nullptr) << 5);
            };
            const auto* leftEnvironment = Read<const void*>(left, 0x3cf0);
            const auto* rightEnvironment = Read<const void*>(right, 0x3cf0);
            const bool sharedHistory = leftEnvironment && rightEnvironment &&
                Read<const void*>(leftEnvironment, 0x1b28) &&
                Read<const void*>(leftEnvironment, 0x1b28) == Read<const void*>(rightEnvironment, 0x1b28);
            const auto rev = ++sceneRevision;
            char message[256]{};
            std::snprintf(message, sizeof(message),
                          "Katana NatureSky scene=%u inputs=%#x/%#x called=%#x eyeOptics=%#x rayOptics=%#x "
                          "domeOptics=%#x prepasses=%u/%u composite=%#x sharedHistory=%u.",
                          rev, skyInputs(left), skyInputs(right), work.skyCallEyes, work.skyProjectionEyes,
                          (work.skyRayOpticsEyes | (work.skyRayOpticsEyes >> 2)) & 3u, work.skyDomeOpticsEyes,
                          work.skyResults[0], work.skyResults[1],
                          work.skyCompositeEyes, static_cast<unsigned>(sharedHistory));
            Log(message);
            const auto lightCount = [](const std::byte* view, std::size_t listOffset) {
                const auto* list = Read<const void*>(view, listOffset);
                return list ? Read<std::uint32_t>(list, 0xf4) : 0u;
            };
            std::snprintf(message, sizeof(message),
                          "Katana stereo scene=%u parity (L/R): entries=%u/%u shadowType=%u/%u shadowGroup=%u/%u "
                          "terrain=%#x/%#x subMask=%#x/%#x skyLight=%u/%u hdriFog=%#x/%#x pt=%u/%u spot=%u/%u.",
                          rev, worldEntries(left), worldEntries(right),
                          Read<std::uint32_t>(left, 0xe10), Read<std::uint32_t>(right, 0xe10),
                          Read<std::uint32_t>(left, 0xdcc), Read<std::uint32_t>(right, 0xdcc),
                          terrain(left), terrain(right),
                          ViewSubsystemMask(left), ViewSubsystemMask(right),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(left, kSkyLight))),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(right, kSkyLight))),
                          Read<std::uint32_t>(left, 0x3a7c), Read<std::uint32_t>(right, 0x3a7c),
                          lightCount(left, 0x3c78), lightCount(right, 0x3c78),
                          lightCount(left, 0x3c80), lightCount(right, 0x3c80));
            Log(message);
        }
        if ((work.dlssViewports[0] || work.dlssViewports[1]) && FirstReport(Stage::DlssViewports)) {
            char message[132]{};
            std::snprintf(message, sizeof(message), "Katana DLSS evaluation viewport left=%u right=%u.",
                          work.dlssViewports[0].value_or(UINT32_MAX), work.dlssViewports[1].value_or(UINT32_MAX));
            Log(message);
        }
        if (FirstReport(Stage::SceneLighting)) {
            constexpr std::size_t hdriMask = 0x3a7c;
            char message[168]{};
            std::snprintf(message, sizeof(message),
                          "Katana stereo lighting (left/right): sky light=%u/%u camera HDRI mask=%#x/%#x atmosphere=%u/%u.",
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(left, kSkyLight))),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(right, kSkyLight))),
                          Read<std::uint32_t>(left, hdriMask), Read<std::uint32_t>(right, hdriMask),
                          static_cast<unsigned>(Read<const void*>(left, kKatanaSkyResourceOffset) != nullptr),
                          static_cast<unsigned>(Read<const void*>(right, kKatanaSkyResourceOffset) != nullptr));
            Log(message);
        }
        const auto leftTerrain = terrain(left);
        const auto rightTerrain = terrain(right);
        if (leftTerrain && FirstReport((leftTerrain & rightTerrain) == leftTerrain ?
                                       Stage::StereoWorldBindingsReady : Stage::StereoWorldBindingsMissing)) {
            char message[176]{};
            std::snprintf(message, sizeof(message),
                          "Katana stereo world bindings (left/right): entries=%u/%u terrain=%#x/%#x environment=%u/%u.",
                          worldEntries(left), worldEntries(right), leftTerrain, rightTerrain,
                          static_cast<unsigned>(Read<const void*>(left, 0x3cf0) != nullptr),
                          static_cast<unsigned>(Read<const void*>(right, 0x3cf0) != nullptr));
            Log(message);
        }
    }
}

}  // namespace dwvr::stock_stereo_detail

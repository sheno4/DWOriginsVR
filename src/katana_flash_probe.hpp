#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <cstdint>

namespace dwvr {

struct KatanaNativeViewPair;

enum class FlashProbeStage : std::uint8_t {
    P0a_PostSky = 0,
    P0b_PreEndScene = 1,
    P0_PreDlss = 2,
    P1_DlssOut = 3,
    P2_Ea2Pre = 4,
    P3_Ea2Post = 5,
    P4_PostLensScene = 6,
    P5_PostLensRt = 7,
    P5b_PostApplyRt = 8,
    P6_PreHdr3Eye = 9,
    P7_HudBlack = 10,
    P7_HudGray = 11,
    Count = 12,
};

struct FlashProbeEyeCpu {
    std::uint32_t eye{};
    std::uint32_t slot{};
    const void* scene{};
    const void* package{};
    std::int32_t checkSkip780{};
    std::uint8_t sceneClearState{};   // 0=none, 1=native, 2=fallback, 3=skipped
    std::uint8_t directOccCleared{};  // 0=none, 1=cleared, 2=blocked
    std::uint8_t viewAccepted{};
    std::uint8_t applyEntered{};
    std::uint8_t lensEntered{};
    std::uint8_t lensRet{};
    std::uint8_t applyExecuted{};
    std::uint8_t apply4D50{};
    std::uint8_t applyFlag80{};
    std::uint32_t applyFirstExecParam{};
    std::uint32_t applyArg0C{};
    std::uint32_t lensMode{};
    std::uint8_t nativeFirstExec{};
    std::uint8_t forcedFirstExec{};
    std::uint8_t ea2Action{};  // 0=native, 1=usePrimary, 2=bypassOwnUav
    std::uint32_t skyResult{};
    std::int32_t cloudPhase{-1};
    std::uint32_t worldEntries{};
    float applyDeltaTime{};
    float primaryLum{};
    float primaryExpScale{};
    float applyExpMult{};
    float toneMapScale{};
    float applyExpDiv88{};
    float userExpScale{};
    const void* preDlssTex{};
    const void* dlssOutTex{};
    const void* ea2TexPre{};
    const void* ea2TexPost{};
    const void* hdrLutTex{};
    const void* ldrLutTex{};
    const void* postApplySurface{};
};

bool InstallKatanaFlashProbe(HMODULE game) noexcept;

bool BeginKatanaFlashProbeFrame(const KatanaNativeViewPair& pair, std::uint64_t monoSkipped) noexcept;
bool IsKatanaFlashProbeFrameActive(std::uint64_t frameSerial) noexcept;
void ExpectKatanaFlashProbeEyeCapture(std::uint64_t frameSerial, std::uint32_t eye) noexcept;
void EndKatanaFlashProbeRecording(std::uint64_t frameSerial) noexcept;

void MarkKatanaFlashProbeBoundColor(std::uint64_t frameSerial, std::uint32_t eye,
                                    FlashProbeStage stage, void* writer,
                                    const void* expectedSurface) noexcept;
void MarkKatanaFlashProbeTexture(std::uint64_t frameSerial, std::uint32_t eye,
                                 FlashProbeStage stage, void* writer,
                                 const void* texture, bool is2x1) noexcept;

void RecordKatanaFlashProbeDirectCopy(std::uint64_t frameSerial, std::uint32_t eye,
                                      FlashProbeStage stage, ID3D12GraphicsCommandList* list,
                                      ID3D12Resource* resource, D3D12_RESOURCE_STATES currentState,
                                      ID3D12Device* device) noexcept;

void RecordKatanaFlashProbeDlssReset(std::uint32_t eye, bool nativeReset, bool finalReset) noexcept;
void RecordKatanaFlashProbeDlssEval(std::uint32_t eye, std::uint32_t viewportId,
                                    std::uint32_t tagW, std::uint32_t tagH) noexcept;

void CommitKatanaFlashProbeCpu(std::uint64_t frameSerial, const FlashProbeEyeCpu& cpu) noexcept;

void ConfirmKatanaFlashProbe(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept;
void DrainKatanaFlashProbe() noexcept;

}  // namespace dwvr

#pragma once

#include <Windows.h>

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
#include <d3d12.h>
#endif

namespace dwvr {

bool InstallKatanaPresentSource(HMODULE game) noexcept;

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
using KatanaSubmissionObserver = void (*)(ID3D12CommandQueue*, ID3D12CommandList*) noexcept;
void SetKatanaSubmissionObserver(KatanaSubmissionObserver observer) noexcept;
#endif

}

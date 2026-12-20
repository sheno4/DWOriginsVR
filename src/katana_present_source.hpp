#pragma once

#include <Windows.h>
#include <d3d12.h>

namespace dwvr {

bool InstallKatanaPresentSource(HMODULE game) noexcept;

using KatanaSubmissionObserver = void (*)(ID3D12CommandQueue*, ID3D12CommandList*) noexcept;
void SetKatanaSubmissionObserver(KatanaSubmissionObserver observer) noexcept;

}

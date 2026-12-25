param(
    [string]$GameDir = '',
    [switch]$Deploy,
    [switch]$SyncDocs
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $repoRoot

function Find-FirstExisting([string[]]$Candidates) {
    foreach ($c in $Candidates) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    return $null
}

# 1. Locate Python (prefer global py/python)
$pythonExe = $null
$pythonArgsPrefix = @()
if (Get-Command py -ErrorAction SilentlyContinue) {
    $pythonExe = (Get-Command py).Source
    $pythonArgsPrefix = @('-3')
} elseif (Get-Command python -ErrorAction SilentlyContinue) {
    $cand = (Get-Command python).Source
    if ($cand -notmatch 'WindowsApps\\python\.exe$') { $pythonExe = $cand }
}
if (-not $pythonExe) {
    $pythonExe = Find-FirstExisting @(
        'C:\Program Files\Python315\python.exe',
        'C:\Program Files\Python314\python.exe',
        'C:\Program Files\Python313\python.exe',
        'C:\Program Files\Python312\python.exe'
    )
}
if (-not $pythonExe) { throw 'Python 3 executable not found.' }

# 2. Locate MSVC + Windows SDK + CMake/Ninja
$vcRoot = Find-FirstExisting @(
    'G:\UEVR-zh_CN\build\toolchain\msvc\VC\Tools\MSVC\14.53.36930'
)
if (-not $vcRoot) {
    $vcMatch = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*','G:\UEVR-zh_CN\build\toolchain\msvc\VC\Tools\MSVC\*' -Directory -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($vcMatch) { $vcRoot = $vcMatch.FullName }
}
if (-not $vcRoot) { throw 'MSVC toolchain directory not found.' }

$sdkRoot = Find-FirstExisting @(
    'G:\UEVR-zh_CN\build\toolchain\msvc\Windows Kits\10',
    'C:\Program Files (x86)\Windows Kits\10'
)
if (-not $sdkRoot) { throw 'Windows 10 SDK root not found.' }
$sdkVerDir = Get-ChildItem (Join-Path $sdkRoot 'Include') -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^10\.0\.' } | Sort-Object Name -Descending | Select-Object -First 1
if (-not $sdkVerDir) { throw "No 10.0.* Windows SDK version found under $sdkRoot\Include." }
$sdkVer = $sdkVerDir.Name

$vcBin = Join-Path $vcRoot 'bin\Hostx64\x64'
$sdkBin = Join-Path $sdkRoot "bin\$sdkVer\x64"
$dumpbin = Join-Path $vcBin 'dumpbin.exe'

$cmakeBins = @(
    'C:\Program Files\CMake\bin'
) + @(Get-ChildItem 'G:\UEVR-zh_CN\build\toolchain\cmake*\bin' -Directory -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -ExpandProperty FullName)

$extraBins = (@(
    $vcBin,
    $sdkBin,
    'G:\UEVR-zh_CN\build\toolchain\ninja'
) + $cmakeBins) | Where-Object { $_ -and (Test-Path $_) }
$env:PATH = ($extraBins -join ';') + ';' + $env:PATH
$env:INCLUDE = @(
    (Join-Path $vcRoot 'include'),
    (Join-Path $sdkRoot "Include\$sdkVer\ucrt"),
    (Join-Path $sdkRoot "Include\$sdkVer\um"),
    (Join-Path $sdkRoot "Include\$sdkVer\shared"),
    (Join-Path $sdkRoot "Include\$sdkVer\winrt"),
    (Join-Path $sdkRoot "Include\$sdkVer\cppwinrt")
) -join ';'
$env:LIB = @(
    (Join-Path $vcRoot 'lib\x64'),
    (Join-Path $sdkRoot "Lib\$sdkVer\ucrt\x64"),
    (Join-Path $sdkRoot "Lib\$sdkVer\um\x64")
) -join ';'

if (-not $GameDir) {
    $GameDir = Find-FirstExisting @(
        'S:\SteamLibrary\steamapps\common\DWORIGINS',
        'C:\Program Files (x86)\Steam\steamapps\common\DWORIGINS'
    )
}
$gameExe = if ($GameDir) { Join-Path $GameDir 'DWORIGINS.exe' } else { $null }

Write-Output "=== DWOriginsVR Verify Build ($repoRoot) ==="
Write-Output "Python : $pythonExe"
Write-Output "MSVC   : $vcRoot"
Write-Output "WinSDK : $sdkRoot ($sdkVer)"

# 3. Build Release plugin
Write-Output '--- [1/5] Building Release DWOriginsVR.asi ---'
if (-not (Test-Path (Join-Path $repoRoot 'build\native-stereo\build.ninja'))) {
    cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
cmake --build build/native-stereo
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 4. Build & run all CTest unit tests
Write-Output '--- [2/5] Building & Running Unit Tests ---'
if (-not (Test-Path (Join-Path $repoRoot 'build\tests\build.ninja'))) {
    $openxrInc = Find-FirstExisting @(
        (Join-Path $repoRoot 'build\pinned\openxr\include'),
        (Join-Path $repoRoot 'build\native-stereo\_deps\openxr-src\include'),
        'G:\DWOriginsVR-agy\build\pinned\openxr\include',
        'G:\DWOriginsVR\build\pinned\openxr\include'
    )
    $cmakeTestArgs = @('-S', 'tests', '-B', 'build/tests', '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release')
    if ($openxrInc) {
        $cmakeTestArgs += ("-DOPENXR_INCLUDE_DIR=" + ($openxrInc -replace '\\', '/'))
    }
    & cmake @cmakeTestArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
cmake --build build/tests
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
ctest --test-dir build/tests --output-on-failure
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 5. Static hook safety audit against DWORIGINS.exe
Write-Output '--- [3/5] Running Static Hook Safety Audit ---'
if ($gameExe -and (Test-Path $gameExe) -and (Test-Path $dumpbin)) {
    & $pythonExe @pythonArgsPrefix tools/audit_stereo_hooks.py $gameExe $dumpbin
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Output 'SKIP: DWORIGINS.exe or dumpbin.exe not found.'
}

# 6. Sync / verify RE catalog & companion docs
if ($SyncDocs) {
    Write-Output '--- [4/5] Syncing RE Catalog & Companion Docs ---'
    & $pythonExe @pythonArgsPrefix tools/sync_re_catalog.py --sync
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Output '--- [4/5] Checking RE Catalog & Companion Docs ---'
}
& $pythonExe @pythonArgsPrefix tools/sync_re_catalog.py --check
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 7. Print SHA-256 and optionally deploy
$asiSrc = Join-Path $repoRoot 'build\native-stereo\DWOriginsVR.asi'
$srcHash = (Get-FileHash $asiSrc -Algorithm SHA256).Hash
Write-Output "--- [5/5] Artifact Ready: $asiSrc ---"
Write-Output "SHA256=$srcHash"

if ($Deploy) {
    if (-not $GameDir) { throw 'Cannot deploy: -GameDir not found.' }
    $proc = Get-Process -Name 'DWORIGINS' -ErrorAction SilentlyContinue
    if ($proc) {
        Write-Warning ("Cannot deploy: DWORIGINS.exe is still running (PID " + ($proc.Id -join ',') + '). Close the game first.')
        exit 2
    }
    $asiDst = Join-Path $GameDir 'DWOriginsVR.asi'
    Copy-Item -Path $asiSrc -Destination $asiDst -Force
    $dstHash = (Get-FileHash $asiDst -Algorithm SHA256).Hash
    if ($dstHash -ne $srcHash) {
        throw "Deploy SHA-256 mismatch: src=$srcHash dst=$dstHash"
    }
    Write-Output "DEPLOYED OK -> $asiDst ($dstHash)"
}

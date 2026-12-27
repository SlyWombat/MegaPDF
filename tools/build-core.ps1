# Builds the shared engine core as megapdf_core.dll for win-x64 or win-arm64 (#38,
# ADR-003, #288).
#
#     tools\build-core.ps1               # -> core\build\win-x64\Release\megapdf_core.dll
#     tools\build-core.ps1 -Arch arm64   # -> core\build\win-arm64\Release\megapdf_core.dll
#
# arm64 on an x64 machine cross-compiles, and needs the Build Tools' "MSVC v143 - VS
# 2022 C++ ARM64/ARM64EC build tools" component; the GitHub windows-latest image has it.
#
# MegaPDF.Core.csproj runs this itself when the DLL is missing or older than
# core\*.cpp, so `dotnet build` is normally all anyone types. Needs MSVC and the
# Windows SDK (Visual Studio Build Tools 2022 or later, with the C++ workload) and
# CMake. CMake is looked for on PATH first, then in every Visual Studio install
# vswhere reports, newest first (#855), then in fixed fallback paths. CMake
# generates the pdfium import library from libs\pdfium\win-<arch>\pdfium.dll's
# export table.
param(
    [ValidateSet('x64', 'arm64')]
    [string]$Arch = 'x64'
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot

$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    # Any Visual Studio version, Build Tools included (VS 18 / 2026 on davebook-5).
    # Not just -latest: the newest install may lack the CMake component (#855).
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $roots = try { & $vswhere -products * -sort -property installationPath 2>$null } catch { @() }
        $cmake = @($roots) |
            Where-Object { $_ } |
            ForEach-Object { Join-Path $_ 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' } |
            Where-Object { Test-Path $_ } | Select-Object -First 1
    }
}
if (-not $cmake) {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
        "${env:ProgramFiles}\CMake\bin\cmake.exe"
    )
    $cmake = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $cmake) {
    throw "CMake not found. Install Visual Studio Build Tools (2022 or later) with the 'Desktop development with C++' workload (it includes CMake), or CMake itself."
}
Write-Host "cmake: $cmake"

$src = Join-Path $repo 'core'
$build = Join-Path $repo "core\build\win-$Arch"
$platform = @{ x64 = 'x64'; arm64 = 'ARM64' }[$Arch]
& $cmake -S $src -B $build -A $platform -DCMAKE_BUILD_TYPE=Release | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
& $cmake --build $build --config Release | Out-Host
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }

$dll = Join-Path $build 'Release\megapdf_core.dll'
if (-not (Test-Path $dll)) { throw "build finished but $dll is missing" }
Write-Host "built $dll"

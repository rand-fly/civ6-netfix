param(
    [string]$ZigExe = "",
    [string]$OutDir = "$PSScriptRoot\dist"
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$srcs = @(
    "$PSScriptRoot\src\config.cpp",
    "$PSScriptRoot\src\hook_utils.cpp",
    "$PSScriptRoot\src\lan_fix.cpp",
    "$PSScriptRoot\src\star_topology.cpp",
    "$PSScriptRoot\src\steam_sdr.cpp",
    "$PSScriptRoot\src\session_diag.cpp",
    "$PSScriptRoot\src\ui_bridge.cpp",
    "$PSScriptRoot\src\dllmain.cpp"
)
$defFile = "$PSScriptRoot\src\bink2w64.def"
$outDll  = "$OutDir\bink2w64.dll"

if ($ZigExe -and (Test-Path $ZigExe)) {
    Write-Host "Building with Zig C++: $ZigExe"
    & $ZigExe c++ -target x86_64-windows-gnu -std=c++17 -O2 -shared -static `
        -fno-exceptions -fno-rtti -DWIN32_LEAN_AND_MEAN `
        @srcs $defFile `
        -o $outDll -lws2_32 -liphlpapi -lkernel32 -luser32
} elseif (Get-Command cl -ErrorAction SilentlyContinue) {
    Write-Host "Building with MSVC cl.exe"
    & cl /nologo /O2 /std:c++17 /MT /LD /D_WIN32_WINNT=0x0601 /DWIN32_LEAN_AND_MEAN `
        @srcs /Fe:$outDll /link /DEF:$defFile ws2_32.lib iphlpapi.lib kernel32.lib user32.lib
} elseif (Get-Command g++ -ErrorAction SilentlyContinue) {
    Write-Host "Building with MinGW g++"
    & g++ -std=c++17 -O2 -shared -static -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN `
        @srcs $defFile -o $outDll -lws2_32 -liphlpapi -lkernel32 -luser32
} else {
    throw "No C++ compiler found (pass -ZigExe <path\to\zig.exe>, or run inside Visual Studio x64 Native Tools / MinGW)."
}

if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

Copy-Item "$PSScriptRoot\civ6_netfix.ini" "$OutDir\civ6_netfix.ini" -Force
Write-Host "Build succeeded: $outDll"

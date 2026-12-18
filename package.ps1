param(
    [string]$Version = "v1.0"
)

$ErrorActionPreference = "Stop"

$root = $PSScriptRoot
$dllSrc = Join-Path $root "dist\bink2w64.dll"
$iniSrc = Join-Path $root "dist\civ6_netfix.ini"
$modSrc = Join-Path $root "mod\Civ6NetFix_UI"

if (-not (Test-Path $dllSrc)) { throw "Built bink2w64.dll not found: $dllSrc (run build.ps1 first)" }
if (-not (Test-Path $iniSrc)) { throw "civ6_netfix.ini not found: $iniSrc" }
if (-not (Test-Path $modSrc)) { throw "UI Mod folder not found: $modSrc" }

# Ensure install.ps1 and uninstall.ps1 have UTF-8 BOM so Windows PowerShell 5.1 renders Chinese cleanly
$utf8Bom = New-Object System.Text.UTF8Encoding($true)
foreach ($psFile in @("install.ps1", "uninstall.ps1")) {
    $full = Join-Path $root $psFile
    $text = [IO.File]::ReadAllText($full, [System.Text.Encoding]::UTF8)
    [IO.File]::WriteAllText($full, $text, $utf8Bom)
}

$releaseRoot = Join-Path $root "release"
$pkgName     = "Civ6NetFix_$Version"
$pkgDir      = Join-Path $releaseRoot $pkgName
$zipPath     = Join-Path $releaseRoot "$pkgName.zip"

if (Test-Path $pkgDir) {
    Get-ChildItem -Path $pkgDir -Force | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
}
if (Test-Path $zipPath) { Remove-Item $zipPath -Force }

New-Item -ItemType Directory -Force -Path (Join-Path $pkgDir "bin") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkgDir "mod\Civ6NetFix_UI") | Out-Null

Copy-Item $dllSrc (Join-Path $pkgDir "bin\bink2w64.dll") -Force
Copy-Item $iniSrc (Join-Path $pkgDir "bin\civ6_netfix.ini") -Force
Copy-Item (Join-Path $modSrc "*") (Join-Path $pkgDir "mod\Civ6NetFix_UI") -Recurse -Force

foreach ($f in @("Install_Civ6NetFix.bat", "Uninstall_Civ6NetFix.bat", "install.ps1", "uninstall.ps1", "README.md")) {
    Copy-Item (Join-Path $root $f) (Join-Path $pkgDir $f) -Force
}

Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($pkgDir, $zipPath, [System.IO.Compression.CompressionLevel]::Optimal, $true)

$zipInfo = Get-Item $zipPath
Write-Host ("Packaged release folder : {0}" -f $pkgDir) -ForegroundColor Green
Write-Host ("Packaged release zip    : {0} ({1:N0} bytes)" -f $zipInfo.FullName, $zipInfo.Length) -ForegroundColor Green

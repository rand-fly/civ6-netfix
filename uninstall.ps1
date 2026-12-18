param(
    [string]$GameDir = "",
    [switch]$KeepIni,
    [switch]$DryRun,
    [switch]$Silent
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

function Find-Civ6InstallDirs {
    $ci = [StringComparer]::OrdinalIgnoreCase
    $candidates = New-Object 'System.Collections.Generic.List[string]'
    $candSet    = New-Object 'System.Collections.Generic.HashSet[string]' ($ci)
    $steamRoots = New-Object 'System.Collections.Generic.List[string]'
    $steamSet   = New-Object 'System.Collections.Generic.HashSet[string]' ($ci)
    foreach ($regPath in @("HKLM:\SOFTWARE\WOW6432Node\Valve\Steam", "HKLM:\SOFTWARE\Valve\Steam", "HKCU:\Software\Valve\Steam")) {
        if (Test-Path $regPath) {
            $props = Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue
            foreach ($propName in @("InstallPath", "SteamPath")) {
                $val = $props.$propName
                if ($val -and (Test-Path $val)) {
                    $norm = [IO.Path]::GetFullPath(($val -replace "/", "\")).TrimEnd("\")
                    if ($steamSet.Add($norm)) { $steamRoots.Add($norm) }
                }
            }
        }
    }
    $libRoots = New-Object 'System.Collections.Generic.List[string]'
    $libSet   = New-Object 'System.Collections.Generic.HashSet[string]' ($ci)
    foreach ($sr in $steamRoots) {
        if ($libSet.Add($sr)) { $libRoots.Add($sr) }
        $vdf = [IO.Path]::Combine($sr, "steamapps\libraryfolders.vdf")
        if ([IO.File]::Exists($vdf)) {
            $content = Get-Content -Path $vdf -Raw -ErrorAction SilentlyContinue
            if ($content) {
                foreach ($m in [regex]::Matches($content, '"path"\s+"([^"]+)"')) {
                    $raw = ($m.Groups[1].Value -replace "\\\\", "\").TrimEnd("\")
                    if ($raw -and [IO.Directory]::Exists($raw)) {
                        $p = [IO.Path]::GetFullPath($raw).TrimEnd("\")
                        if ($libSet.Add($p)) { $libRoots.Add($p) }
                    }
                }
            }
        }
    }
    foreach ($lr in $libRoots) {
        $dir = [IO.Path]::GetFullPath([IO.Path]::Combine($lr, "steamapps\common\Sid Meier's Civilization VI")).TrimEnd("\")
        $binCheck = [IO.Path]::Combine($dir, "Base\Binaries\Win64Steam")
        if ([IO.Directory]::Exists($binCheck) -and $candSet.Add($dir)) {
            $candidates.Add($dir)
        }
    }
    foreach ($fallback in @(
        "C:\Program Files (x86)\Steam\steamapps\common\Sid Meier's Civilization VI",
        "D:\SteamLibrary\steamapps\common\Sid Meier's Civilization VI",
        "E:\SteamLibrary\steamapps\common\Sid Meier's Civilization VI",
        "F:\SteamLibrary\steamapps\common\Sid Meier's Civilization VI"
    )) {
        $binCheck = [IO.Path]::Combine($fallback, "Base\Binaries\Win64Steam")
        if ([IO.Directory]::Exists($binCheck) -and $candSet.Add($fallback)) {
            $candidates.Add($fallback)
        }
    }
    return ,$candidates.ToArray()
}

Write-Host "============================================================" -ForegroundColor Cyan
Write-Host "  Civ6 NetFix 卸载程序 (100% 还原原版)" -ForegroundColor Cyan
Write-Host "============================================================" -ForegroundColor Cyan

if (-not $DryRun) {
    $running = Get-Process -Name "CivilizationVI", "CivilizationVI_DX12" -ErrorAction SilentlyContinue
    if ($running) {
        throw "检测到《文明 6》正在运行！请先完全关闭游戏后再卸载。"
    }
}

$targets = @()
if ($GameDir) {
    $targets = @($GameDir)
} else {
    $targets = Find-Civ6InstallDirs
}

$filesToRemove = @("version.dll", "civ6_netfix.log", "civ6_desync.log")
if (-not $KeepIni) { $filesToRemove += "civ6_netfix.ini" }

foreach ($dir in $targets) {
    $binDir = [IO.Path]::Combine($dir, "Base\Binaries\Win64Steam")
    if (-not [IO.Directory]::Exists($binDir)) { continue }

    $binkProxy = [IO.Path]::Combine($binDir, "bink2w64.dll")
    $binkOrig  = [IO.Path]::Combine($binDir, "bink2w64_orig.dll")
    if ([IO.File]::Exists($binkOrig)) {
        if ($DryRun) {
            Write-Host "[DryRun] 将还原 $binkOrig -> $binkProxy" -ForegroundColor DarkCyan
        } else {
            if ([IO.File]::Exists($binkProxy)) { Remove-Item -Path $binkProxy -Force }
            Move-Item -Path $binkOrig -Destination $binkProxy -Force
            Write-Host "[OK] 已 100% 还原原版: $binkProxy" -ForegroundColor Green
        }
    }

    foreach ($f in $filesToRemove) {
        $p = [IO.Path]::Combine($binDir, $f)
        if ([IO.File]::Exists($p)) {
            if ($DryRun) {
                Write-Host "[DryRun] 将删除 $p" -ForegroundColor DarkCyan
            } else {
                Remove-Item -Path $p -Force
                Write-Host "[OK] 已删除: $p" -ForegroundColor Green
            }
        }
    }
}

$modRoots = New-Object 'System.Collections.Generic.List[string]'
foreach ($modName in @("Civ6NetFix_UI", "Civ6NetFix_DirectIP")) {
    if ($env:LOCALAPPDATA) {
        $modRoots.Add([IO.Path]::Combine($env:LOCALAPPDATA, "Firaxis Games\Sid Meier's Civilization VI\Mods\$modName"))
    }
    $myDocs = [Environment]::GetFolderPath("MyDocuments")
    if (-not [string]::IsNullOrEmpty($myDocs)) {
        $mg = [IO.Path]::Combine($myDocs, "My Games\Sid Meier's Civilization VI\Mods\$modName")
        if (-not $modRoots.Contains($mg)) { $modRoots.Add($mg) }
    }
}
foreach ($m in $modRoots) {
    if (Test-Path $m) {
        if ($DryRun) {
            Write-Host "[DryRun] 将删除 Mod 目录 $m" -ForegroundColor DarkCyan
        } else {
            Remove-Item -Path $m -Recurse -Force
            Write-Host "[OK] 已移除 UI Mod: $m" -ForegroundColor Green
        }
    }
}

Write-Host ""
Write-Host "卸载完成，游戏已 100% 恢复原版状态。" -ForegroundColor Green

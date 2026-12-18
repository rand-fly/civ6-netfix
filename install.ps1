param(
    [ValidateSet("", "Full", "DllOnly", "ModOnly")]
    [string]$Mode = "",
    [string]$GameDir = "",
    [ValidateSet("", "1", "0")]
    [string]$EnableSteamSDR = "",
    [switch]$ForceOverwriteIni,
    [switch]$DryRun,
    [switch]$Silent
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

function Write-Title($text) {
    Write-Host ""
    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host "  $text" -ForegroundColor Cyan
    Write-Host "============================================================" -ForegroundColor Cyan
}

function Find-Civ6InstallDirs {
    $ci = [StringComparer]::OrdinalIgnoreCase
    $candidates = New-Object 'System.Collections.Generic.List[string]'
    $candSet    = New-Object 'System.Collections.Generic.HashSet[string]' ($ci)
    $steamRoots = New-Object 'System.Collections.Generic.List[string]'
    $steamSet   = New-Object 'System.Collections.Generic.HashSet[string]' ($ci)

    # Check HKLM first so Windows canonical casing (C:\Program Files (x86)\Steam) is preferred over HKCU lowercase
    foreach ($regPath in @(
        "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam",
        "HKLM:\SOFTWARE\Valve\Steam",
        "HKCU:\Software\Valve\Steam"
    )) {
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
                $matches = [regex]::Matches($content, '"path"\s+"([^"]+)"')
                foreach ($m in $matches) {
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

function Find-Civ6ModsDirs {
    $dirs = New-Object System.Collections.Generic.List[string]
    $localApp = if ($env:LOCALAPPDATA) { [IO.Path]::Combine($env:LOCALAPPDATA, "Firaxis Games\Sid Meier's Civilization VI") } else { "" }
    $myDocs   = [Environment]::GetFolderPath("MyDocuments")
    $myGames  = if (-not [string]::IsNullOrEmpty($myDocs)) { [IO.Path]::Combine($myDocs, "My Games\Sid Meier's Civilization VI") } else { "" }

    if ($localApp -and [IO.Directory]::Exists($localApp)) { $dirs.Add([IO.Path]::Combine($localApp, "Mods")) }
    if ($myGames -and [IO.Directory]::Exists($myGames) -and ($myGames -ne $localApp)) { $dirs.Add([IO.Path]::Combine($myGames, "Mods")) }
    if ($dirs.Count -eq 0 -and $localApp) { $dirs.Add([IO.Path]::Combine($localApp, "Mods")) }
    return ,$dirs.ToArray()
}

function Test-DirectoryWritable($dirPath) {
    try {
        $probe = Join-Path $dirPath (".netfix_write_test_" + [Guid]::NewGuid().ToString("N"))
        [IO.File]::WriteAllText($probe, "ok")
        Remove-Item $probe -Force -ErrorAction SilentlyContinue
        return $true
    } catch {
        return $false
    }
}

function Resolve-SourcePaths {
    $binCandidates = @(
        (Join-Path $PSScriptRoot "bin\bink2w64.dll"),
        (Join-Path $PSScriptRoot "dist\bink2w64.dll"),
        (Join-Path $PSScriptRoot "bink2w64.dll")
    )
    $dllSrc = $binCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

    $iniCandidates = @(
        (Join-Path $PSScriptRoot "bin\civ6_netfix.ini"),
        (Join-Path $PSScriptRoot "dist\civ6_netfix.ini"),
        (Join-Path $PSScriptRoot "civ6_netfix.ini")
    )
    $iniSrc = $iniCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

    $modSrc = Join-Path $PSScriptRoot "mod\Civ6NetFix_UI"
    if (-not (Test-Path $modSrc)) { $modSrc = $null }

    return @{ Dll = $dllSrc; Ini = $iniSrc; Mod = $modSrc }
}

Write-Title "Civ6 NetFix 统一安装程序 (DX11 / DX12 通用)"

$src = Resolve-SourcePaths
if (-not $src.Dll -and -not $src.Mod) {
    throw "未找到安装文件 (bin\bink2w64.dll 或 mod\Civ6NetFix_UI)，请先完整解压压缩包再运行。"
}

# 1. Select install mode
if (-not $Mode) {
    if ($Silent) {
        $Mode = "Full"
    } else {
        Write-Host "请选择安装模式：" -ForegroundColor Yellow
        Write-Host "  [1] 完整安装：bink2w64.dll 核心网络补丁 + 游戏内实时诊断 UI Mod (推荐)"
        Write-Host "  [2] 仅安装 bink2w64.dll 核心补丁（不装 UI Mod，纯改底层网络）"
        Write-Host "  [3] 仅安装前端/局内 UI Mod（大厅防卡顿、进房细粒度报错、0ms 红灯告警）"
        $choice = Read-Host "输入数字并回车 [默认 1]"
        switch ($choice.Trim()) {
            "2" { $Mode = "DllOnly" }
            "3" { $Mode = "ModOnly" }
            default { $Mode = "Full" }
        }
    }
}

$wantDll = ($Mode -eq "Full" -or $Mode -eq "DllOnly")
$wantMod = ($Mode -eq "Full" -or $Mode -eq "ModOnly")

# 2. Locate Civilization VI directory (only needed if installing DLL)
$binDir = $null
if ($wantDll) {
    if (-not $src.Dll) { throw "缺少 bink2w64.dll，无法执行 DLL 安装。" }

    if (-not $GameDir) {
        $found = Find-Civ6InstallDirs
        if ($found.Length -eq 1) {
            $GameDir = $found[0]
            Write-Host "[自动识别] 文明 6 目录: $GameDir" -ForegroundColor Green
        } elseif ($found.Length -gt 1) {
            Write-Host "检测到多个文明 6 安装目录：" -ForegroundColor Yellow
            for ($i = 0; $i -lt $found.Length; $i++) {
                Write-Host ("  [{0}] {1}" -f ($i + 1), $found[$i])
            }
            if ($Silent) {
                $GameDir = $found[0]
            } else {
                $pick = Read-Host "请选择序号 [默认 1]"
                $idx = 0
                if ([int]::TryParse($pick, [ref]$idx) -and $idx -ge 1 -and $idx -le $found.Length) {
                    $GameDir = $found[$idx - 1]
                } else {
                    $GameDir = $found[0]
                }
            }
        } else {
            if ($Silent) { throw "未自动检测到文明 6 目录，请通过 -GameDir 参数指定路径。" }
            Write-Host "未自动检测到文明 6 安装目录。" -ForegroundColor Yellow
            $GameDir = (Read-Host "请粘贴 Sid Meier's Civilization VI 根目录路径").Trim('"')
        }
    }

    $binDir = Join-Path $GameDir "Base\Binaries\Win64Steam"
    if (-not (Test-Path $binDir)) {
        throw "目录无效，未找到 Base\Binaries\Win64Steam：$binDir"
    }

    # Check if Civilization VI is currently running
    if (-not $DryRun) {
        $running = Get-Process -Name "CivilizationVI", "CivilizationVI_DX12" -ErrorAction SilentlyContinue
        if ($running) {
            throw "检测到《文明 6》正在运行！请先完全关闭游戏后再重新运行安装程序。"
        }
    }

    # Auto-elevate with UAC if Steam folder requires administrator permission
    if (-not $DryRun -and -not (Test-DirectoryWritable $binDir)) {
        $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
        if (-not $isAdmin) {
            Write-Host "游戏目录需要管理员权限写入，正在请求 UAC 提权..." -ForegroundColor Yellow
            $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-Mode", $Mode, "-GameDir", "`"$GameDir`"")
            if ($EnableSteamSDR) { $argList += @("-EnableSteamSDR", $EnableSteamSDR) }
            if ($ForceOverwriteIni) { $argList += "-ForceOverwriteIni" }
            if ($Silent) { $argList += "-Silent" }
            Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait
            exit 0
        } else {
            throw "无法写入目标目录（请检查目录权限或杀软拦截）：$binDir"
        }
    }
}

# 3. Ask Steam SDR preference when installing fresh INI interactively
$iniDst = if ($binDir) { Join-Path $binDir "civ6_netfix.ini" } else { $null }
$isFreshIni = ($wantDll -and $iniDst -and ((-not (Test-Path $iniDst)) -or $ForceOverwriteIni))
if ($isFreshIni -and -not $EnableSteamSDR -and -not $Silent) {
    Write-Host ""
    Write-Host "Steam 互联网联机协议设置 (EnableSteamSDR)：" -ForegroundColor Yellow
    Write-Host "  [1] 开启 Valve SDR 现代中继（延迟更低更稳；要求同房联机好友都装本补丁）[默认]"
    Write-Host "  [0] 关闭 SDR（100% 兼容未装补丁的原版 Steam 玩家，仍保留星型/心跳/超时/大厅修复）"
    $sdrChoice = (Read-Host "请选择 [默认 1]").Trim()
    if ($sdrChoice -eq "0") { $EnableSteamSDR = "0" } else { $EnableSteamSDR = "1" }
}

# 4. Perform DLL installation (backup original bink2w64.dll -> bink2w64_orig.dll cleanly)
if ($wantDll) {
    $dllDst  = [IO.Path]::Combine($binDir, "bink2w64.dll")
    $origDst = [IO.Path]::Combine($binDir, "bink2w64_orig.dll")
    $oldVer  = [IO.Path]::Combine($binDir, "version.dll")

    if ($DryRun) {
        if (-not [IO.File]::Exists($origDst) -and [IO.File]::Exists($dllDst)) {
            Write-Host "[DryRun] 将备份原版 $dllDst -> $origDst" -ForegroundColor DarkCyan
        }
        Write-Host "[DryRun] 将复制 $($src.Dll) -> $dllDst" -ForegroundColor DarkCyan
        if ([IO.File]::Exists($oldVer)) {
            Write-Host "[DryRun] 将清理旧版代理 $oldVer" -ForegroundColor DarkCyan
        }
    } else {
        if (-not [IO.File]::Exists($origDst)) {
            if (-not [IO.File]::Exists($dllDst)) {
                throw "未找到原版 bink2w64.dll，无法安全备份：$dllDst"
            }
            # Safety guard: verify current bink2w64.dll is not already our proxy before backing it up
            $rawBytes = [IO.File]::ReadAllBytes($dllDst)
            $marker = [Text.Encoding]::ASCII.GetBytes("bink2w64_orig.")
            $isAlreadyProxy = $false
            for ($i = 0; $i -le ($rawBytes.Length - $marker.Length); $i++) {
                $m = $true
                for ($j = 0; $j -lt $marker.Length; $j++) {
                    if ($rawBytes[$i + $j] -ne $marker[$j]) { $m = $false; break }
                }
                if ($m) { $isAlreadyProxy = $true; break }
            }
            if ($isAlreadyProxy) {
                throw "当前 bink2w64.dll 已经是代理文件但缺少 bink2w64_orig.dll，请在 Steam 中【验证游戏文件完整性】还原原版 bink2w64.dll 后重试。"
            }
            Move-Item -Path $dllDst -Destination $origDst -Force
            Write-Host "[OK] 已备份原版视频库: $origDst" -ForegroundColor Green
        } else {
            Write-Host "[保留] 已存在原版备份: $origDst" -ForegroundColor Cyan
        }

        Copy-Item -Path $src.Dll -Destination $dllDst -Force
        Write-Host "[OK] 已安装核心补丁: $dllDst" -ForegroundColor Green

        if ([IO.File]::Exists($oldVer)) {
            Remove-Item -Path $oldVer -Force -ErrorAction SilentlyContinue
            Write-Host "[清理] 已移除旧版无效代理: $oldVer" -ForegroundColor Cyan
        }
    }

    if ($src.Ini) {
        if ($isFreshIni) {
            if ($DryRun) {
                $sdrPreview = if ($EnableSteamSDR) { $EnableSteamSDR } else { "1" }
                Write-Host "[DryRun] 将写入配置 $($src.Ini) -> $iniDst (EnableSteamSDR=$sdrPreview)" -ForegroundColor DarkCyan
            } else {
                $iniContent = Get-Content -Path $src.Ini -Raw -Encoding UTF8
                if ($EnableSteamSDR -eq "0") {
                    $iniContent = $iniContent -replace "(?m)^EnableSteamSDR=1\s*$", "EnableSteamSDR=0"
                } elseif ($EnableSteamSDR -eq "1") {
                    $iniContent = $iniContent -replace "(?m)^EnableSteamSDR=0\s*$", "EnableSteamSDR=1"
                }
                [IO.File]::WriteAllText($iniDst, $iniContent, [Text.UTF8Encoding]::new($false))
                Write-Host "[OK] 已生成配置文件: $iniDst" -ForegroundColor Green
            }
        } else {
            Write-Host "[保留] 检测到已有配置文件，已保留您的自定义设置: $iniDst" -ForegroundColor Cyan
        }
    }
}

# 5. Perform UI Mod installation (and auto-clean legacy Civ6NetFix_DirectIP folder to prevent duplicate Mod ID)
if ($wantMod) {
    if (-not $src.Mod) { throw "缺少 mod\Civ6NetFix_UI，无法执行 UI Mod 安装。" }
    $modsDirs = Find-Civ6ModsDirs
    foreach ($modsRoot in $modsDirs) {
        $legacyDst = [IO.Path]::Combine($modsRoot, "Civ6NetFix_DirectIP")
        $modDst    = [IO.Path]::Combine($modsRoot, "Civ6NetFix_UI")
        if ($DryRun) {
            if ([IO.Directory]::Exists($legacyDst)) {
                Write-Host "[DryRun] 将清理旧名称 Mod 目录: $legacyDst" -ForegroundColor DarkCyan
            }
            Write-Host "[DryRun] 将安装 UI Mod -> $modDst" -ForegroundColor DarkCyan
        } else {
            if ([IO.Directory]::Exists($legacyDst)) {
                Remove-Item -Path $legacyDst -Recurse -Force
                Write-Host "[清理] 已移除旧名称 Mod 目录: $legacyDst" -ForegroundColor Cyan
            }
            if ([IO.Directory]::Exists($modDst)) { Remove-Item -Path $modDst -Recurse -Force }
            New-Item -ItemType Directory -Force -Path $modDst | Out-Null
            Copy-Item -Path (Join-Path $src.Mod "*") -Destination $modDst -Recurse -Force
            Write-Host "[OK] 已安装 UI Mod: $modDst" -ForegroundColor Green
        }
    }
}

Write-Title "安装完成！"
if ($wantMod) {
    Write-Host "下一步提示：" -ForegroundColor Yellow
    Write-Host "  1. 启动《文明 6》（DX11 或 DX12 均可）；"
    Write-Host "  2. 进入【额外内容 → 模组】，勾选启用【Civ6 NetFix - 联机前端与局内实时诊断 UI】；"
    Write-Host "  3. 进入局域网或互联网大厅，点击右上角【直连 IP / 设置】或【NetFix 设置】即可使用；"
    Write-Host "  4. 准备房间与局内聊天框输入 /netfix、/log、/desync、/star on|off 可随时诊断（仅自己可见）。"
} elseif ($wantDll) {
    Write-Host "核心补丁已就绪，直接启动《文明 6》（DX11 / DX12）即可自动生效。" -ForegroundColor Green
    Write-Host "如需微调参数或开启落盘日志，可编辑: $iniDst"
}
Write-Host ""

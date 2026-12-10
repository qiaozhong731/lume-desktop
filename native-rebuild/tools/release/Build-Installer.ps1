#requires -Version 7
<#
.SYNOPSIS
  一键检查环境并生成 Lume 安装包（LumeSetup-*.exe）。
.EXAMPLE
  pwsh -File .\native-rebuild\tools\release\Build-Installer.ps1 -CheckOnly   # 只校验环境
  pwsh -File .\native-rebuild\tools\release\Build-Installer.ps1              # 校验并打包
#>
param(
    [string]$OutputDirectory = 'D:\LumeOut',
    [switch]$CheckOnly,
    # 默认允许未提交的改动（安装包会标注“含未提交改动”）；加此开关则要求工作区干净。
    [switch]$RequireCleanSource
)
$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$problems = [Collections.Generic.List[string]]::new()
function Ok([string]$text)   { Write-Host "[ OK ] $text" -ForegroundColor Green }
function Warn([string]$text) { Write-Host "[WARN] $text" -ForegroundColor Yellow }
function Fail([string]$text) { Write-Host "[FAIL] $text" -ForegroundColor Red; $script:problems.Add($text) }

Write-Host "仓库: $repoRoot"
Ok "PowerShell $($PSVersionTable.PSVersion)"

# --- Visual Studio 构建环境（vcvars64）---------------------------------
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vcvars = $null
if (Test-Path -LiteralPath $vswhere) {
    $installation = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($installation) {
        $candidate = Join-Path ($installation | Select-Object -First 1) 'VC\Auxiliary\Build\vcvars64.bat'
        if (Test-Path -LiteralPath $candidate) { $vcvars = $candidate }
    }
}
if ($vcvars) {
    foreach ($line in (cmd /c "`"$vcvars`" >nul 2>&1 && set")) {
        if ($line -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process') }
    }
    Ok "已载入 VS 编译环境: $vcvars"
} else {
    Fail '找不到带 C++ x64 工具的 Visual Studio / Build Tools（需要“使用 C++ 的桌面开发”）'
}
foreach ($tool in 'cl', 'cmake', 'ninja', 'git') {
    $found = Get-Command "$tool.exe" -ErrorAction SilentlyContinue
    if ($found) { Ok "$tool : $($found.Source)" } else { Fail "PATH 中找不到 $tool.exe" }
}
$cmakeExe = Get-Command cmake.exe -ErrorAction SilentlyContinue
if ($cmakeExe) {
    $cmakeVersion = [version](((& cmake --version | Select-Object -First 1) -replace '[^\d\.]', '').Trim())
    if ($cmakeVersion -ge [version]'3.25') { Ok "CMake $cmakeVersion" } else { Fail "CMake $cmakeVersion 低于 3.25" }
}
$cppwinrt = Get-ChildItem -Path (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include\*\cppwinrt\winrt\Windows.Graphics.Capture.h') -ErrorAction SilentlyContinue | Select-Object -First 1
if ($cppwinrt) { Ok "Windows SDK C++/WinRT: $($cppwinrt.FullName)" } else { Fail '找不到 Windows SDK 的 C++/WinRT 头文件（材质模块需要，请安装 Windows 10/11 SDK）' }

# --- Inno Setup / innounp -----------------------------------------------
$isccCandidates = @($env:LUME_ISCC,
    (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe'),
    (Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'),
    (Join-Path $env:ProgramFiles 'Inno Setup 6\ISCC.exe'),
    (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) }
if ($isccCandidates) { $env:LUME_ISCC = @($isccCandidates)[0]; Ok "Inno Setup: $env:LUME_ISCC" } else { Fail '找不到 Inno Setup 6 的 ISCC.exe（可用环境变量 LUME_ISCC 指定）' }
$winget = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet'
$innounpCandidates = @($env:LUME_INNOUNP,
    (Get-ChildItem -Path (Join-Path $winget 'Packages\*innounp*\innounp.exe') -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName),
    (Join-Path $winget 'Links\innounp.exe'),
    (Get-Command innounp.exe -ErrorAction SilentlyContinue).Source) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) }
if ($innounpCandidates) {
    $env:LUME_INNOUNP = @($innounpCandidates)[0]
    $innounpBanner = (& $env:LUME_INNOUNP 2>&1 | Where-Object { $_ -match 'innounp|Version' } | Select-Object -First 2) -join ' / '
    Ok "innounp: $env:LUME_INNOUNP  [$innounpBanner]"
} else { Fail '找不到 innounp.exe（可 winget install innounp，或用环境变量 LUME_INNOUNP 指定）' }

# --- 壁纸运行时（mpv）---------------------------------------------------
$runtime = Join-Path $repoRoot 'build-artifacts\native-rebuild\wallpaper-runtime'
$expected = @{
    'mpv.exe'            = '3EA89FE7A4284B25DFF3C72E1BDE83E27324C90CFC4A074FE679293D19EE7C85'
    'd3dcompiler_43.dll' = '4B074A3976399DC735484F5D43D04B519B7BDEE8AC719D9AB8ED6BD4E6BE0345'
}
foreach ($name in $expected.Keys) {
    $file = Join-Path $runtime $name
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { Fail "缺少 $file（从已安装的 Lume 的 wallpaper-runtime 目录复制）"; continue }
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $expected[$name]) { Ok "$name 哈希匹配" } else { Fail "$name 的 SHA-256 与打包脚本要求的不一致" }
}

# --- 源码状态 -----------------------------------------------------------
if (Get-Command git.exe -ErrorAction SilentlyContinue) {
    $dirty = & git -C $repoRoot status --porcelain
    if ($dirty) {
        if ($RequireCleanSource) { Fail '工作区有未提交改动（去掉 -RequireCleanSource 可忽略，或先 git commit）' }
        else { Warn "工作区有 $(@($dirty).Count) 项未提交改动，安装包会标注“含未提交改动”" }
    } else { Ok '工作区干净' }
}

Write-Host ''
if ($problems.Count) {
    Write-Host "环境校验未通过，共 $($problems.Count) 项问题，已停止。" -ForegroundColor Red
    exit 1
}
Write-Host '环境校验通过。' -ForegroundColor Green
if ($CheckOnly) { exit 0 }

# --- 编译并打包（package-original-pages.ps1 内部会 configure + build）------
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$package = @{
    IncludeWallpaperValidationRuntime = $true
    WallpaperValidationOnly           = $true
    VerificationMode                  = 'Quick'
    OutputDirectory                   = $OutputDirectory
}
if (-not $RequireCleanSource) { $package.AllowDirtySource = $true }
$started = Get-Date
try {
    & (Join-Path $repoRoot 'native-rebuild\tests\scripts\package-original-pages.ps1') @package
} catch {
    # 安装包已编译成功，只是 innounp 解不开（通常是 innounp 比 Inno Setup 旧）时：
    # 保留编译结果并明确标注“未经解包校验”，不假装校验通过。
    if ($_.Exception.Message -notmatch 'Installer extraction failed') { throw }
    $built = Get-ChildItem -Path (Join-Path $repoRoot 'build-artifacts\native-rebuild\package-original-pages') -Recurse -Filter 'LumeSetup-*.exe' -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTime -ge $started } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $built) { throw }
    Write-Host ''
    Write-Host '[WARN] innounp 无法解开该安装包，打包脚本的解包校验没有完成；安装包本身已编译成功。' -ForegroundColor Yellow
    Write-Host '       建议 winget upgrade JurgenRathlev.innounp 后重跑以获得完整校验。' -ForegroundColor Yellow
    Copy-Item -LiteralPath $built.FullName -Destination (Join-Path $OutputDirectory $built.Name) -Force
}

$installer = Get-ChildItem -Path $OutputDirectory -Filter 'LumeSetup-*.exe' -ErrorAction SilentlyContinue |
    Where-Object { $_.LastWriteTime -ge $started } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $installer) { throw "打包脚本结束，但 $OutputDirectory 里没有新生成的 LumeSetup-*.exe" }
Write-Host ''
Write-Host "安装包: $($installer.FullName)" -ForegroundColor Green
Write-Host "大小  : $([math]::Round($installer.Length / 1MB, 1)) MB"
Write-Host "SHA256: $((Get-FileHash -LiteralPath $installer.FullName -Algorithm SHA256).Hash)"

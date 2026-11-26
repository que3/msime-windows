# 本地测试安装流程的共用实现：编译 Server → 取官方已签名的 TSF DLL → 收集安装文件 →
# 本机自签名（只签 Server 侧）→ Inno Setup 打包 → 签安装包 → 启动安装程序。
#
# TSF DLL 不在本地编译：安装包带的是上游官方已签名的那两份（scripts\fetch-official-tsf.py 按
# scripts\official-tsf.lock.json 下载并核对），所以这里不需要 windows\ 的构建环境。
#
# 三个入口都是这个脚本的薄包装：
#   test.ps1          完整包（含词库），不含 PDB
#   test-light.ps1    轻量包（不含词库），不含 PDB
#   test-symbols.ps1  带 PDB，默认轻量，加 -Full 走完整包
#
# 编译是增量的：build-release 已有 CMake 缓存时不再重跑 configure
# （Visual Studio 生成器的 ZERO_CHECK 会在 CMakeLists.txt 变化时自己重新生成），并且只构建
# 打包用的目标，不构建那些打完包又被删掉的测试可执行文件。-Reconfigure 可强制重跑 configure。

[CmdletBinding()]
param(
    # 轻量包：跳过词库、辅助码、拼音表和出厂配置，只刷新 TSF、Server 和设置窗口图片资源。
    # 适用：只改了 TSF 或 Server，本机已有完整安装（词库已在
    # %LOCALAPPDATA%\metasequoiaime）。不要用轻量包做首次安装。
    [switch]$Light,
    # 把 PDB 打进安装包。PDB 有 ~140 MB，而真正的二进制只有 ~20 MB，Inno Setup 还要对它们做
    # 固实 LZMA2 压缩，所以默认不打包；只有需要在装好的机器上直接做崩溃分析时才加这个开关。
    [switch]$IncludeSymbols,
    # 强制重跑 CMake configure（改了 preset、换了工具链或怀疑缓存不对时用）。
    [switch]$Reconfigure,
    # 只构建安装包，不启动安装程序。仍会用本机测试证书签名（首次运行会创建证书并尝试写入
    # 本机受信任存储），所以只适合开发机，不要在 CI 或共享构建机上用。
    [switch]$NoInstall,
    # 安装包版本；默认从仓库根的 version.txt 派生 <版本>-local。
    [string]$TargetVersion
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# Every build step below uses its own Push-Location and absolute paths ($repoRoot / $PSScriptRoot),
# so the script never relies on the process cwd. Push/pop it here too, inside try/finally, so the
# caller's shell is left where it started instead of stranded in installer\ when the script exits.
Push-Location $PSScriptRoot
try {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $serverCompile = Join-Path $repoRoot 'server\scripts\lcompile-release.ps1'
    $fetchOfficialTsf = Join-Path $repoRoot 'scripts\fetch-official-tsf.py'

    if (-not $TargetVersion) {
        $versionFile = Join-Path $repoRoot 'version.txt'
        if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) {
            throw "缺少版本文件：$versionFile"
        }
        $baseVersion = (Get-Content -LiteralPath $versionFile -Raw).Trim()
        if (-not $baseVersion) {
            throw "版本文件为空：$versionFile"
        }
        $TargetVersion = "$baseVersion-local"
    }
    Write-Host "安装包版本：$TargetVersion"

    # The Server is a directory of this repository now, so a missing build entry is a broken
    # checkout rather than a neighbour nobody cloned. Skipping the build and packaging whatever
    # binaries happen to be lying around would produce an installer you then run on your own machine.
    if (-not (Test-Path -LiteralPath $serverCompile -PathType Leaf)) {
        throw "缺少组件构建入口：$serverCompile"
    }

    # 默认嵌入不带 uiAccess 的清单：本机测试证书不是 Windows 信任的签名，带 uiAccess 的 Server 起不来。
    Push-Location (Join-Path $repoRoot 'server')
    try { & $serverCompile -Reconfigure:$Reconfigure } finally { Pop-Location }

    # 官方已签名的 TSF DLL。幂等：输出目录已经与锁文件一致时直接返回，不联网。
    python $fetchOfficialTsf
    if ($LASTEXITCODE -ne 0) { throw "取官方已签名的 TSF DLL 失败（$LASTEXITCODE）" }

    # 轻量包不带任何数据文件，所以只有完整包需要准备数据。词格语言模型 sc.lm 不随包发布，
    # 这里不再生成它。
    if (-not $Light) {
        # 词库从本仓同级的 msime-dictionary 构建，不下载 Release。源数据提交和构建脚本
        # 都没变、工作区干净时直接跳过；有变化就整套重建（约 45 秒）。
        # 词库构建需要 pypinyin，首次运行时自动安装。
        python -m pip install -q pypinyin
        if ($LASTEXITCODE -ne 0) { throw "安装 pypinyin 依赖失败（$LASTEXITCODE）" }
        python (Join-Path $repoRoot 'scripts\build-dictionary.py') --if-stale
        if ($LASTEXITCODE -ne 0) { throw "从 msime-dictionary 构建词库失败（$LASTEXITCODE）" }
        # 神经整句模型：从 chinese-ime-lm Release 下载。幂等脚本，摘要对上时直接返回。
        & (Join-Path $repoRoot 'scripts\download-neural-model.ps1')
    }

    & (Join-Path $PSScriptRoot 'Prepare-PackageFiles.ps1') -Light:$Light -IncludeSymbols:$IncludeSymbols `
        -RepoRoot $repoRoot -TsfDirectory windows -ServerDirectory server -NoticesDirectory . `
        -TargetVersion $TargetVersion
    & (Join-Path $PSScriptRoot 'Sign-PackageBinaries-Local.ps1')
    & (Join-Path $PSScriptRoot 'Compile-Installer.ps1') -Light:$Light -TargetVersion $TargetVersion
    & (Join-Path $PSScriptRoot 'Sign-Installer-Local.ps1')
    if (-not $NoInstall) {
        & (Join-Path $PSScriptRoot 'Install.ps1')
    }
} finally {
    Pop-Location
}

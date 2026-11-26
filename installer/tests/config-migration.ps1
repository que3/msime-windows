$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# 升级时换数据目录，用户的 config.toml 要跟着搬到新目录，而且任何情况下都不能被出厂配置顶掉。
# 这里把 config_migration.iss 里的冲突检查、去重和失败判断编进一个探针安装器真跑一遍；探针只
# 往临时目录里写，不需要管理员权限，不碰注册表。

function Resolve-Iscc {
    $command = Get-Command 'ISCC.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($command) { return $command.Source }
    foreach ($version in @(7, 6)) {
        foreach ($root in @(${env:ProgramFiles(x86)}, $env:ProgramFiles, (Join-Path $env:LOCALAPPDATA 'Programs'))) {
            if (-not $root) { continue }
            $candidate = Join-Path $root "Inno Setup $version\ISCC.exe"
            if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
        }
    }
    throw '找不到 ISCC.exe'
}

function Get-FileDigest([string]$Path) {
    [Convert]::ToBase64String([IO.File]::ReadAllBytes($Path))
}

$root = Join-Path ([IO.Path]::GetTempPath()) ('msime-config-migration-' + [Guid]::NewGuid().ToString('N'))
$script = Join-Path $PSScriptRoot 'config-migration-probe.iss'
$binary = Join-Path $root 'config-migration-probe.exe'
New-Item -ItemType Directory -Force $root | Out-Null

try {
    & (Resolve-Iscc) "/O$root" $script | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $binary)) {
        throw 'Cannot compile config-migration probe'
    }

    # 用一个配置里肯定没有的标记行区分「用户的配置」和「出厂配置」。
    # SameDir：目标就是原目录（默认位置首次安装或原地升级）。
    # Previous / Target：安装前原目录、目标目录里 config.toml 的标记；空串表示没有这个文件。
    # Expected：安装后目标目录里应当是哪一份（factory 表示出厂配置）。
    # Fail：安装应当停止，两份配置保持原样，日志里有这段文字。
    # Lock：安装期间独占打开原目录的 config.toml，让迁移失败。
    $cases = @(
        @{ Name = 'fresh-default'; SameDir = $true; Previous = ''; Target = ''; Expected = 'factory' },
        @{ Name = 'fresh-moved'; SameDir = $false; Previous = ''; Target = ''; Expected = 'factory' },
        @{ Name = 'target-existing'; SameDir = $false; Previous = ''; Target = 'target'; Expected = 'target' },
        @{ Name = 'upgrade-moved'; SameDir = $false; Previous = 'previous'; Target = ''; Expected = 'previous' },
        @{ Name = 'upgrade-in-place'; SameDir = $true; Previous = 'previous'; Target = ''; Expected = 'previous' },
        @{ Name = 'migration-retry'; SameDir = $false; Previous = 'same'; Target = 'same'; Expected = 'same' },
        @{ Name = 'migration-conflict'; SameDir = $false; Previous = 'previous'; Target = 'target'; Fail = '目标数据目录已有 config.toml' },
        @{ Name = 'migration-locked'; SameDir = $false; Previous = 'previous'; Target = ''; Fail = '无法把用户配置'; Lock = $true }
    )

    foreach ($case in $cases) {
        $caseRoot = Join-Path $root $case.Name
        $previous = Join-Path $caseRoot 'previous'
        $target = if ($case.SameDir) { $previous } else { Join-Path $caseRoot 'target' }
        New-Item -ItemType Directory -Force $previous, $target | Out-Null
        $oldConfig = Join-Path $previous 'config.toml'
        $targetConfig = Join-Path $target 'config.toml'
        if ($case.Previous) {
            [IO.File]::WriteAllText($oldConfig, "[general]`nprobe_marker = `"$($case.Previous)`"`n")
        }
        if ($case.Target) {
            [IO.File]::WriteAllText($targetConfig, "[general]`nprobe_marker = `"$($case.Target)`"`n")
        }
        $app = Join-Path $caseRoot 'app'
        $installLog = Join-Path $caseRoot 'install.log'
        $before = @{}
        foreach ($path in @($oldConfig, $targetConfig)) {
            if (Test-Path -LiteralPath $path) { $before[$path] = Get-FileDigest $path }
        }

        $lock = $null
        if ($case.ContainsKey('Lock')) {
            $lock = [IO.File]::Open($oldConfig, 'Open', 'Read', 'None')
        }
        try {
            & $binary '/VERYSILENT' '/SUPPRESSMSGBOXES' '/NORESTART' "/DIR=$app" "/TARGET=$target" "/PREVIOUS=$previous" "/LOG=$installLog" | Out-Null
            $exitCode = $LASTEXITCODE
        }
        finally {
            if ($lock) { $lock.Dispose() }
        }

        if ($case.ContainsKey('Fail')) {
            if ($exitCode -eq 0) { throw "$($case.Name): setup did not stop" }
            foreach ($path in @($oldConfig, $targetConfig)) {
                $now = if (Test-Path -LiteralPath $path) { Get-FileDigest $path } else { $null }
                if ($now -ne $before[$path]) { throw "$($case.Name): $path changed" }
            }
            if (-not ([IO.File]::ReadAllText($installLog).Contains($case.Fail))) {
                throw "$($case.Name): log has no '$($case.Fail)'"
            }
            $global:LASTEXITCODE = 0
            continue
        }
        if ($exitCode -ne 0) { throw "$($case.Name): setup failed ($exitCode)" }
        if (-not $case.SameDir -and (Test-Path -LiteralPath $oldConfig)) {
            throw "$($case.Name): previous config was not moved"
        }
        $config = [IO.File]::ReadAllText($targetConfig)
        $marker = [regex]::Match($config, '(?m)^probe_marker = "([^"]*)"\r?$').Groups[1].Value
        if ($case.Expected -eq 'factory') {
            # 首次安装：装上的是出厂配置，中文注释没有被写坏。
            if ($marker) { throw "$($case.Name): expected the factory config, found marker [$marker]" }
            if ($config -notmatch '\[general\]' -or $config -notmatch '[一-鿿]') {
                throw "$($case.Name): fresh config is not the UTF-8 factory template"
            }
        }
        elseif ($marker -ne $case.Expected) {
            throw "$($case.Name): expected the $($case.Expected) config, found marker [$marker]"
        }
    }
    Write-Host "Config migration probe passed $($cases.Count) install scenarios"
}
finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}

[CmdletBinding()]
param(
    [string]$TargetVersion = '0.0.1',
    [string]$RepoRoot = (Split-Path -Parent $PSScriptRoot),
    # Component paths are relative to RepoRoot and default to the consolidated layout.
    # Historical or custom layouts remain available through explicit overrides; an absolute path
    # is used as it is, so inputs staged outside the repository need no copying.
    # TsfDirectory 现在只用来取输入法图标（image\msime.ico、image\profile-icons）。TSF DLL 本身
    # 不从这里的构建目录取，见 OfficialTsfDirectory。
    [string]$TsfDirectory = 'windows',
    [string]$ServerDirectory = 'server',
    # Server 的 Release 输出目录（含 EXE、同名 PDB 和 vcpkg 的 DLL）。缺省是
    # <ServerDirectory>\build-release\bin\Release；用仓库外的构建目录（比如路径很短的
    # out-of-tree 目录）时在这里指过去。
    [string]$ServerBinaryDirectory = '',
    # 官方已签名的 TSF DLL：scripts\fetch-official-tsf.py 的输出目录，里面是
    # 32\MetasequoiaImeTsf.dll 和 64\MetasequoiaImeTsf.dll。本 fork 没有公网受信任的签名证书，
    # 而反作弊与 Trusted Mode 宿主只加载带受信任签名的输入法 DLL，所以安装包原样带上游官方的
    # 那两份，不再从 windows\build*-release 取本地编译的 DLL，打包也就不需要本地 TSF 构建。
    [string]$OfficialTsfDirectory = 'official-tsf',
    # 钉住那两份 DLL 的锁文件。DLL 的 SHA256 与它不符时打包中止。
    [string]$OfficialTsfLock = 'scripts/official-tsf.lock.json',
    # 默认还要求两份 DLL 的 Authenticode 状态是 Valid、签名者是锁里记的那张证书。离线的机器建不起
    # 信任链时可以跳过这一项；摘要核对不受影响，摘要一致就说明签名字节原样保留。
    [switch]$SkipTsfSignatureCheck,
    [string]$HelpCodeDirectory = 'engine/helpcode',
    # U 模式的部件拆字反查表（decomposition.txt）随包发布到数据目录的 radical\ 下。
    [string]$RadicalDirectory = 'engine/radical',
    # Google 解码器的系统词典。仓库里有两份完全相同的副本：这一份是 engine/contracts/assets
    # 的清单声明的来源，server/assets/tables 下那份是跑测试时拷进数据目录的开发副本。打包
    # 取清单声明的那份，免得哪天两份不同步了装出来的和测出来的不是一个东西。
    [string]$PinyinModelDirectory = 'engine/googlepinyinime-rev/data',
    [string]$DictionaryDirectory = 'MetasequoiaImeDict',
    # 词格打分用的语言模型 sc.lm（~24 MB，几乎压不动）不随包发布：缺它时词格整句退回启发式打分。
    # 神经整句速度档模型（chinese-ime-lm 的 safetensors）从这个目录下发，是资源根下的
    # 只读文件。缺文件时引擎静默不出神经整句，但打包仍然必须带上，故这里断言存在。效果档模型
    # 不随包分发，由设置页按需下载到 <数据目录>\models\neural-desktop\。
    [string]$NeuralModelDirectory = 'neural-model',
    # THIRD_PARTY_NOTICES.txt used to sit next to the tip's sources. In the consolidated repository
    # the notice covers the whole product and lives at the root, one level above windows/, so where
    # to read it is no longer answered by where the tip is.
    [string]$NoticesDirectory = '.',
    [switch]$Light,
    # PDBs are ~140 MB against ~20 MB of actual binaries, and Inno Setup compresses them with solid
    # LZMA2, so staging them is what makes a local packaging run take minutes. Symbols are therefore
    # opt-in: the release job and test-symbols.ps1 pass this, everyday local runs do not. The
    # assertions above still require the build to have produced matching PDBs either way.
    [switch]$IncludeSymbols
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-PathExists {
    param([Parameter(Mandatory)][string]$LiteralPath, [Parameter(Mandatory)][string]$Description)
    if (-not (Test-Path -LiteralPath $LiteralPath)) {
        throw "$Description 不存在：$LiteralPath"
    }
}

function Copy-DirectoryContents {
    param([Parameter(Mandatory)][string]$Source, [Parameter(Mandatory)][string]$Destination)
    Assert-PathExists -LiteralPath $Source -Description '源目录'
    New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    Get-ChildItem -LiteralPath $Source -Force | Copy-Item -Destination $Destination -Recurse -Force
}

function Reset-Directory {
    param([Parameter(Mandatory)][string]$LiteralPath)
    if (Test-Path -LiteralPath $LiteralPath) {
        Remove-Item -LiteralPath $LiteralPath -Recurse -Force
    }
    New-Item -ItemType Directory -Path $LiteralPath -Force | Out-Null
}

# 组件目录既可以相对 RepoRoot，也可以是绝对路径（词库暂存区、仓库外的构建目录）。
# Join-Path 遇到两个都带盘符的路径会拼出一个不存在的路径，所以先分开处理。
function Resolve-ComponentPath {
    param([Parameter(Mandatory)][string]$Path)
    if ([IO.Path]::IsPathRooted($Path)) { return $Path }
    return Join-Path $RepoRoot $Path
}

# 核对官方 TSF DLL：摘要必须与锁文件一致，否则中止。返回 32 / 64 两个文件的完整路径。
function Get-VerifiedOfficialTsf {
    param(
        [Parameter(Mandatory)][string]$Directory,
        [Parameter(Mandatory)][string]$LockPath,
        [switch]$SkipSignatureCheck
    )
    $hint = '请先运行 python scripts\fetch-official-tsf.py（已有官方安装包时加 --installer <路径>）。'
    Assert-PathExists -LiteralPath $LockPath -Description '官方 TSF DLL 锁文件 official-tsf.lock.json'
    if (-not (Test-Path -LiteralPath $Directory -PathType Container)) {
        throw "官方 TSF DLL 目录不存在：$Directory。$hint"
    }
    $lock = Get-Content -LiteralPath $LockPath -Raw | ConvertFrom-Json
    $lockFiles = $lock.PSObject.Properties['files']
    $lockSigner = $lock.PSObject.Properties['signer']
    if (-not $lockFiles) {
        throw "官方 TSF DLL 锁文件没有 files 段：$LockPath"
    }
    $verified = @{}
    foreach ($architecture in @('32', '64')) {
        $entryName = "$architecture/MetasequoiaImeTsf.dll"
        $entry = $lockFiles.Value.PSObject.Properties[$entryName]
        if (-not $entry -or $entry.Value.sha256 -notmatch '^[0-9a-f]{64}$') {
            throw "官方 TSF DLL 锁文件缺少 $entryName 的 SHA256：$LockPath"
        }
        $path = Join-Path $Directory (Join-Path $architecture 'MetasequoiaImeTsf.dll')
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "缺少官方 TSF DLL：$path。$hint"
        }
        $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -ne $entry.Value.sha256) {
            throw "官方 TSF DLL 的 SHA256 与锁文件不符，拒绝打包：$path（期望 $($entry.Value.sha256)，实得 $actual）。$hint"
        }
        if (-not $SkipSignatureCheck) {
            # 带进安装包的必须是签名仍然有效的那一份：被重新签过名、或签名被剥掉的 DLL 摘要也会变，
            # 上面已经拦住；这里再确认本机确实把它认作受信任签名，并且签名者就是锁里记的那张证书。
            $signature = Get-AuthenticodeSignature -LiteralPath $path
            if ($signature.Status -ne 'Valid') {
                throw "官方 TSF DLL 的 Authenticode 状态是 $($signature.Status) 而不是 Valid：$path。离线机器建不起信任链时可加 -SkipTsfSignatureCheck（摘要仍会核对）。"
            }
            $expectedThumbprint = if ($lockSigner) { $lockSigner.Value.thumbprint } else { $null }
            if ($expectedThumbprint -and $signature.SignerCertificate.Thumbprint -ne $expectedThumbprint) {
                throw "官方 TSF DLL 的签名证书不是锁文件记录的那一张：$path（$($signature.SignerCertificate.Thumbprint)）"
            }
        }
        $verified[$architecture] = $path
    }
    return $verified
}

$serverRelease = if ($ServerBinaryDirectory) { Resolve-ComponentPath $ServerBinaryDirectory }
                 else { Join-Path (Resolve-ComponentPath $ServerDirectory) 'build-release\bin\Release' }
$dictionaryReplayRelease = Join-Path $serverRelease 'MetasequoiaImeDictionaryReplay.exe'
$dictionaryBuildRelease = Join-Path $serverRelease 'MetasequoiaImeDictionaryBuild.exe'
# 词库不以 SQLite 文件进包：pack-dictionary-source.py 导出成文本源，安装时由 MetasequoiaImeDictionaryBuild.exe 还原。
$dictionarySourceExporter = Join-Path $RepoRoot 'scripts\pack-dictionary-source.py'
$officialTsfRoot = Resolve-ComponentPath $OfficialTsfDirectory
$officialTsfLockPath = Resolve-ComponentPath $OfficialTsfLock
$serverRoot = Resolve-ComponentPath $ServerDirectory
$tsfRoot = Resolve-ComponentPath $TsfDirectory
$dictionaryRoot = Resolve-ComponentPath $DictionaryDirectory
$neuralModelRoot = Resolve-ComponentPath $NeuralModelDirectory
# 原生（Direct2D）设置窗口用到的图标与图片，按原相对路径装到数据目录的 assets\settings\。
$settingsAssets = Join-Path $serverRoot 'assets\settings'
$defaultSkinsSource = Join-Path $RepoRoot 'skins\default'
$bundledSkinsSource = Join-Path $RepoRoot 'skins'
$serverConfig = Join-Path $serverRoot 'assets\config\config.toml'
$factoryConfig = Join-Path $PSScriptRoot 'default_config\config.default.toml'
$pinyinTable = Join-Path $serverRoot 'assets\tables\pinyin.txt'
$pinyinModel = Join-Path (Resolve-ComponentPath $PinyinModelDirectory) 'dict_pinyin.dat'
$helpcodeSource = Join-Path (Resolve-ComponentPath $HelpCodeDirectory) 'helpcodes'
$radicalTable = Join-Path (Resolve-ComponentPath $RadicalDirectory) 'decomposition.txt'
$appIcon = Join-Path $serverRoot 'src\resource\MetasequoiaIME.ico'
# 输入法语言配置的图标，与 TSF DLL 里的 IDIS_METASEQUOIAIME 是同一个文件。安装器把它放到固定路径，
# DLL 注册时优先用它，免得图标路径随版本目录变化（见 msime_setup.iss）。
$tipIcon = Join-Path $tsfRoot 'image\msime.ico'
$profileIconsSource = Join-Path $tsfRoot 'image\profile-icons'
$thirdPartyNotices = Join-Path (Resolve-ComponentPath $NoticesDirectory) 'THIRD_PARTY_NOTICES.txt'
$license = Join-Path $RepoRoot 'LICENSE'
$dictionaryDb = Join-Path $dictionaryRoot 'out\msime.db'
$dictionaryManifest = Join-Path $dictionaryRoot 'out\dictionary-manifest.json'
$englishDb = Join-Path $dictionaryRoot 'out\english.db'
$othersDb = Join-Path $dictionaryRoot 'out\others.db'
$neuralModelKeyboard = Join-Path $neuralModelRoot 'sentence-model.safetensors'
$neuralModelNotice = Join-Path $neuralModelRoot 'NOTICE.md'

Assert-PathExists -LiteralPath $RepoRoot -Description '源码仓库根目录'
Assert-PathExists -LiteralPath $serverRelease -Description 'Server Release 输出目录'
Assert-PathExists -LiteralPath $dictionaryReplayRelease -Description '用户词库回放程序 Release EXE'
Assert-PathExists -LiteralPath $dictionaryBuildRelease -Description '词库还原程序 Release EXE'
# 摘要对不上就在这里停下，早于任何暂存目录被清空。
$officialTsf = Get-VerifiedOfficialTsf -Directory $officialTsfRoot -LockPath $officialTsfLockPath `
    -SkipSignatureCheck:$SkipTsfSignatureCheck
$serverExecutables = @(
    Get-ChildItem -LiteralPath $serverRelease -Recurse -File -Filter '*.exe' |
        Where-Object { $_.BaseName -notlike '*Tests' -and $_.BaseName -notlike 'test_*' }
)
$missingServerPdb = @(
    $serverExecutables |
        Where-Object {
            -not (Test-Path -LiteralPath (Join-Path $_.DirectoryName "$($_.BaseName).pdb"))
        } |
        ForEach-Object { Join-Path $_.DirectoryName "$($_.BaseName).pdb" }
)
if ($missingServerPdb.Count -gt 0) {
    throw "Server Release 缺少同名 PDB：$($missingServerPdb -join ', ')"
}
Assert-PathExists -LiteralPath $serverConfig -Description 'Server config.toml'
Assert-PathExists -LiteralPath $appIcon -Description '应用图标'
Assert-PathExists -LiteralPath $tipIcon -Description '输入法语言配置图标 msime.ico'
Assert-PathExists -LiteralPath $profileIconsSource -Description '可选输入法图标目录 image\profile-icons'
Assert-PathExists -LiteralPath $thirdPartyNotices -Description '第三方声明 THIRD_PARTY_NOTICES.txt'
Assert-PathExists -LiteralPath $license -Description '许可证 LICENSE'
Assert-PathExists -LiteralPath $settingsAssets -Description '设置窗口图片资源目录'
Assert-PathExists -LiteralPath $defaultSkinsSource -Description '内置皮肤设置清单 skins\default'

if (-not $Light) {
    Assert-PathExists -LiteralPath $factoryConfig -Description '出厂配置 default_config\config.default.toml'
    Assert-PathExists -LiteralPath $pinyinTable -Description '完整拼音音节表 pinyin.txt'
    Assert-PathExists -LiteralPath $pinyinModel -Description 'Google 解码器系统词典 dict_pinyin.dat'
    Assert-PathExists -LiteralPath $helpcodeSource -Description '辅助码目录'
    Assert-PathExists -LiteralPath $radicalTable -Description 'U 模式部件拆字表 decomposition.txt'
    Assert-PathExists -LiteralPath $dictionaryDb -Description '词库数据库 msime.db'
    Assert-PathExists -LiteralPath $englishDb -Description '英文词库数据库 english.db'
    python -c @"
import sqlite3, sys
cols = list(sqlite3.connect(sys.argv[1]).execute('PRAGMA table_info(english_words)'))
names = {row[1] for row in cols}
pk = [row[1] for row in cols if row[5] > 0]
if 'weight' not in names or pk != ['word', 'display']:
    raise SystemExit('english.db schema is stale; rebuild with weight and PRIMARY KEY(word, display)')
"@ $englishDb
    if ($LASTEXITCODE -ne 0) {
        throw "英文词库数据库 schema 检查失败：$englishDb"
    }
    Assert-PathExists -LiteralPath $othersDb -Description '杂项数据库 others.db'
    Assert-PathExists -LiteralPath $dictionarySourceExporter -Description '词库文本源导出脚本 pack-dictionary-source.py'
    Assert-PathExists -LiteralPath $neuralModelKeyboard -Description '神经整句模型 sentence-model.safetensors'
    Assert-PathExists -LiteralPath $neuralModelNotice -Description 'chinese-ime-lm 授权声明 NOTICE.md'
}

$targetAppData = Join-Path $PSScriptRoot 'app_data'
$targetServer = Join-Path $PSScriptRoot 'server_exe'
$targetTsf = Join-Path $PSScriptRoot 'tsf_dll'
$targetDictionarySource = Join-Path $PSScriptRoot 'dictionary_source'

if ($Light) {
    Write-Host '轻量模式：跳过词库、辅助码、拼音表和出厂配置，只刷新 TSF、Server 和设置窗口图片资源。'
    New-Item -ItemType Directory -Path $targetAppData -Force | Out-Null
}
else {
    Reset-Directory -LiteralPath $targetAppData
    if (-not (Get-Content -LiteralPath $pinyinTable | Where-Object { $_.Trim() -eq 'xing' })) {
        throw "完整拼音音节表缺少 xing：$pinyinTable"
    }
    Copy-Item -LiteralPath $pinyinTable -Destination (Join-Path $targetAppData 'pinyin.txt') -Force
    # Google 解码器的整句候选（CandidateSource::Fallback）没有这份词典就完全出不来，而且是
    # 静默失败：im_open_decoder 返回 false，解码器直接不出候选，不报任何错。
    # 与它配对的 user_dict.dat 是 role=user 的可写文件，profiles 为空，故意不进包 ——
    # 引擎首次使用时由 UserDict::reset 在用户数据目录下自行建出来。
    Copy-Item -LiteralPath $pinyinModel -Destination (Join-Path $targetAppData 'dict_pinyin.dat') -Force
    # msime.db、english.db、others.db 不进 app_data：SQLite 页和索引几乎压不动，
    # 导出成文本源后安装包小约 40 MB。安装程序在 ssPostInstall 里调 MetasequoiaImeDictionaryBuild.exe
    # 把它们还原到数据目录（行数逐表核对），见 msime_setup.iss 的 BuildDictionaries。
    # 日语整句模型 dict_japanese.dat 与 Mozc 词典的授权声明随日语输入一起移除，不再进包。
    python $dictionarySourceExporter --out (Split-Path -Parent $dictionaryDb) --target $targetDictionarySource
    if ($LASTEXITCODE -ne 0) {
        throw "导出词库文本源失败（$LASTEXITCODE）"
    }
    # 清单仍随包：用户词库回放拿其中 msime.db 的摘要当出厂词库的版本标识，不拿它校验文件。
    if (Test-Path -LiteralPath $dictionaryManifest) {
        Copy-Item -LiteralPath $dictionaryManifest -Destination (Join-Path $targetAppData 'dictionary-manifest.json') -Force
    }
    # 神经整句速度档模型落在资源目录根下，文件名由 engine/contracts/assets 清单声明。
    # 缺文件时引擎静默不出神经整句候选（shared_sentence_model 返回 nullptr），不影响其它候选。
    Copy-Item -LiteralPath $neuralModelKeyboard -Destination (Join-Path $targetAppData 'sentence-model.safetensors') -Force
    # 权重是 Apache-2.0 的第三方作品，授权声明必须随二进制到用户磁盘上。
    Copy-Item -LiteralPath $neuralModelNotice -Destination (Join-Path $targetAppData 'chinese-ime-lm-NOTICE.md') -Force

    $defaultConfigPath = Join-Path $targetAppData 'config.default.toml'
    # 出厂配置来自本仓库的 default_config，不依赖本机是否已安装输入法。
    # 安装脚本用 onlyifdoesntexist 生成用户 config.toml，升级不会覆盖已有方案/主题。
    Copy-Item -LiteralPath $factoryConfig -Destination $defaultConfigPath -Force
    $defaultConfig = Get-Content -LiteralPath $defaultConfigPath -Raw
    if ($defaultConfig -notmatch '(?m)^schema\s*=\s*"quanpin"\s*$') {
        throw '出厂配置的 input.schema 必须是 quanpin。'
    }
    if ($defaultConfig -notmatch '(?m)^theme_mode\s*=\s*"system"\s*$') {
        throw '出厂配置的 appearance.theme_mode 必须是 system。'
    }
    if ($defaultConfig -match '(?m)^diagnostic_log\s*=\s*true\s*$') {
        throw '出厂配置不应默认打开 diagnostic_log。'
    }
    if ($defaultConfig -notmatch '(?m)^settings_window_linger\s*=\s*"off"\s*$') {
        throw '出厂配置的 appearance.settings_window_linger 必须是 off（关闭后立即退出）。'
    }
    foreach ($sentenceSwitch in @('sentence_google', 'sentence_neural_keyboard')) {
        if ($defaultConfig -notmatch "(?m)^$sentenceSwitch\s*=\s*true\s*$") {
            throw "出厂配置的 association.$sentenceSwitch 必须默认开启。"
        }
    }
    # 这两个来源的模型都不随包分发，设置页在下载前把开关置灰显示为关，出厂值也得是关。
    foreach ($sentenceSwitch in @('sentence_wordlattice', 'sentence_neural_desktop')) {
        if ($defaultConfig -notmatch "(?m)^$sentenceSwitch\s*=\s*false\s*$") {
            throw "出厂配置的 association.$sentenceSwitch 必须默认关闭（模型需在设置页下载）。"
        }
    }
    $defaultConfig = $defaultConfig.TrimEnd("`r", "`n") + "`r`n"
    Set-Content -LiteralPath $defaultConfigPath -Value $defaultConfig -Encoding utf8NoBOM -NoNewline
    foreach ($stagedUserConfig in @('config.toml', 'config.base.toml')) {
        $stagedPath = Join-Path $targetAppData $stagedUserConfig
        if (Test-Path -LiteralPath $stagedPath) {
            Remove-Item -LiteralPath $stagedPath -Force
        }
    }

    $targetHelpcodes = Join-Path $targetAppData 'helpcodes'
    Reset-Directory -LiteralPath $targetHelpcodes
    Copy-DirectoryContents -Source $helpcodeSource -Destination $targetHelpcodes

    # U 模式的拆字表落在数据目录的 radical\ 下，路径由 engine/contracts/assets 清单声明。
    $targetRadical = Join-Path $targetAppData 'radical'
    Reset-Directory -LiteralPath $targetRadical
    Copy-Item -LiteralPath $radicalTable -Destination (Join-Path $targetRadical 'decomposition.txt') -Force
}

# 轻量模式不清空 app_data，旧版本留下的 html\（WebView2 页面）要在这里删掉，免得被打进包里。
$legacyHtml = Join-Path $targetAppData 'html'
if (Test-Path -LiteralPath $legacyHtml) {
    Remove-Item -LiteralPath $legacyHtml -Recurse -Force
}
$targetAssets = Join-Path $targetAppData 'assets'
$targetSettingsAssets = Join-Path $targetAssets 'settings'
if (Test-Path -LiteralPath $targetAssets) {
    Remove-Item -LiteralPath $targetAssets -Recurse -Force
}
Copy-DirectoryContents -Source $settingsAssets -Destination $targetSettingsAssets

# 设置页「输入法图标」可选的内置图标，id 与 server/src/settings/profile_icon.cpp 的 Builtins() 一一对应：
# default 是安装器装成 MetasequoiaImeTip.ico 的那个（这里只用于预览），其余取 windows\image\profile-icons\
# 下的 <id>.ico（同名 .svg 是源文件，不进包）。
$targetProfileIcons = Join-Path $targetSettingsAssets 'profile-icons'
New-Item -ItemType Directory -Path $targetProfileIcons -Force | Out-Null
Copy-Item -LiteralPath $tipIcon -Destination (Join-Path $targetProfileIcons 'default.ico') -Force
Get-ChildItem -LiteralPath $profileIconsSource -File -Filter '*.ico' |
    Copy-Item -Destination $targetProfileIcons -Force

# 内置皮肤的出厂清单（开关与完整外观，含 canvas 基底）。安装脚本每次都整份覆盖到数据目录的
# skins\default，用户在那里的改动升级后不保留。
# 不放进 app_data：app_data 的顶层条目都在卸载时按 IsShippedAppDataItem 删除，而 skins
# 整个目录归用户（外部皮肤也在里面），不能进那份名单。
$targetDefaultSkins = Join-Path $PSScriptRoot 'default_skins'
Reset-Directory -LiteralPath $targetDefaultSkins
Copy-DirectoryContents -Source $defaultSkinsSource -Destination $targetDefaultSkins

# 仓库 skins\ 下的外部皮肤随包装到数据目录的 skins\<id>，同名的直接覆盖。覆盖前安装程序拿
# bundled_skins.manifest 核对用户机器上的同名目录：内容与随包的一模一样就不动，否则先改名成
# <id>.bak 备份（Server 扫描时跳过 .bak 目录）。清单每行是「id|相对路径|sha256」，
# 安装程序按字节比较，所以路径限定 ASCII、不能含 |。
# 素材授权没核实的皮肤（[license] assets = "UNVERIFIED..."）只能放在仓库里演示，不进安装包。
$targetBundledSkins = Join-Path $PSScriptRoot 'bundled_skins'
$bundledSkinsManifest = Join-Path $PSScriptRoot 'bundled_skins.manifest'
Reset-Directory -LiteralPath $targetBundledSkins
$manifestLines = [Collections.Generic.List[string]]::new()
$bundledSkinIds = [Collections.Generic.List[string]]::new()
foreach ($skinDir in @(Get-ChildItem -LiteralPath $bundledSkinsSource -Directory | Sort-Object Name)) {
    $id = $skinDir.Name
    if ($id -ceq 'default') { continue }
    if ($id -cnotmatch '^[a-z0-9][a-z0-9._-]{0,63}$' -or $id -match '\.bak$') {
        throw "皮肤目录名不是有效的外部皮肤 ID：$($skinDir.FullName)"
    }
    $skinManifest = Join-Path $skinDir.FullName 'skin.toml'
    Assert-PathExists -LiteralPath $skinManifest -Description "皮肤 $id 的 skin.toml"
    $skinText = [IO.File]::ReadAllText($skinManifest)
    if ($skinText -notmatch "(?m)^\s*id\s*=\s*`"$([regex]::Escape($id))`"\s*(#.*)?$") {
        throw "皮肤 $id 的 skin.toml 里 id 与目录名不一致，Server 不会加载它：$skinManifest"
    }
    if ($skinText -match '(?m)^\s*assets\s*=\s*"UNVERIFIED') {
        Write-Host "跳过皮肤 ${id}：素材授权未核实，不随安装包分发。"
        continue
    }
    $destination = Join-Path $targetBundledSkins $id
    Copy-DirectoryContents -Source $skinDir.FullName -Destination $destination
    foreach ($file in @(Get-ChildItem -LiteralPath $destination -Recurse -File -Force | Sort-Object FullName)) {
        $relative = $file.FullName.Substring($destination.Length + 1)
        if ($relative -notmatch '^[\x20-\x7E]+$' -or $relative.Contains('|')) {
            throw "皮肤文件名只能用 ASCII 且不能含 |（安装程序按清单逐字节比对）：$($file.FullName)"
        }
        $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $manifestLines.Add("$id|$relative|$hash")
    }
    $bundledSkinIds.Add($id)
}
if ($bundledSkinIds.Count -eq 0) {
    throw "没有可随包分发的外部皮肤：$bundledSkinsSource"
}
[IO.File]::WriteAllLines($bundledSkinsManifest, $manifestLines, [Text.UTF8Encoding]::new($false))
Write-Host "随包皮肤：$($bundledSkinIds -join ', ')"

# Server Release 输出整体复制，但测试程序及其 PDB 绝不能进入安装包。
# 带 -IncludeSymbols 时其他 PDB 保留在对应 EXE 旁边，方便安装后直接进行崩溃分析。
Reset-Directory -LiteralPath $targetServer
Copy-DirectoryContents -Source $serverRelease -Destination $targetServer
Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter '*Tests.exe' |
    Remove-Item -Force
Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter 'test_*.exe' |
    Remove-Item -Force
# 上面两条只认名字。产品自己的可执行文件都以 MetasequoiaIme 开头；出现别的名字，多半是新加的手动工具
# 或测试程序没按 test_* / *Tests 命名（会议纪要的两个端到端工具就这样混进过一次）。这里直接失败，
# 不让来路不明的程序进安装包。
$unexpectedExecutables = @(
    Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter '*.exe' |
        Where-Object { $_.BaseName -notlike 'MetasequoiaIme*' }
)
if ($unexpectedExecutables.Count -gt 0) {
    throw "Server 输出目录里有不属于产品的可执行文件，拒绝打包：$(($unexpectedExecutables | ForEach-Object Name) -join ', ')。测试或手动工具请命名为 test_* 或 *Tests。"
}
if ($IncludeSymbols) {
    Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter '*Tests.pdb' |
        Remove-Item -Force
    Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter 'test_*.pdb' |
        Remove-Item -Force
}
else {
    Get-ChildItem -LiteralPath $targetServer -Recurse -File -Filter '*.pdb' |
        Remove-Item -Force
}

# TSF DLL 是官方已签名的二进制，原样复制：后面任何一步都不能再给它签名或改动它，否则
# 受信任的签名就没了（Sign-PackageBinaries-Local.ps1 等签名脚本因此只签 server_exe）。
# 它没有随附的 PDB，-IncludeSymbols 只影响 Server 侧的符号。
Reset-Directory -LiteralPath $targetTsf
foreach ($architecture in @('32', '64')) {
    $targetTsfArchitecture = Join-Path $targetTsf $architecture
    New-Item -ItemType Directory -Path $targetTsfArchitecture -Force | Out-Null
    Copy-Item -LiteralPath $officialTsf[$architecture] -Destination $targetTsfArchitecture -Force
    # 复制之后再对一次：进安装包的是暂存目录里的这一份。
    $staged = Join-Path $targetTsfArchitecture 'MetasequoiaImeTsf.dll'
    $sourceHash = (Get-FileHash -LiteralPath $officialTsf[$architecture] -Algorithm SHA256).Hash
    if ((Get-FileHash -LiteralPath $staged -Algorithm SHA256).Hash -ne $sourceHash) {
        throw "暂存的官方 TSF DLL 与来源不一致：$staged"
    }
}
Copy-Item -LiteralPath $appIcon -Destination (Join-Path $PSScriptRoot 'MetasequoiaIME.ico') -Force
Copy-Item -LiteralPath $tipIcon -Destination (Join-Path $PSScriptRoot 'MetasequoiaImeTip.ico') -Force
# rime-ice is GPL-3.0 and requires attribution, and its content forms the bulk of msime.db, so the
# notice has to reach the user's disk rather than only exist in the source repository.
Copy-Item -LiteralPath $thirdPartyNotices -Destination (Join-Path $PSScriptRoot 'THIRD_PARTY_NOTICES.txt') -Force
# GPLv3 sections 4 and 6 require a copy of the licence to reach whoever receives the program, and the
# packaged product includes third-party GPL-3.0 dictionary data. macOS and Linux already install the
# licence text (CMakeLists.txt in MSIME-Apple and MSIME-Linux); Windows is the platform that actually
# ships at volume and was the only one omitting it. THIRD_PARTY_NOTICES.txt does not cover this: it
# points at "the LICENSE file" without carrying the GPL text itself.
Copy-Item -LiteralPath $license -Destination (Join-Path $PSScriptRoot 'LICENSE.txt') -Force

# VersionInfoVersion 只接受数字和点号；从目标版本剥掉 -后缀（dev 构建的
# 0.7.1-dev.20261019.<hash> → 0.7.1），正式版本剥了也原样。
$versionInfo = ($TargetVersion -replace '-.*$', '')
if ($versionInfo -notmatch '^[0-9]+(\.[0-9]+)*$') {
    throw "目标版本剥掉后缀后不是数字版本号，无法写进 VersionInfoVersion：$TargetVersion"
}
# 这里只提前校验，让坏版本号在签名之前就失败。版本本身由调用方再传给
# Compile-Installer.ps1 -TargetVersion，经 ISCC /D 覆盖 msime_setup.iss 里的默认值；
# 不写回受版本控制的安装脚本，也不经中间文件传递。

$serverBinaryCount = @(Get-ChildItem -LiteralPath $targetServer -Recurse -File -Include '*.exe', '*.dll').Count
$tsfBinaryCount = @(Get-ChildItem -LiteralPath $targetTsf -Recurse -File -Include '*.exe', '*.dll').Count
$symbolCount = @(
    Get-ChildItem -LiteralPath $targetServer, $targetTsf -Recurse -File -Filter '*.pdb'
).Count
$modeLabel = if ($Light) { '轻量' } else { '完整' }
if (-not $IncludeSymbols) { $modeLabel += '，不含符号' }
Write-Host "安装文件准备完成（$modeLabel）：$PSScriptRoot"
Write-Host "版本：$TargetVersion；Server EXE/DLL：$serverBinaryCount 个；官方已签名 TSF DLL：$tsfBinaryCount 个；PDB：$symbolCount 个。"

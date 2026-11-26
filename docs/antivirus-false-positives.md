# 杀毒软件误报：自查与加白

> 本文按本 fork（`que3/msime-windows`）的实际情况改写：本 fork 只有一个发布渠道，自己的程序没有代码签名，只有输入法 DLL 带上游的签名。上游的「正式发布 / Nightly / Dev build」三条签名通道本 fork 没有运行，相关内容见上游仓库的同名文档。

终端安全产品（SentinelOne、Defender 等）把水杉输入法的组件判成恶意文件时，先按本文确认「这份文件是不是本仓库发布的那一份」，再决定加白还是提交误报。本文不讨论运行时行为，只讲文件级判定：静态 ML 看的是签名、版本资源、文件信誉这些二进制元数据。

## 为什么会被判成恶意文件

文件级静态检测在文件落地或执行前就给出结论，不观察进程行为。它主要看这些特征：

| 特征 | 本 fork 的实际情况 |
|---|---|
| 版本资源 | 所有自研 EXE 都带完整 `VERSIONINFO`（公司名、文件描述、版本号）。 |
| 发布者签名 | 安装包和 8 个自研 EXE **没有签名**：本 fork 没有代码签名证书。只有输入法 DLL `MetasequoiaImeTsf.dll` 带签名，它是上游官方 v0.14.1 的原文件。无签名的可执行文件在信誉系统里是最陌生的一类。 |
| 文件信誉 | 每个版本都是新的 SHA256，下载量也小。安全厂商的云端信誉库没有历史记录，新哈希在「未知」状态下容易被保守拦截。 |
| 出现位置与频率 | 输入法组件会写系统目录、注册 COM/TSF、随登录启动。这些是正常安装行为，但对只看静态特征的模型来说，和持久化恶意软件的表面特征接近。 |

误报是**文件级判定**，所以改运行时逻辑不会降低这类拦截；能降低的是签名、版本资源、发布渠道和信誉积累。其中签名这一项本 fork 目前做不到。

## 本 fork 的签名情况

| 文件 | 位置 | 预期的签名状态 | 版本资源里的版本 |
|---|---|---|---|
| `MetasequoiaIME_Setup_v<版本>.exe`（安装包） | 下载目录 | `NotSigned` | 本 fork 的版本，如 `0.15.0` |
| 8 个自研 EXE（Server、Watchdog、DictionaryReplay、DictionaryBuild、EmojiPanel、KeyboardPanel、HandwritingPanel、Settings） | `C:\Program Files\metasequoiaime\server` | `NotSigned` | 本 fork 的版本，如 `0.15.0.0` |
| `MetasequoiaImeTsf.dll`（64 位与 32 位） | `System32\IME\MetasequoiaIME\msime_v<版本>` 与 `SysWOW64\IME\MetasequoiaIME\msime_v<版本>` | `Valid`，签名者是上游的证书 | 上游的版本 `0.14.1.0` |

三个推论：

- **自研 EXE 和安装包显示「未签名」是预期结果，不是文件被篡改。** 判断真伪靠 SHA256，见下文。
- **输入法 DLL 的版本号与其他程序不一致是预期结果。** DLL 所在的目录名用的是本 fork 的版本（`msime_v0.15.0`），DLL 自己的版本资源是上游的 `0.14.1.0`。
- **输入法 DLL 的 SHA256 是固定的。** 只要本 fork 没有换用更新的上游 DLL，每个版本装的都是同一份文件，摘要和签名者记在 [`scripts/official-tsf.lock.json`](../scripts/official-tsf.lock.json) 里，可以直接拿来比对。

## 用户自查

默认安装位置：程序在 `C:\Program Files\metasequoiaime`（`server\` 子目录放 8 个自研 EXE），TSF DLL 在 `System32\IME\MetasequoiaIME\` 与 `SysWOW64\IME\MetasequoiaIME\` 的版本目录下。以下命令在普通 PowerShell 里即可运行。

### 1. 看签名状态和签名者

```powershell
$projectPaths = @(
    'C:\Program Files\metasequoiaime',
    "$env:SystemRoot\System32\IME\MetasequoiaIME",
    "$env:SystemRoot\SysWOW64\IME\MetasequoiaIME"
)
Get-ChildItem $projectPaths -Recurse -File `
        -Include 'MetasequoiaIme*.exe', 'MetasequoiaIme*.dll' -ErrorAction SilentlyContinue |
    Get-AuthenticodeSignature |
    Select-Object Status, StatusMessage,
        @{ Name = 'Signer'; Expression = { $_.SignerCertificate.Subject } },
        Path |
    Format-Table -AutoSize -Wrap
```

`MetasequoiaIme*.exe` / `MetasequoiaIme*.dll` 只匹配本项目自己的二进制。`server\` 里同时装有 `fmt.dll`、`sqlite3.dll` 等第三方运行库，它们不由本项目签名，出现 `NotSigned` 是正常的，不在下表范围内。

`Status` 的含义：

| Status | 含义 | 该怎么处理 |
|---|---|---|
| `Valid` | 签名有效，证书链受信任，文件自签名后未被改动 | `MetasequoiaImeTsf.dll` 应该是这个状态，签名者 Subject 以 `CN=Open Source Developer LU FAN` 开头（上游的证书） |
| `NotSigned` | 没有 Authenticode 签名 | 自研 EXE 和安装包是这个状态，属于预期；`MetasequoiaImeTsf.dll` 出现这个状态则**不正常**，不要使用 |
| `HashMismatch` | 签名存在，但文件内容与签名时不一致 | **不要运行**，按安全事件处理 |
| `NotTrusted` / `UnknownError` / `Expired` | 签名存在，但证书链在本机验不过 | 本 fork 的文件不应出现；出现在 `MetasequoiaImeTsf.dll` 上时先核对它的 SHA256（见第 3 步） |

只想看某个被告警的文件：

```powershell
Get-AuthenticodeSignature "$env:SystemRoot\System32\IME\MetasequoiaIME\msime_v<版本>\MetasequoiaImeTsf.dll" |
    Format-List Status, StatusMessage, @{ Name = 'Signer'; Expression = { $_.SignerCertificate.Subject } },
        @{ Name = 'Thumbprint'; Expression = { $_.SignerCertificate.Thumbprint } },
        @{ Name = 'NotAfter'; Expression = { $_.SignerCertificate.NotAfter } }
```

### 2. 看版本资源

```powershell
(Get-Item 'C:\Program Files\metasequoiaime\server\MetasequoiaImeEmojiPanel.exe').VersionInfo |
    Format-List CompanyName, FileDescription, FileVersion, ProductVersion,
        InternalName, OriginalFilename, LegalCopyright
```

8 个自研 EXE 的预期字段：

| 字段 | 预期值 |
|---|---|
| `CompanyName` | `Metasequoia` |
| `ProductName` | `Metasequoia IME` |
| `LegalCopyright` | `Copyright (C) 2026 Metasequoia IME Team` |
| `FileDescription` | 该组件的中文/英文用途描述，非空 |
| `InternalName` / `OriginalFilename` | 目标名 / `<目标名>.exe` |
| `FileVersion` | 四位数字，如 `0.15.0.0` |
| `ProductVersion` | 展示版本，如 `0.15.0` |

这些字段沿用上游的写法，所以公司名和版权仍是上游的名字。8 个 EXE 的版本来自仓库根的 `version.txt`，彼此一致；`MetasequoiaImeTsf.dll` 是上游的原文件，版本是 `0.14.1.0`，与它们不同。

### 3. 核对 SHA256

```powershell
Get-FileHash '<文件路径>' -Algorithm SHA256 | Format-List Algorithm, Hash, Path
```

- **安装包**：与 [Releases](https://github.com/que3/msime-windows/releases) 页面上该文件的 SHA256 比对。这是判断「下载到的这份是不是本仓库发布的那份」的主要依据。
- **输入法 DLL**：与 [`scripts/official-tsf.lock.json`](../scripts/official-tsf.lock.json) 里 `files` 下对应位数的 `sha256` 比对。
- **自研 EXE**：发布页不单独列出它们的摘要。它们都来自安装包，怀疑某个 EXE 被换过时，用核对过 SHA256 的安装包重新安装一遍即可；不要把来路不明的 EXE 当成本项目的文件。

安装包和自研 EXE 的哈希**每次发版都会变**，不能作为长期加白依据。

## 企业 IT 加白

### 按路径加白，DLL 可以再加签名者

1. **路径排除**：`C:\Program Files\metasequoiaime\`（含 `server\` 子目录）以及 `%SystemRoot%\System32\IME\MetasequoiaIME\`、`%SystemRoot%\SysWOW64\IME\MetasequoiaIME\`。范围不要放大到整个 `Program Files` 或整个盘。
2. **证书签名者身份排除**只对 `MetasequoiaImeTsf.dll` 有意义：它带上游证书的签名，Subject 与 Thumbprint 记在 `scripts/official-tsf.lock.json` 的 `signer` 里。自研 EXE 没有签名，无法按签名者放行。

```powershell
# 读出已安装的输入法 DLL 的签名者身份，与锁文件里的 signer 对比
Get-AuthenticodeSignature "$env:SystemRoot\System32\IME\MetasequoiaIME\msime_v<版本>\MetasequoiaImeTsf.dll" |
    Select-Object @{ Name = 'Subject'; Expression = { $_.SignerCertificate.Subject } },
        @{ Name = 'Thumbprint'; Expression = { $_.SignerCertificate.Thumbprint } },
        @{ Name = 'NotAfter'; Expression = { $_.SignerCertificate.NotAfter } }
```

### 按哈希加白只对当前版本有效

哈希（无论 SHA256 还是 SHA1）只在同一个二进制上有效。自研 EXE 和安装包每次发版都会产生新哈希，按哈希的排除项在下一个版本就失效——这也解释了为什么一个文件可能「昨天被管理员批准，今天又被拦截」。只部署固定版本、不升级的环境可以按哈希加白；会升级的环境用路径。

### 加白前后都保留证据

加白只解决本机拦截，不解决厂商的检测规则。把被告警文件的 SHA256、签名信息、检测名称和发生时间记录下来；如果同一个版本在多台机器上被拦截，应按下一节提交误报，而不是逐台加白。

## 向 SentinelOne 提交误报

文件级误报最终要由厂商更新检测规则或信誉库。企业管理员在 SentinelOne 管理控制台对告警执行 **Report False Positive**（部分版本叫 **Mark as False Positive**），或通过支持门户提交工单；个人用户没有控制台时，把材料交给组织的安全联系人，由对方走企业渠道提交。**不要**把样本先上传到公开的多引擎扫描站点——那等于把文件公开，且不会进入 SentinelOne 的判定流程。

提交时附上这些材料，能让检测团队直接定位到版本资源与签名：

| 材料 | 怎么取 |
|---|---|
| 文件名与完整路径 | 告警详情里的路径 |
| SHA256 | `Get-FileHash <文件> -Algorithm SHA256` |
| `FileVersion` 与 `ProductVersion` | `(Get-Item <文件>).VersionInfo` 的对应字段 |
| 签名状态；有签名时的签名者 Subject / Thumbprint / 有效期 | `Get-AuthenticodeSignature <文件>` |
| 检测信息 | 告警里的威胁名、检测引擎（Static AI / ML）、检测时间、控制台告警 ID |
| 下载来源 | 本仓库对应 Release 的 URL，或企业分发包的部署记录 |
| 版本 | 安装包的版本号 |
| 误报理由 | 开源项目、源码公开、版本资源完整、安装包 SHA256 与发布页一致；自研 EXE 未签名的原因是项目没有代码签名证书 |
| 复现方式 | 安装包版本、安装路径、触发拦截的操作 |

提交后按厂商回复更新排除项或升级客户端签名库，再用同一份文件复测。厂商修正的是服务端规则，不会改动本地文件。

如果你发现的不是误报而是安全问题——例如安装包里的输入法 DLL 与锁文件里的摘要不符——请在[本仓库的 Issues](https://github.com/que3/msime-windows/issues) 说明情况（不要贴出任何密钥）；属于上游代码或上游签名文件本身的安全问题，按上游的[安全策略](https://github.com/metasequoiaime/.github/blob/main/SECURITY.md)私下报告。

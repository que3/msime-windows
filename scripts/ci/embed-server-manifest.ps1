# Embed the Server's application manifest before the binary is packaged or signed.
# Authenticode signs the exact PE bytes, so this must run before any signing step.
#
# Default: MetasequoiaImeServer.asinvoker.manifest (uiAccess="false"). Windows refuses to start a
# uiAccess="true" executable that does not carry a trusted signature, and this fork's Server has none,
# so the unsigned build has to ship without it or it never starts.
# -UiAccess: the original MetasequoiaImeServer.manifest (uiAccess="true"), for builds that are signed
# with a publicly trusted certificate and installed under Program Files.
[CmdletBinding()]
param(
    # Relative to the repository root, or absolute (an out-of-tree build directory).
    [string]$BuildDir = 'server/build-release/bin/Release',
    # Defaults to the manifest selected by -UiAccess; relative to the repository root, or absolute.
    [string]$ManifestPath,
    [string]$ManifestTool,
    [switch]$UiAccess
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
function Resolve-RepoPath([string]$Path) {
    if ([IO.Path]::IsPathRooted($Path)) { return (Resolve-Path -LiteralPath $Path).Path }
    return (Resolve-Path (Join-Path $repoRoot $Path)).Path
}

if ([string]::IsNullOrWhiteSpace($ManifestPath)) {
    $ManifestPath = if ($UiAccess) { 'server/MetasequoiaImeServer.manifest' }
                    else { 'server/MetasequoiaImeServer.asinvoker.manifest' }
}
$expectedUiAccess = if ($UiAccess) { 'true' } else { 'false' }

$buildRoot = Resolve-RepoPath $BuildDir
$binary = Join-Path $buildRoot 'MetasequoiaImeServer.exe'
$manifest = Resolve-RepoPath $ManifestPath

if (-not (Test-Path -LiteralPath $binary -PathType Leaf)) {
    throw "Server binary not found: $binary"
}

if ([string]::IsNullOrWhiteSpace($ManifestTool)) {
    $ManifestTool = (Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\*\x64\mt.exe' |
        Sort-Object FullName -Descending | Select-Object -First 1).FullName
}

$manifestCommand = if ([string]::IsNullOrWhiteSpace($ManifestTool)) {
    $null
}
else {
    Get-Command -Name $ManifestTool -ErrorAction SilentlyContinue
}
if ([string]::IsNullOrWhiteSpace($ManifestTool) -or
    (-not $manifestCommand -and -not (Test-Path -LiteralPath $ManifestTool -PathType Leaf))) {
    throw 'mt.exe not found in the Windows SDK.'
}

Write-Host "Embedding $manifest into $binary"
& $ManifestTool -manifest $manifest "-outputresource:$binary;1"
if ($LASTEXITCODE -ne 0) {
    throw "Server manifest embedding failed ($LASTEXITCODE)"
}

# Read the resource back through mt.exe so a successful process exit cannot hide a
# wrong resource target or a malformed manifest. The temporary file never enters the
# package and is removed even when validation fails.
$probe = Join-Path ([IO.Path]::GetTempPath()) ("msime-server-manifest-" + [Guid]::NewGuid() + '.xml')
try {
    & $ManifestTool "-inputresource:$binary;#1" "-out:$probe"
    if ($LASTEXITCODE -ne 0) {
        throw "Server manifest verification failed ($LASTEXITCODE)"
    }
    $embedded = Get-Content -LiteralPath $probe -Raw
    $found = [regex]::Match($embedded, '<requestedExecutionLevel\b[^>]*\buiAccess\s*=\s*["''](\w+)["'']')
    if (-not $found.Success) {
        throw 'Embedded Server manifest has no requestedExecutionLevel with a uiAccess attribute.'
    }
    if ($found.Groups[1].Value -ne $expectedUiAccess) {
        throw "Embedded Server manifest has uiAccess=$($found.Groups[1].Value), expected uiAccess=$expectedUiAccess."
    }
    Write-Host "Verified embedded Server manifest: uiAccess=$expectedUiAccess."
}
finally {
    Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue
}

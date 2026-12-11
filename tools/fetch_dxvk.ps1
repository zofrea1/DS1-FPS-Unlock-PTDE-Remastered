# Puts DXVK's 32-bit d3d9.dll in build\ptde as dxvk_d3d9.dll (the PTDE mod's optional DXVK = true).
# Downloads the pinned release from GitHub once and checks both the archive and the DLL against
# their SHA-256, so every build ships the same file. DXVK's license is third_party\dxvk\LICENSE.
param([string]$OutDir = "build\ptde")
$ErrorActionPreference = 'Stop'

# Newer versions were tried and left out. 3.2 (2026-11-26) ran this game slower than 3.1.1 (it carried out the game's
# two StretchRect calls a frame from a texture to itself, which Direct3D 9 refuses; DXVK issue #6087). 3.2.1
# (2026-12-08) refuses them again and ran as fast as 3.1.1 here, but its frame pacing was worse than 3.1.1's in the
# user's own play (2026-12-10), so the pin stays. SHA-256s, archive then x32/d3d9.dll:
# 3.2   17449ed21602377971289eb2984750699825ac1bac3bbfa2426b2bba0f355692
#       6db168cd45c664e8143d69936f5f70bbb7e1f51e806537e1b95f21843bf2edfb
# 3.2.1 18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c
#       a55b3977be2d0772acdecab9c8dd77737ca796482cc9153ebd98e4a915bcfa99
$Version = '3.1.1'
$ArchiveSha256 = '40565b4a724aadc4433fa4e010b4b23916d9b1f1baeee64e17186db94f54e608'
$DllSha256 = '265888c31ca78dffa290c39cb7e50bfb02762590e41927906e46fb32f01497fa'
$Url = "https://github.com/doitsujin/dxvk/releases/download/v$Version/dxvk-$Version.tar.gz"

# Not Get-FileHash: it can fail to load when Windows PowerShell is started from PowerShell 7.
function Sha256([string]$Path) {
    $stream = [IO.File]::OpenRead((Resolve-Path $Path))
    try {
        $sha = [Security.Cryptography.SHA256]::Create()
        return ([BitConverter]::ToString($sha.ComputeHash($stream)) -replace '-', '').ToLowerInvariant()
    } finally {
        $stream.Dispose()
    }
}

$Out = Join-Path $OutDir 'dxvk_d3d9.dll'
if ((Test-Path $Out) -and (Sha256 $Out) -eq $DllSha256) {
    exit 0
}

$Work = 'build\dxvk'
New-Item -ItemType Directory -Force $Work, $OutDir | Out-Null
$Archive = Join-Path $Work "dxvk-$Version.tar.gz"
if (-not (Test-Path $Archive) -or (Sha256 $Archive) -ne $ArchiveSha256) {
    Write-Host "Downloading DXVK $Version"
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -Uri $Url -OutFile $Archive -UseBasicParsing
    if ((Sha256 $Archive) -ne $ArchiveSha256) {
        throw "dxvk-$Version.tar.gz does not have the expected SHA-256"
    }
}

& "$env:SystemRoot\System32\tar.exe" -xzf $Archive -C $Work "dxvk-$Version/x32/d3d9.dll"
if ($LASTEXITCODE -ne 0) {
    throw "Could not extract x32/d3d9.dll from dxvk-$Version.tar.gz"
}
$Dll = Join-Path $Work "dxvk-$Version\x32\d3d9.dll"
if ((Sha256 $Dll) -ne $DllSha256) {
    throw "DXVK's x32/d3d9.dll does not have the expected SHA-256"
}
Copy-Item $Dll $Out -Force
Write-Host "DXVK $Version x32/d3d9.dll -> $Out"

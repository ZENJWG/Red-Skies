# Optional offline single-player add-on. Run with Red Skies closed.
[CmdletBinding()]
param(
    [string]$GameDirectory = $PSScriptRoot,
    [string]$Archive
)
$ErrorActionPreference = 'Stop'
$target = (Get-Item -LiteralPath $GameDirectory).FullName
$exe = Join-Path $target 'RedSkies.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw "RedSkies.exe is missing from $target" }
if (Get-Process -Name RedSkies -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe }) {
    throw 'Close Red Skies before installing.'
}

# A second proxy can interfere even when its filename differs. Never replace another installation.
foreach ($name in 'version.dll','winmm.dll','dbghelp.dll','dinput8.dll','dxgi.dll','d3d12.dll','dlssg_sm86.ini','dlssg_sm86') {
    if (Test-Path -LiteralPath (Join-Path $target $name)) { throw "Already present in $target - $name. No files changed." }
}

$version = '0.4.3-bugfix2'
$expected = '032735c063d372d52961ca4583d449fa2f800be74d5d6373da3ee9b574bc0860'
$url = "https://github.com/sdli1995/dlssg_for_sm86/releases/download/$version/dlssg-release-$version-x64.zip"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
if ($Archive) {
    $stream = [IO.File]::OpenRead((Get-Item -LiteralPath $Archive).FullName)
} else {
    Write-Host "Downloading dlssg_for_sm86 $version from GitHub"
    $client = [Net.WebClient]::new()
    try { $stream = [IO.MemoryStream]::new($client.DownloadData($url)) }
    finally { $client.Dispose() }
}
try {
    if ((Get-FileHash -Algorithm SHA256 -InputStream $stream).Hash -ne $expected) {
        throw 'Unexpected archive checksum. Installation cancelled.'
    }
    $stream.Position = 0
    $zip = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Read)
    # The verified archive contains several alternative proxies. Only install version.dll,
    # after its runtime and config are in place. Leave the game's own NVIDIA files untouched.
    $files = @($zip.Entries | Where-Object { $_.FullName.StartsWith('dlssg_sm86/') -and $_.Name })
    $notices = 'LICENSE.md','THIRD_PARTY_NOTICES.txt','README.en.md'
    foreach ($name in ($notices + @('dlssg_sm86.ini','version.dll'))) { $files += $zip.GetEntry($name) }
    foreach ($file in $files) {
        $path = $file.FullName
        if ($path -in $notices) { $path = 'dlssg_sm86/' + $path }
        $dest = Join-Path $target $path
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest)) | Out-Null
        [IO.Compression.ZipFileExtensions]::ExtractToFile($file, $dest, $false)
    }
    Write-Host 'Installed. Choose Auto or NVIDIA DLSS-G with an upscaler enabled. Use only for offline play.'
} finally {
    if ($zip) { $zip.Dispose() }
    $stream.Dispose()
}

# Launched only by an explicit refinement action. Nothing is installed globally.
param(
    [ValidateSet('meshes','textures','materials','videos')][string]$Kind,
    [string]$Game, [int]$Quality, [int]$LodQuality = 3, [string]$Clean, [string]$Upscale,
    [string]$SourceMode = "vanilla"
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root
$log = Join-Path $root 'refine.log'
$status = Join-Path $root 'refine.status'
$runtime = Join-Path $PSScriptRoot 'python-3.13.17-numpy-2.4.4'
$python = Join-Path $runtime 'python.exe'
$worker = Join-Path $PSScriptRoot 'refine.py'

function Show-RefineStatus([string]$Text) {
    [IO.File]::WriteAllText($status, $Text)
    [IO.File]::AppendAllText($log, $Text + [Environment]::NewLine)
}

function Expand-VerifiedPackage($Url, $Hash, $Directory) {
    $archive = Join-Path $PSScriptRoot ([IO.Path]::GetRandomFileName())
    try {
        Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $archive -TimeoutSec 300
        if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $Hash) {
            throw 'Downloaded dependency failed integrity verification.'
        }
        [IO.Compression.ZipFile]::ExtractToDirectory($archive, $Directory)
    } finally {
        if ([IO.File]::Exists($archive)) { [IO.File]::Delete($archive) }
    }
}

function Test-RefinePython([string]$Exe, [string]$Modules) {
    if (!(Test-Path -LiteralPath $Exe -PathType Leaf)) { return $false }
    $ErrorActionPreference = 'Continue'
    & $Exe -B -E -P -c "import sys; assert sys.version_info >= (3,11) and sys.maxsize > 2**32; import $Modules" *> $null
    return ($LASTEXITCODE -eq 0)
}

try {
    $guard = [IO.File]::Open((Join-Path $root 'refine-setup.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
} catch { exit 2 }

try {
    [IO.File]::WriteAllText($log, '')
    Show-RefineStatus 'Checking local tools...'
    $modules = 'numpy,PIL.Image'
    $packages = @('pillow')
    $arguments = @($worker, $Kind, $Game, '--quality', "$Quality", '--lod-quality', "$LodQuality")
    if ($Kind -eq 'materials') { $arguments += @('--source-mode', $SourceMode) }
    if ($Clean) { $arguments += @('--clean', $Clean) }
    if ($Upscale) { $arguments += @('--upscale', $Upscale) }
    if ($Kind -ne 'meshes') {
        $models = @($Clean, $Upscale) | Where-Object { $_ }
        if ($models -match '\.onnx$') {
            $modules += ',onnxruntime'
            $packages += 'onnxruntime'
        }
        if ($Kind -in @('textures','videos') -and ($models -notmatch '\.onnx$')) {
            $modules += ',torch,spandrel,safetensors'
            $packages += @('torch','spandrel','safetensors')
        }
    }
    $ready = $false
    # A usable CUDA runtime may lack just the pure-Python model loader.
    # Add only that package beside the worker, never a second torch on its path.
    if ($packages -contains 'torch') {
        Show-RefineStatus 'Looking for CUDA-enabled PyTorch...'
        $base = $modules.Replace(',spandrel', '') + ',torchvision,einops,typing_extensions; assert torch.cuda.is_available()'
        foreach ($candidate in (Get-Command python.exe -All -CommandType Application -ErrorAction SilentlyContinue)) {
            if ($candidate.Source -like '*\Microsoft\WindowsApps\*') { continue }
            if (!(Test-RefinePython $candidate.Source $base)) { continue }
            $extra = Join-Path $PSScriptRoot 'model-loader'
            if (!(Test-RefinePython $candidate.Source $modules) -and !(Test-Path -LiteralPath "$extra\spandrel")) {
                Show-RefineStatus 'Adding Spandrel to local CUDA tools...'
                $ErrorActionPreference = 'Continue'
                & $candidate.Source -B -E -P -m pip --isolated --disable-pip-version-check install --no-input --no-deps --only-binary=:all: --target $extra --index-url https://pypi.org/simple 'spandrel==0.4.2' 2>&1 | Out-File -LiteralPath $log -Append -Encoding utf8
                $loaderCode = $LASTEXITCODE
                $ErrorActionPreference = 'Stop'
                if ($loaderCode -ne 0) { continue }
            }
            if (!(Test-RefinePython $candidate.Source "os; sys.path.append('refine/model-loader'); import spandrel")) { continue }
            $python = $candidate.Source
            $ready = $true
            break
        }
    }
    foreach ($candidate in (Get-Command python.exe -All -CommandType Application -ErrorAction SilentlyContinue)) {
        if ($ready) { break }
        if ($candidate.Source -like '*\Microsoft\WindowsApps\*') { continue }
        if (Test-RefinePython $candidate.Source $modules) {
            $python = $candidate.Source
            $ready = $true
            break
        }
    }
    if (!$ready) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        if (!(Test-Path -LiteralPath $runtime)) {
            $stage = Join-Path $PSScriptRoot ([IO.Path]::GetRandomFileName())
            Show-RefineStatus 'Downloading private Python...'
            Expand-VerifiedPackage 'https://www.python.org/ftp/python/3.13.17/python-3.13.17-embed-amd64.zip' '9e35319bffedab8b36ad44d8f377cb4f1733bcec257a0b6d04d94f01486ddb38' $stage
            Show-RefineStatus 'Downloading NumPy...'
            Expand-VerifiedPackage 'https://files.pythonhosted.org/packages/57/fb/48649b4971cde70d817cf97a2a2fdc0b4d8308569f1dd2f2611959d2e0cf/numpy-2.4.4-cp313-cp313-win_amd64.whl' '5c70f1cc1c4efbe316a572e2d8b9b9cc44e89b95f79ca3331553fbb63716e2bf' (Join-Path $stage 'packages')
            # Keep all upstream license files. The isolated interpreter needs
            # the sibling builders on its search path, including in subprocesses.
            [IO.File]::WriteAllLines((Join-Path $stage 'python313._pth'), [string[]]@('python313.zip','.','..','packages','ai','installer','import site'))
            if (!(Test-RefinePython (Join-Path $stage 'python.exe') 'numpy')) { throw 'Private Python could not import NumPy.' }
            [IO.Directory]::Move($stage, $runtime)
        }
        if ($packages.Count -and !(Test-RefinePython $python $modules)) {
            Show-RefineStatus 'Installing local texture tools...'
            $installer = Join-Path $runtime 'installer'
            if (!(Test-Path -LiteralPath $installer)) {
                Expand-VerifiedPackage 'https://files.pythonhosted.org/packages/de/f0/c81e05b613866b76d2d1066490adf1a3dbc4ee9d9c839961c3fc8a6997af/pip-26.0.1-py3-none-any.whl' 'bdb1b08f4274833d62c1aa29e20907365a2ceb950410df15fc9521bad440122b' $installer
            }
            $ai = Join-Path $runtime 'ai'
            $ErrorActionPreference = 'Continue'
            $package = "packages"
            & $python -B -m pip --isolated --disable-pip-version-check install --progress-bar raw --no-input --no-cache-dir --only-binary=:all: --target $ai --upgrade --index-url https://pypi.org/simple 'numpy==2.4.4' @packages 2>&1 | ForEach-Object {
                $line = "$_"
                if ($line -match '^Downloading ([^- ]+)') {
                    $package = $Matches[1]
                    Show-RefineStatus "Downloading $package..."
                } elseif ($line -match '^Progress (\d+) of (\d+)' -and [double]$Matches[2] -gt 0) {
                    $percent = [int](100 * [double]$Matches[1] / [double]$Matches[2])
                    [IO.File]::WriteAllText($status, "Downloading $package - $percent%")
                } elseif ($line -like 'Installing collected packages*') {
                    Show-RefineStatus 'Unpacking texture tools...'
                }
                [IO.File]::AppendAllText($log, $line + [Environment]::NewLine)
            }
            $code = $LASTEXITCODE
            $ErrorActionPreference = 'Stop'
            if ($code -ne 0) { throw 'AI dependency installation failed.' }
        }
        Show-RefineStatus 'Checking texture and mesh tools...'
        if (!(Test-RefinePython $python $modules)) { throw 'Private runtime incomplete. See the local refinement guide.' }
    }
    Show-RefineStatus 'Starting refinement...'
    & $python -B -E -u @arguments
    exit $LASTEXITCODE
} catch {
    [IO.File]::AppendAllText($log, ($_ | Out-String))
    exit 1
} finally {
    $guard.Dispose()
}

# Launched only by an explicit refinement action. Nothing is installed globally.
param(
    [ValidateSet('meshes','textures','materials','videos')][string]$Kind,
    [string]$Game, [int]$Quality, [int]$LodQuality = 3, [string]$Clean, [string]$Upscale,
    [string]$SourceMode = "vanilla", [ValidateRange(0,3)][int]$MaterialAi = 0, [switch]$SetupOnly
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
    $imports = @('numpy','PIL.Image')
    $checks = @()
    $packages = @('pillow')
    $arguments = @($worker, $Kind, $Game, '--quality', "$Quality", '--lod-quality', "$LodQuality")
    if ($Kind -eq 'materials') { $arguments += @('--source-mode', $SourceMode, '--material-ai', "$MaterialAi") }
    if ($Clean) { $arguments += @('--clean', $Clean) }
    if ($Upscale) { $arguments += @('--upscale', $Upscale) }
    # Everything runs on the private Python below, never one installed on the system: its packages go into
    # refine\<runtime>\ai beside it. Image models run on the graphics card: PyTorch with CUDA on NVIDIA cards (a
    # CPU build elsewhere), ONNX models through DirectML on any DirectX 12 card.
    $nvidia = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'NVIDIA' }).Count -gt 0
    $torchIndex = $null
    $onnx = $false
    $aiPackages = @()
    if ($Kind -ne 'meshes') {
        $models = @($Clean, $Upscale) | Where-Object { $_ }
        if ($models -match '\.onnx$') {
            $imports += 'onnxruntime'
            $checks += 'import onnxruntime as o; assert ''DmlExecutionProvider'' in o.get_available_providers()'
            $onnx = $true
        }
        # AI materials (skies_ai): PyTorch as for the image models, and CLIP (Transformers), Marigold (Diffusers) at
        # the versions they were checked with. Their model weights come later, from material_models.py
        # (not $materialAi: PowerShell names ignore case, so that would be the [int] parameter, and $true would
        # turn it into 1 - Standard's packages only, while the worker still runs the tier it was asked for)
        $useMaterialAi = $Kind -eq 'materials' -and $MaterialAi -gt 0
        if ($useMaterialAi) {
            $imports += @('transformers','tokenizers')
            $aiPackages = @('transformers==5.21.0','tokenizers==0.23.3','huggingface_hub==2.3.0')
            if ($MaterialAi -ge 2) { $imports += 'diffusers'; $aiPackages += 'diffusers==0.43.0' }
            # Ultra: SigLIP 2's Gemma tokenizer (its fast tokenizer.json is used; sentencepiece is the fallback)
            if ($MaterialAi -ge 3) { $imports += 'sentencepiece'; $aiPackages += 'sentencepiece' }
        }
        if (($Kind -in @('textures','videos') -and ($models -notmatch '\.onnx$')) -or $useMaterialAi) {
            $imports += @('cuda_dlls','torch','spandrel','safetensors')
            if ($nvidia) { $checks += 'import torch; assert torch.cuda.is_available()' }
            $packages += @('spandrel','safetensors','einops','typing_extensions')
            # the newest CUDA build the driver runs (nvidia-smi reports the CUDA version it supports)
            $cuda = 'cpu'
            if ($nvidia) {
                $cuda = 'cu128'
                $smi = (& nvidia-smi 2>$null | Out-String)
                if ($smi -match 'CUDA (?:UMD )?Version:\s*(\d+)\.(\d+)') {
                    $v = [int]$Matches[1] * 100 + [int]$Matches[2]
                    if ($v -ge 1302) { $cuda = 'cu132' } elseif ($v -ge 1300) { $cuda = 'cu130' }
                }
            }
            $torchIndex = "https://download.pytorch.org/whl/$cuda"
        }
    }
    # cuda_dlls before anything else: Diffusers and Transformers import PyTorch themselves, and PyTorch loaded before
    # cuda_dlls has put the CUDA libraries on the DLL path fails (its _C DLL), and once failed it cannot load again
    $imports = @($imports | Where-Object { $_ -eq 'cuda_dlls' }) + @($imports | Where-Object { $_ -ne 'cuda_dlls' })
    $modules = ($imports -join ',') + (($checks | ForEach-Object { "; $_" }) -join '')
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
        # the check just ran its python.exe: an antivirus scan can hold the folder for a moment
        for ($try = 1; ; $try++) {
            try { [IO.Directory]::Move($stage, $runtime); break }
            catch { if ($try -ge 20) { throw }; Start-Sleep -Milliseconds 500 }
        }
    }
    if (!(Test-RefinePython $python $modules)) {
        Show-RefineStatus $(if ($torchIndex) { 'Installing local AI tools (PyTorch is about 3 GB)...' } else { 'Installing local texture tools...' })
        $installer = Join-Path $runtime 'installer'
        if (!(Test-Path -LiteralPath $installer)) {
            Expand-VerifiedPackage 'https://files.pythonhosted.org/packages/de/f0/c81e05b613866b76d2d1066490adf1a3dbc4ee9d9c839961c3fc8a6997af/pip-26.0.1-py3-none-any.whl' 'bdb1b08f4274833d62c1aa29e20907365a2ceb950410df15fc9521bad440122b' $installer
        }
        $ai = Join-Path $runtime 'ai'
        function Install-Packages([string[]]$PipArgs) {
            $package = "packages"
            # pip unpacks wheels before moving them into the private runtime.
            # Use the game's models folder for that work, even when Windows TEMP is on C:.
            $modelsDir = Join-Path $root 'models'
            [void][IO.Directory]::CreateDirectory($modelsDir)
            $oldTempDir, $oldTemp, $oldTmp = $env:TMPDIR, $env:TEMP, $env:TMP
            try {
                $env:TMPDIR = $env:TEMP = $env:TMP = $modelsDir
                [IO.File]::AppendAllText($log, "Unpacking packages in $modelsDir" + [Environment]::NewLine)
                $ErrorActionPreference = 'Continue'
                & $python -B -m pip --isolated --disable-pip-version-check install --progress-bar raw --no-input --no-cache-dir --only-binary=:all: --target $ai --upgrade @PipArgs 2>&1 | ForEach-Object {
                    $line = "$_"
                    if ($line -match '^Downloading ([^- ]+)') {
                        $package = $Matches[1]
                        Show-RefineStatus "Downloading $package..."
                    } elseif ($line -match '^Progress (\d+) of (\d+)' -and [double]$Matches[2] -gt 0) {
                        $percent = [int](100 * [double]$Matches[1] / [double]$Matches[2])
                        [IO.File]::WriteAllText($status, "Downloading $package - $percent%")
                    } elseif ($line -like 'Installing collected packages*') {
                        Show-RefineStatus 'Unpacking local AI tools...'
                    }
                    [IO.File]::AppendAllText($log, $line + [Environment]::NewLine)
                }
                $code = $LASTEXITCODE
            } finally {
                $env:TMPDIR = $oldTempDir
                $env:TEMP = $oldTemp
                $env:TMP = $oldTmp
            }
            $ErrorActionPreference = 'Stop'
            if ($code -ne 0) { throw 'AI dependency installation failed.' }
        }
        # PyTorch from its own index alone (PyPI's Windows builds are CPU only and may be newer), then the rest from
        # PyPI without their dependencies, so nothing replaces it
        if ($torchIndex) {
            # a PyTorch that already works (an earlier texture build) is kept: only what is missing is fetched
            $torchCheck = 'cuda_dlls,torch' + $(if ($nvidia) { '; import torch; assert torch.cuda.is_available()' } else { '' })
            if (!(Test-RefinePython $python $torchCheck)) { Install-Packages @('--index-url', $torchIndex, 'torch', 'torchvision') }
            Install-Packages (@('--index-url', 'https://pypi.org/simple', '--no-deps', 'numpy==2.4.4') + $packages)
        } else {
            Install-Packages (@('--index-url', 'https://pypi.org/simple', 'numpy==2.4.4') + $packages)
        }
        # ONNX models: ONNX Runtime with DirectML, with its own dependencies (none of them PyTorch)
        if ($onnx) { Install-Packages @('--index-url', 'https://pypi.org/simple', 'onnxruntime-directml') }
        # with their own dependencies (none of them PyTorch), NumPy held at the runtime's version
        if ($aiPackages) { Install-Packages (@('--index-url', 'https://pypi.org/simple', 'numpy==2.4.4', 'pillow') + $aiPackages) }
        Show-RefineStatus 'Checking local tools...'
        if (!(Test-RefinePython $python $modules)) { throw 'Private runtime incomplete. See refine.log.' }
    }
    if ($SetupOnly) { Show-RefineStatus 'Ready'; exit 0 }
    Show-RefineStatus 'Starting refinement...'
    & $python -B -E -u @arguments
    exit $LASTEXITCODE
} catch {
    [IO.File]::AppendAllText($log, ($_ | Out-String))
    exit 1
} finally {
    $guard.Dispose()
}

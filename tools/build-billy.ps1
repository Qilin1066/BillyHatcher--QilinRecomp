# Builds billyhatcher in one go from the source, as Mario Kart QilinRecomp's
# build-mkdd.ps1: configures (the first time) with your disc image, lifts the
# game's code from it and builds the game. Run it again after a `git pull`: only
# what changed is rebuilt.
#
#   powershell -ExecutionPolicy Bypass -File tools\build-billy.ps1 [-Disc <image>] [-Run] [-Pull] [-ChooseDisc] [-Play]
#
# The disc is your own copy (USA, GEZE8P, revision 0) as an image: .iso, .gcm or
# .ciso. The build reads main.dol and the movie module from it (README.md).
#
# On Windows, "Play Billy Hatcher.bat" and "Update Billy Hatcher.bat" in the
# project's folder run it for you: double-click them. It needs Visual Studio
# 2022 17.10 or newer (with "Desktop development with C++") and finds its CMake
# and Git itself, from any window. With no -Disc it uses the disc it used last
# (build-game\disc-image.txt), else asks with a file picker. -Run starts the
# game after; -Pull fetches the latest code first; -Play starts it straight
# away if it's already built.
param(
    [string]$Disc = "",
    [switch]$Run,
    [switch]$Pull,
    [switch]$ChooseDisc,
    [switch]$Play      # start the game if it's built (Play Billy Hatcher.bat); else build it, then start it
)
$ErrorActionPreference = "Stop"
trap {   # any failure: say what in one red line, and end with an error code
    Write-Host ""
    Write-Host "Stopped: $_" -ForegroundColor Red
    exit 1
}
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build-game"
$discFile = Join-Path $build "disc-image.txt"
$wanted = "Billy Hatcher and the Giant Egg (USA)"   # recomp/src/dol.cpp's known build
$onWindows = ($PSVersionTable.PSEdition -eq "Desktop") -or $IsWindows   # Windows PowerShell 5.1 has no $IsWindows
$exe = if ($onWindows) { ".exe" } else { "" }

if ($Play -and -not $Disc -and -not $ChooseDisc -and -not $Pull) {
    $built = @((Join-Path $build "Release/billyhatcher$exe"), (Join-Path $build "billyhatcher$exe")) | Where-Object { Test-Path $_ -PathType Leaf } | Select-Object -First 1
    if ($built -and (Test-Path $discFile -PathType Leaf)) {
        $last = (Get-Content $discFile -Raw).Trim()
        if (-not (Test-Path -LiteralPath $last)) { throw "The remembered disc has moved ($last): use -ChooseDisc to select it again." }
        Start-Process -FilePath $built -ArgumentList "`"$last`"" -WorkingDirectory (Split-Path -Parent $built)
        exit 0
    }
    Write-Host "Billy Hatcher isn't built yet: building it now. The first build takes 10 to 40 minutes."
}
if ($Play) { $Run = $true }

function Invoke-Step([string]$what, [string]$program, [string[]]$arguments) {
    Write-Host "== $what" -ForegroundColor Cyan
    & $program @arguments
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE)" }
}

# CMake and Git: on the PATH, else the ones Visual Studio installs, else the usual places.
function Add-Tool([string]$name, [string[]]$folders) {
    if (Get-Command $name -ErrorAction SilentlyContinue) { return $true }
    foreach ($f in $folders) {
        if ($f -and (Test-Path (Join-Path $f "$name.exe"))) {
            $env:PATH = "$f;$env:PATH"
            return $true
        }
    }
    return $false
}
if ($onWindows) {
    $vs = ""
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) { $vs = & $vswhere -latest -products * -property installationPath | Select-Object -First 1 }
    $ide = if ($vs) { Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft" } else { "" }
    $haveCmake = Add-Tool "cmake" @($(if ($ide) { Join-Path $ide "CMake\CMake\bin" }), (Join-Path $env:ProgramFiles "CMake\bin"))
    $haveGit = Add-Tool "git" @((Join-Path $env:ProgramFiles "Git\cmd"), $(if ($ide) { Join-Path $ide "TeamFoundation\Team Explorer\Git\cmd" }))
    if (-not $vs) { throw "Visual Studio 2022 wasn't found. Install it (the free Community edition) with 'Desktop development with C++'." }
    if (-not $haveCmake) { throw "CMake wasn't found. In the Visual Studio Installer, add 'C++ CMake tools for Windows'." }
    if (-not $haveGit) { throw "Git wasn't found. Install Git for Windows (git-scm.com), or add 'Git for Windows' in the Visual Studio Installer." }
} elseif (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake isn't installed."
}

if ($Pull) {
    Write-Host "== Getting the latest code" -ForegroundColor Cyan
    & git -C $root pull --ff-only
    if ($LASTEXITCODE -ne 0) { throw "git pull failed (exit code $LASTEXITCODE). If you changed files in the project folder, that's why." }
}

# Ask for the disc image. "" if nothing was chosen.
function Select-Disc {
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.OpenFileDialog
    $dialog.Title = "Choose your Billy Hatcher and the Giant Egg disc image (.iso, .gcm, .ciso)"
    $dialog.Filter = "GameCube disc images (*.iso;*.gcm;*.ciso)|*.iso;*.gcm;*.ciso|All files (*.*)|*.*"
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { return "" }
    return $dialog.FileName
}
# What qilin identify says of a disc (the launcher's check): "" if it is the supported one, else why not.
function Test-Disc([string]$tool, [string]$path) {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = "Continue"   # Windows PowerShell 5.1 turns redirected error output into errors
    $text = & $tool identify $path --json --build $wanted 2>$null | Out-String
    $code = $LASTEXITCODE
    $ErrorActionPreference = $saved
    $answer = $null
    try { $answer = $text | ConvertFrom-Json } catch { }
    if ($code -eq 0 -and $answer -and $answer.ok) { return "" }
    if ($answer -and $answer.message) { return $answer.message }
    return "qilin identify failed (exit code $code)"
}

# Built for this PC's own processor (QILIN_NATIVE where the compiler takes it).
$configure = @("-S", $root, "-B", $build, "-DQILIN_NATIVE=ON")
if ($onWindows -and -not (Test-Path (Join-Path $build "CMakeCache.txt"))) { $configure += @("-G", "Visual Studio 17 2022", "-A", "x64") }
if (-not $onWindows) { $configure += "-DCMAKE_BUILD_TYPE=Release" }
Invoke-Step "Configuring" "cmake" $configure
Invoke-Step "Building the recompiler" "cmake" @("--build", $build, "--config", "Release", "--target", "qilin")
$qilin = @((Join-Path $build "Release/qilin$exe"), (Join-Path $build "qilin$exe")) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $qilin) { throw "built, but qilin$exe isn't where it should be" }

# The disc: the one used last, else ask (until one is the supported game).
if (-not $Disc -and -not $ChooseDisc -and (Test-Path $discFile)) { $Disc = (Get-Content $discFile -Raw).Trim() }
while ($true) {
    if ($Disc -and (Test-Path -LiteralPath $Disc -PathType Leaf)) {
        $why = Test-Disc $qilin $Disc
        if (-not $why) { break }
        Write-Host "$Disc can't be used: $why" -ForegroundColor Yellow
    } elseif ($Disc) {
        Write-Host "$Disc isn't a disc image there." -ForegroundColor Yellow
    }
    if (-not $onWindows) { throw "give the disc image with -Disc <.iso, .gcm or .ciso>" }
    $Disc = Select-Disc
    if (-not $Disc) { throw "no disc chosen" }
}
$Disc = (Resolve-Path -LiteralPath $Disc).Path
# The build reads main.dol and the movie module from the image (CMakeLists.txt's QILIN_DISC_IMAGE).
Invoke-Step "Configuring for the game" "cmake" ($configure + "-DQILIN_DISC_IMAGE=$Disc")
Invoke-Step "Building Billy Hatcher (the first time lifts and compiles the whole game: 10 to 40 minutes)" "cmake" @("--build", $build, "--config", "Release", "--target", "billyhatcher", "--parallel")
$game = @((Join-Path $build "Release/billyhatcher$exe"), (Join-Path $build "billyhatcher$exe")) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $game) { throw "built, but billyhatcher$exe isn't where it should be" }

# Remember the disc only once the game is built from it.
Set-Content -LiteralPath "$discFile.tmp" -Value $Disc -Encoding UTF8
Move-Item -LiteralPath "$discFile.tmp" -Destination $discFile -Force
Write-Host "Built: $game" -ForegroundColor Green
if ($Run) {
    Write-Host "Starting Billy Hatcher..."
    Start-Process -FilePath $game -ArgumentList "`"$Disc`"" -WorkingDirectory (Split-Path -Parent $game)
} else {
    Write-Host "Run it with:  & `"$game`" `"$Disc`""
}

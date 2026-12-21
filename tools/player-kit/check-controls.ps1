# Check controls and performance, as APB QilinRecomp's: "Check controls and
# performance.bat" runs this (in a download it is kit\check-controls.ps1, from
# a source checkout tools\player-kit\check-controls.ps1). It starts the game
# that is built (a download's work\BillyHatcher.exe, or the checkout's
# build-clang or build-game one) with the disc it remembers, logging every
# change of the buttons (BILLY_INPUT_LOG), the controller ports and rumble
# (BILLY_DEVICES_LOG) beside the game's own lines: the controllers found and
# connected, and every five seconds the frame times, the game's work a retrace,
# late retraces and the sound's buffers. All of it goes to a new folder under
# "Hardware checks", with a checklist to fill in. When the game ends it adds
# the settings (billy.ini), any F9 captures taken meanwhile, what the PC is
# (system.txt) and a summary of the five-second reports (performance.txt).
# Nothing is uploaded, and nothing in it comes from the disc.
#
#   check-controls.ps1 [-Game <exe>] [-Disc <image>] [-Reports <folder>] [-Seconds <n>] [-NoOpen] [-GameArgs <argument>...]
#   check-controls.ps1 -Summarise <log>     the performance summary of a game's log, printed
#
# -Seconds stops the game after that long and -NoOpen leaves the folder
# unopened (tests: with -GameArgs --offscreen nothing appears on screen).
#
# Keep this file ASCII-only and Windows PowerShell 5.1-compatible.
param(
    [string]$Game = "",
    [string]$Disc = "",
    [string]$Reports = "",
    [int]$Seconds = 0,
    [switch]$NoOpen,
    [string]$Summarise = "",
    [string[]]$GameArgs = @()
)
$ErrorActionPreference = "Stop"

# The five-second reports in a log (billyhatcher/src/vi.cpp, host/src/display.cpp's
# frame times): one line each, then the whole run's.
function Get-Summary([string]$log) {
    $rows = New-Object System.Collections.Generic.List[object]
    $row = $null
    $behind = 0
    $culture = [System.Globalization.CultureInfo]::InvariantCulture
    foreach ($text in [System.IO.File]::ReadAllLines($log)) {
        if ($text -match "^\S+: (\d+) retraces: (\d+) frame buffers shown") {
            if ($row) { $rows.Add($row) }
            $row = [ordered]@{ retraces = [int]$Matches[1]; shown = [int]$Matches[2]; fps = $null; low1 = $null; worst = $null;
                               work = $null; late4 = $null; behind = $null; sound_late = $null }
        } elseif (-not $row) {
        } elseif ($text -match "frame times \(last [\d.]+ s\): ([\d.]+) fps \(([\d.]+) ms\), 1% low ([\d.]+) fps, 0\.1% low ([\d.]+) fps, worst ([\d.]+) ms") {
            $row.fps = [double]::Parse($Matches[1], $culture); $row.low1 = [double]::Parse($Matches[3], $culture); $row.worst = [double]::Parse($Matches[5], $culture)
        } elseif ($text -match "the game's threads: ([\d.]+) ms of work a retrace") {
            $row.work = [double]::Parse($Matches[1], $culture)
        } elseif ($text -match "retraces on time: .*; (\d+) over 1 ms late, (\d+) over 4 ms; (\d+) a frame behind") {
            $row.late4 = [int]$Matches[2]; $row.behind = [int]$Matches[3]
        } elseif ($text -match "  sound: \d+ DMA buffers, [\d.]+ AX frames each, (\d+) late") {
            $row.sound_late = [int]$Matches[1]
        }
        if ($text -match "audio: \d+ ms behind") { ++$behind }
    }
    if ($row) { $rows.Add($row) }
    $out = New-Object System.Collections.Generic.List[string]
    $out.Add("Every five seconds (from the game's log):")
    $out.Add("retraces  fps     1% low  worst ms  game ms/retrace  retraces >4 ms late  a frame behind  sound buffers late")
    $show = { param($v, $format) if ($null -eq $v) { "-" } else { $v.ToString($format, $culture) } }
    foreach ($r in $rows) {
        $out.Add(("{0,8}  {1,-6}  {2,-6}  {3,-8}  {4,-15}  {5,-19}  {6,-14}  {7}" -f $r.retraces, (& $show $r.fps "0.0"), (& $show $r.low1 "0.0"),
            (& $show $r.worst "0.0"), (& $show $r.work "0.00"), (& $show $r.late4 "0"), (& $show $r.behind "0"), (& $show $r.sound_late "0")))
    }
    $out.Add("")
    $works = @($rows | Where-Object { $null -ne $_.work } | ForEach-Object { $_.work } | Sort-Object)
    $fpss = @($rows | Where-Object { $null -ne $_.fps } | ForEach-Object { $_.fps } | Sort-Object)
    $worsts = @($rows | Where-Object { $null -ne $_.worst } | ForEach-Object { $_.worst } | Sort-Object)
    $out.Add("Reports: $($rows.Count) ($($rows.Count * 5) s)")
    if ($works.Count) {
        $mean = ($works | Measure-Object -Average).Average
        $out.Add("The game's threads, ms of work a retrace (16.68 ms is all of one): median " + $works[[int][math]::Floor($works.Count / 2)].ToString("0.00", $culture) +
                 ", mean " + $mean.ToString("0.00", $culture) + ", most " + $works[-1].ToString("0.00", $culture))
    }
    if ($fpss.Count) {
        $out.Add("Frames a second (pictures shown): median " + $fpss[[int][math]::Floor($fpss.Count / 2)].ToString("0.0", $culture) +
                 ", lowest " + $fpss[0].ToString("0.0", $culture) + "; the worst frame " + $worsts[-1].ToString("0.0", $culture) + " ms")
    }
    $late = [int]($rows | ForEach-Object { if ($_.late4) { $_.late4 } else { 0 } } | Measure-Object -Sum).Sum
    $sound = [int]($rows | ForEach-Object { if ($_.sound_late) { $_.sound_late } else { 0 } } | Measure-Object -Sum).Sum
    $out.Add("Retraces over 4 ms late: $late; sound buffers late: $sound; the sound skipping ahead: $behind time(s)")
    return $out
}

if ($Summarise) {
    # (A relative path is PowerShell's current folder's: .NET's ReadAllLines would take the process's,
    # which a cd in the window doesn't change.)
    if (-not (Test-Path -LiteralPath $Summarise -PathType Leaf)) { Write-Host "No log at $Summarise" -ForegroundColor Red; exit 1 }
    Get-Summary (Resolve-Path -LiteralPath $Summarise).ProviderPath | ForEach-Object { Write-Output $_ }
    exit 0
}

function Stop-Check([string]$why) {
    Write-Host $why -ForegroundColor Red
    exit 1
}

# Where this is: a download's kit\, or a checkout's tools\player-kit.
$here = $PSScriptRoot
$download = (Split-Path -Leaf $here) -eq "kit"
$top = if ($download) { Split-Path -Parent $here } else { Split-Path -Parent (Split-Path -Parent $here) }
$data = if ($env:BILLY_SAVE_DIR) { $env:BILLY_SAVE_DIR } elseif ($env:QILIN_SAVE_DIR) { $env:QILIN_SAVE_DIR } else { Join-Path $env:LOCALAPPDATA "qilin\billy" }

# The game, and the disc it was built for.
$discFiles = @(Join-Path $data "launcher-disc.txt")
if (-not $Game) {
    if ($download) {
        $Game = Join-Path $top "work\BillyHatcher.exe"
    } else {
        foreach ($candidate in @("build-clang\billyhatcher.exe", "build-game\Release\billyhatcher.exe", "build-game\billyhatcher.exe")) {
            $path = Join-Path $top $candidate
            if (Test-Path -LiteralPath $path -PathType Leaf) {
                $Game = $path
                $folder = Split-Path -Parent $path
                if ((Split-Path -Leaf $folder) -eq "Release") { $folder = Split-Path -Parent $folder }
                $discFiles = @((Join-Path $folder "disc-image.txt")) + $discFiles   # (what build-billy.ps1 built it from)
                break
            }
        }
    }
}
if (-not $Game -or -not (Test-Path -LiteralPath $Game -PathType Leaf)) {
    if ($download) { Stop-Check "Billy Hatcher isn't built yet. Double-click ""Play Billy Hatcher.exe"" first: choose your disc and let it build the game, then run this again." }
    Stop-Check "Billy Hatcher isn't built yet. Double-click ""Play Billy Hatcher.bat"" first and let it build the game, then run this again."
}
if (-not $Disc) {
    foreach ($file in $discFiles) {
        if (Test-Path -LiteralPath $file -PathType Leaf) {
            $first = @(Get-Content -LiteralPath $file -Encoding UTF8 | Where-Object { $_.Trim() } | Select-Object -First 1)
            if ($first.Count) { $Disc = $first[0].Trim(); break }
        }
    }
}
if (-not $Disc) { Stop-Check "No disc is remembered: start the game once with Play Billy Hatcher, then run this again." }
if (-not (Test-Path -LiteralPath $Disc -PathType Leaf)) { Stop-Check "The disc remembered isn't there any more ($Disc): choose it again in Play Billy Hatcher." }
# Full paths: the game starts in its own folder (a -Disc relative to this window's folder would be
# looked for there), and .NET's process start takes a relative -Game from the process's folder.
$Game = (Resolve-Path -LiteralPath $Game).ProviderPath
$Disc = (Resolve-Path -LiteralPath $Disc).ProviderPath

# The folder for this check.
if (-not $Reports) { $Reports = Join-Path $top ("Hardware checks\" + (Get-Date -Format "yyyyMMdd-HHmmss")) }
New-Item -ItemType Directory -Force -Path $Reports | Out-Null
$Reports = (Resolve-Path -LiteralPath $Reports).ProviderPath   # (.Path of a network share is "Microsoft.PowerShell.Core\FileSystem::\\server\...")
$version = "unknown"
if ($download -and (Test-Path -LiteralPath (Join-Path $here "VERSION"))) {
    $version = (Get-Content -LiteralPath (Join-Path $here "VERSION") | Select-Object -First 1).Trim()
} elseif (-not $download -and (Get-Command git -ErrorAction SilentlyContinue)) {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $described = & git -C $top describe --tags --always --dirty 2>$null
    $ErrorActionPreference = $saved
    if ($LASTEXITCODE -eq 0 -and $described) { $version = "$described (built from the source)" }
}

$checklist = @(
    "Billy Hatcher hardware check - version $version",
    "",
    "1. Test one controller at a time. In the menu (F1 or Esc; Back + Start on a controller),",
    "   Controls: check it is the one playing port 1, and note its name as the menu shows it.",
    "2. In the game, press every button once, slowly: A, B, X, Y, Z, L and R (fully, then lightly),",
    "   Start, the four directions of the control pad. Move the stick and the C stick all the",
    "   way round. Each change is logged: note any that does nothing or the wrong thing.",
    "3. Rumble: roll the egg into something or take a hit. Note whether it rumbles.",
    "4. Unplug the controller and plug it in again (or switch it off and on) while playing,",
    "   then keep playing. Open the menu and close it again; Alt-Tab away and back.",
    "5. Press F3 for the frame times, top left. Play a stage for at least two minutes with your",
    "   usual settings. Where it stutters or the sound breaks up, press F9 straight away (it",
    "   captures the next frames) and note about when.",
    "6. Quit the game normally (close its window). The log, your settings, the captures and",
    "   two summaries are then saved in this folder.",
    "",
    "Fill these in, then send this folder's files with your report:",
    "Controller (name, wired / wireless / Bluetooth, any adapter):",
    "Buttons and sticks correct:",
    "Rumble correct:",
    "Unplugging, the menu and Alt-Tab correct:",
    "Display (refresh rate, full screen or window):",
    "Stutters or sound gaps, and about when:",
    "",
    "billy-log.txt names your controllers and graphics card, and the disc's path; system.txt your",
    "Windows version, processor and graphics driver. Review them before sharing publicly. Nothing",
    "here is made from the game's data.")
Set-Content -LiteralPath (Join-Path $Reports "checklist.txt") -Value $checklist -Encoding ASCII
$checklist | ForEach-Object { Write-Host $_ }

# What the PC is.
$system = New-Object System.Collections.Generic.List[string]
$system.Add("Billy Hatcher QilinRecomp $version")
$system.Add("game: $Game")
try {
    $os = Get-CimInstance Win32_OperatingSystem
    $system.Add("Windows: $($os.Caption) $($os.Version), $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1)) GB of memory")
    foreach ($cpu in @(Get-CimInstance Win32_Processor)) { $system.Add("processor: $($cpu.Name.Trim()), $($cpu.NumberOfCores) cores, $($cpu.NumberOfLogicalProcessors) threads") }
    foreach ($gpu in @(Get-CimInstance Win32_VideoController)) {
        $system.Add("graphics: $($gpu.Name), driver $($gpu.DriverVersion), $($gpu.CurrentHorizontalResolution)x$($gpu.CurrentVerticalResolution) at $($gpu.CurrentRefreshRate) Hz")
    }
} catch {
    $system.Add("(the system's details couldn't be read: $_)")
}
Set-Content -LiteralPath (Join-Path $Reports "system.txt") -Value $system -Encoding UTF8

# The game, logging the controls (host/src/display.cpp, billyhatcher/src/pad.cpp).
Write-Host ""
Write-Host "Starting Billy Hatcher. Reports go to: $Reports"
$env:BILLY_INPUT_LOG = "1"
$env:BILLY_DEVICES_LOG = "1"
$started = Get-Date
$log = Join-Path $Reports "billy-log.txt"
# (Not Start-Process: it takes a folder's brackets for a wildcard.)
$info = New-Object System.Diagnostics.ProcessStartInfo
$info.FileName = $Game
$info.Arguments = ((@($GameArgs) + @($Disc)) | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -join " "
$info.WorkingDirectory = Split-Path -Parent $Game
$info.UseShellExecute = $false
$info.RedirectStandardError = $true
$info.RedirectStandardOutput = $true
$files = @([System.IO.File]::Create($log), [System.IO.File]::Create((Join-Path $Reports "output.txt")))
$process = [System.Diagnostics.Process]::Start($info)
$copies = @($process.StandardError.BaseStream.CopyToAsync($files[0]), $process.StandardOutput.BaseStream.CopyToAsync($files[1]))
if ($Seconds -gt 0) {
    if (-not $process.WaitForExit($Seconds * 1000)) { $process.Kill(); $process.WaitForExit() }
} else {
    $process.WaitForExit()
}
[void][System.Threading.Tasks.Task]::WaitAll($copies, 10000)
$files | ForEach-Object { $_.Dispose() }
$code = $process.ExitCode

# What the run left: its settings, the captures taken during it, the summary.
$settings = Join-Path $data "billy.ini"
if (Test-Path -LiteralPath $settings) { Copy-Item -LiteralPath $settings -Destination (Join-Path $Reports "billy.ini") }
$captures = Join-Path $data "captures"
if (Test-Path -LiteralPath $captures) {
    Get-ChildItem -LiteralPath $captures -File | Where-Object { $_.LastWriteTime -ge $started } |
        ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $Reports }
}
$summary = @(Get-Summary $log)
$presses = @(Select-String -LiteralPath $log -Pattern "input: buttons").Count
$found = @(Select-String -LiteralPath $log -Pattern "controllers: ") | ForEach-Object { $_.Line }
$summary += @("", "Button changes logged: $presses", "Controllers:") + @($found | ForEach-Object { "  $_" })
Set-Content -LiteralPath (Join-Path $Reports "performance.txt") -Value $summary -Encoding UTF8
Write-Host ""
$summary | Select-Object -Last 8 | ForEach-Object { Write-Host $_ }
if (-not $NoOpen) { Start-Process explorer.exe -ArgumentList "`"$Reports`"" }
if ($code -ne 0 -and $Seconds -le 0) {
    Write-Host "Billy Hatcher stopped with code $($code): see billy-log.txt in $Reports." -ForegroundColor Yellow
    exit $code
}
exit 0

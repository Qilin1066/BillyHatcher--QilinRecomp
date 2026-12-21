# Parse the source tree's PowerShell scripts on every machine with PowerShell,
# without game files (as Mario Kart QilinRecomp's).
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
foreach ($relative in @("tools/build-billy.ps1", "tools/player-kit/check-controls.ps1")) {
    $tokens = $null
    $parseErrors = $null
    $null = [System.Management.Automation.Language.Parser]::ParseFile(
        (Join-Path $root $relative), [ref]$tokens, [ref]$parseErrors)
    if ($parseErrors.Count) {
        throw "${relative}: $($parseErrors | Out-String)"
    }
    # A path given to these by position (-Path) is a wildcard pattern: a checkout or a disc in a
    # folder named with brackets ("Games [GC]") then matches nothing, and the build is never found.
    $script = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $root $relative), [ref]$null, [ref]$null)
    $commands = $script.FindAll({ param($node) $node -is [System.Management.Automation.Language.CommandAst] }, $true)
    foreach ($command in $commands) {
        if (@("Test-Path", "Get-Content", "Remove-Item", "Copy-Item", "Move-Item", "Set-Content") -notcontains $command.GetCommandName()) { continue }
        $literal = @($command.CommandElements | Where-Object {
            $_ -is [System.Management.Automation.Language.CommandParameterAst] -and $_.ParameterName -eq "LiteralPath" })
        if (-not $literal.Count) { throw "${relative}:$($command.Extent.StartLineNumber): $($command.Extent.Text): give the path with -LiteralPath" }
    }
    Write-Host "Parsed $relative"
}

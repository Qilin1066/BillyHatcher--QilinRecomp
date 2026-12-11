param([Parameter(Mandatory=$true)][string]$Output)
$ErrorActionPreference = 'Stop'
$compiler = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
if (!(Test-Path -LiteralPath $compiler)) { throw 'The Windows .NET Framework C# compiler was not found.' }
$destination = [IO.Path]::GetFullPath($Output)
[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination)) | Out-Null
$icon = Join-Path $PSScriptRoot '../launcher/launcher.ico'
$iconFlags = @()
if (Test-Path -LiteralPath $icon) { $iconFlags = @("/win32icon:$icon") }
& $compiler /nologo /codepage:65001 /target:winexe /platform:anycpu /optimize+ /warnaserror+ @iconFlags "/out:$destination" /reference:System.Windows.Forms.dll /reference:System.Drawing.dll /reference:System.Web.Extensions.dll /reference:System.IO.Compression.dll /reference:System.IO.Compression.FileSystem.dll (Join-Path $PSScriptRoot 'AndroidBuilder.cs')
if ($LASTEXITCODE -ne 0) { throw 'Building the Android desktop window failed.' }

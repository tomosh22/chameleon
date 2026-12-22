<#
.SYNOPSIS
  Collects what the vendor needs to look into a problem with Chameleon into one zip on this computer. Nothing is sent: you decide
  whether to attach the file to a mail, and can look into it first.

.DESCRIPTION
  In the zip: versions (Chameleon, Windows, Visual Studio, compilers on PATH), the state of the licence (never the key), whether
  the installed files are unchanged, the running broker's `status`, crash dumps of cml_broker and cml_ui, and the files you name.
  Crash dumps hold the program's stacks and can contain paths and symbol names of your project; -NoDumps leaves them out.
  Not in it: source code, your program, environment variables.

.EXAMPLE
  .\cml-support.ps1 -Log broker.log
#>
[CmdletBinding()]
param(
    [string[]]$Log = @(),                 # more files to put in, for example the file of `cml_broker --log`
    [string]$OutDir = (Get-Location).Path,
    [switch]$NoDumps
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$broker = Join-Path $root 'bin\cml_broker.exe'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$work = Join-Path ([IO.Path]::GetTempPath()) "chameleon-support-$stamp"
New-Item -ItemType Directory -Force -Path $work | Out-Null

# One failing part must not cost the others: its error goes into the file instead.
function Part([string]$name, [scriptblock]$collect) {
    try { $text = (& $collect 2>&1 | Out-String) } catch { $text = "could not be collected: $($_.Exception.Message)" }
    Set-Content -Path (Join-Path $work $name) -Value $text -Encoding utf8
}

Part 'versions.txt' {
    if (Test-Path $broker) { & $broker --version } else { "no cml_broker.exe in $root" }
    "installed in: $root"
    $os = Get-CimInstance Win32_OperatingSystem
    "windows: $($os.Caption) $($os.Version) $($os.OSArchitecture)"
    "powershell: $($PSVersionTable.PSVersion)"
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        & $vswhere -all -products '*' -format json | ConvertFrom-Json | ForEach-Object {
            "visual studio: $($_.displayName) $($_.installationVersion)"
            Get-ChildItem (Join-Path $_.installationPath 'VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue | ForEach-Object { "  toolset $($_.Name)" }
        }
    }
    foreach ($tool in 'cl', 'clang-cl', 'link', 'lld-link', 'cmake', 'ninja') {
        $c = Get-Command "$tool.exe" -ErrorAction SilentlyContinue
        if ($c) { "$tool`: $($c.Source) $($c.Version)" }
    }
}
Part 'license.txt' { & $broker license status --json }
Part 'files.txt' {
    $bad = 0; $count = 0
    foreach ($line in Get-Content (Join-Path $root 'MANIFEST.txt')) {
        if ($line -match '^([0-9a-f]{64})  (.+)$') {
            $count++
            $file = Join-Path $root $Matches[2]
            if (-not (Test-Path $file)) { $bad++; "missing: $($Matches[2])" }
            elseif ((Get-FileHash -Algorithm SHA256 $file).Hash.ToLowerInvariant() -ne $Matches[1]) { $bad++; "changed: $($Matches[2])" }
        }
    }
    "$bad of $count files differ from MANIFEST.txt"
}
Part 'status.json' { & (Join-Path $PSScriptRoot 'cml-reload.ps1') -Command status -TimeoutMs 10000 6>&1 }

if (-not $NoDumps -and $env:LOCALAPPDATA) {
    $crashes = Join-Path $env:LOCALAPPDATA 'Chameleon\crashes'
    if (Test-Path $crashes) {
        New-Item -ItemType Directory -Force -Path (Join-Path $work 'crashes') | Out-Null
        Get-ChildItem $crashes -Filter '*.dmp' -File | Copy-Item -Destination (Join-Path $work 'crashes')
    }
}
foreach ($f in $Log) {
    # A running broker holds its log open for writing; Copy-Item reads it all the same.
    if (Test-Path -PathType Leaf $f) { Copy-Item $f $work } else { Write-Host "not found, left out: $f" }
}

$zip = Join-Path $OutDir "chameleon-support-$stamp.zip"
Compress-Archive -Path (Join-Path $work '*') -DestinationPath $zip
Write-Host 'Collected:'
Get-ChildItem -Recurse -File $work | ForEach-Object { Write-Host ('  {0}  ({1} bytes)' -f $_.FullName.Substring($work.Length + 1), $_.Length) }
Remove-Item -Recurse -Force $work
Write-Host "Written to $zip. Nothing was sent; look into it before you do."
Write-Output $zip

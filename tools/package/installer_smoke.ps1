<#
.SYNOPSIS
  Installs the setup.exe silently, uses it, refuses to replace files in use, uninstalls it. For a machine without a Chameleon installation.
  Prints  CML-SETUP <what>=ok ; a failure prints CML-SETUP FAIL and exits 1.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Setup,
    [string]$Work = (Join-Path ([IO.Path]::GetTempPath()) 'cml-setup-smoke')
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
function Fail([string]$what) { Write-Host "CML-SETUP FAIL $what"; exit 1 }
function Note([string]$what) { Write-Host "CML-SETUP $what=ok" }
$uninstallKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Chameleon'
$cmakeKey = 'HKCU:\Software\Kitware\CMake\Packages\Chameleon'
if (Test-Path $uninstallKey) { Fail 'Chameleon is installed on this machine already' }
if (Test-Path $Work) { Remove-Item -Recurse -Force $Work }
$dir = Join-Path $Work 'install dir'
New-Item -ItemType Directory -Force -Path $Work | Out-Null

# /D= must be last and takes no quotes, also when the path has spaces.
function Install([string]$to) { return (Start-Process -FilePath $Setup -ArgumentList "/S /D=$to" -Wait -PassThru).ExitCode }
function Test-Manifest {
    $bad = 0; $count = 0
    foreach ($line in Get-Content (Join-Path $dir 'MANIFEST.txt')) {
        if ($line -match '^([0-9a-f]{64})  (.+)$') {
            $count++
            $file = Join-Path $dir $Matches[2]
            if (-not (Test-Path $file) -or (Get-FileHash -Algorithm SHA256 $file).Hash.ToLowerInvariant() -ne $Matches[1]) { $bad++; Write-Host "  differs: $($Matches[2])" }
        }
    }
    if ($bad -ne 0 -or $count -lt 20) { Fail "$bad of $count installed files differ from the manifest" }
}

$foreign = Join-Path $Work 'somebody else'
New-Item -ItemType Directory -Force -Path (Join-Path $foreign 'bin') | Out-Null
Set-Content -Path (Join-Path $foreign 'bin\theirs.txt') -Value 'x'
$code = Install $foreign
if ($code -ne 2 -or -not (Test-Path (Join-Path $foreign 'bin\theirs.txt')) -or (Test-Path (Join-Path $foreign 'lib'))) { Fail "installing over somebody else's folder: exit $code" }
Note 'foreign-folder-refused'

$code = Install $dir
if ($code -ne 0) { Fail "setup exited with $code" }
Test-Manifest
$entry = Get-ItemProperty $uninstallKey
if ($entry.InstallLocation -ne $dir -or -not $entry.DisplayVersion) { Fail 'the entry in the Apps list is wrong' }
if (-not (Test-Path (Join-Path ([Environment]::GetFolderPath('Programs')) 'Chameleon\Chameleon.lnk'))) { Fail 'no Start menu link' }
Note 'install'

# find_package(Chameleon) without any path: CMake's user package registry.
$source = Join-Path $Work 'hello'
Copy-Item -Recurse (Join-Path $dir 'examples\hello') $source
& cmake -S $source -B (Join-Path $Work 'hello-build') -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
if ($LASTEXITCODE -ne 0) { Fail 'find_package(Chameleon) did not find the installation' }
& cmake --build (Join-Path $Work 'hello-build')
if ($LASTEXITCODE -ne 0) { Fail 'the example does not build against the installation' }
Note 'find-package'

$env:CML_PIPE_NAME = '\\.\pipe\cml_setup_agent_' + [Guid]::NewGuid().ToString('N')
$env:CML_CONTROL_PIPE = '\\.\pipe\cml_setup_control_' + [Guid]::NewGuid().ToString('N')
$broker = Start-Process -FilePath (Join-Path $dir 'bin\cml_broker.exe') -PassThru -WindowStyle Hidden -ArgumentList '--headless'
Start-Sleep -Seconds 1
try {
    $code = Install $dir
    if ($code -ne 2) { Fail "setup over a running broker exited with $code instead of 2" }
    Test-Manifest
} finally { $broker.Kill(); $broker.WaitForExit() }
Note 'in-use-refused'
$code = Install $dir
if ($code -ne 0) { Fail "installing over the same version exited with $code" }
Test-Manifest
Note 'reinstall'

# A support bundle from the installed tree.
$bundle = & (Join-Path $dir 'scripts\cml-support.ps1') -OutDir $Work | Select-Object -Last 1
if (-not (Test-Path $bundle)) { Fail 'cml-support.ps1 wrote no zip' }
Expand-Archive -Path $bundle -DestinationPath (Join-Path $Work 'bundle')
if ((Get-Content -Raw (Join-Path $Work 'bundle\files.txt')) -notmatch '^0 of \d+ files differ') { Fail 'the support bundle reports changed files' }
if ((Get-Content -Raw (Join-Path $Work 'bundle\versions.txt')) -notmatch 'cml_broker \d') { Fail 'the support bundle has no version' }
Note 'support-bundle'

Set-Content -Path (Join-Path $dir 'mine.txt') -Value 'x'
Start-Process -FilePath (Join-Path $dir 'uninstall.exe') -ArgumentList '/S' -Wait
for ($i = 0; $i -lt 60 -and (Test-Path $uninstallKey); $i++) { Start-Sleep -Milliseconds 500 }  # the uninstaller goes on from a copy in %TEMP%
Start-Sleep -Seconds 1
if ((Test-Path $uninstallKey) -or (Test-Path 'HKCU:\Software\Chameleon') -or (Test-Path $cmakeKey)) { Fail 'the uninstaller left registry entries' }
$left = @(Get-ChildItem -Recurse -File $dir | ForEach-Object { $_.Name })
if ("$left" -ne 'mine.txt') { Fail "after uninstalling, the folder holds: $($left -join ', ')" }
if (Test-Path (Join-Path ([Environment]::GetFolderPath('Programs')) 'Chameleon')) { Fail 'the Start menu folder is still there' }
Note 'uninstall'
Write-Host 'CML-SETUP RESULT=PASS'
exit 0

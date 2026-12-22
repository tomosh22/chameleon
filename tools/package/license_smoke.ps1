<#
.SYNOPSIS
  Licensing of a packaged broker, end to end (ADR-0050): trial, ended trial, refusal, installing a key into a RUNNING broker, removal.

.DESCRIPTION
  Works on its own %APPDATA% and %PROGRAMDATA%, so it neither sees nor changes a real licence. -PrivateKey is the key whose public
  half the package was built with (a throwaway pair in CI). Prints  CML-LICENCE <what>=ok ; a failure prints CML-LICENCE FAIL and exits 1.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$PrivateKey,
    [string]$Work = (Join-Path ([IO.Path]::GetTempPath()) 'cml-licence-smoke')
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
$script:brokerProc = $null
function Stop-Broker { if ($script:brokerProc -and -not $script:brokerProc.HasExited) { $script:brokerProc.Kill(); $script:brokerProc.WaitForExit() }; $script:brokerProc = $null }
function Fail([string]$what) {
    Write-Host "CML-LICENCE FAIL $what"
    Stop-Broker
    Get-ChildItem $Work -Filter '*.log' -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "--- $($_.Name)"; Get-Content $_.FullName -Tail 30 }
    exit 1
}
function Note([string]$what) { Write-Host "CML-LICENCE $what=ok" }

$broker = Join-Path $Root 'bin\cml_broker.exe'
$tool = Join-Path $PSScriptRoot '..\licensing\license.mjs'
if (Test-Path $Work) { Remove-Item -Recurse -Force $Work }
New-Item -ItemType Directory -Force -Path (Join-Path $Work 'appdata\Chameleon'), (Join-Path $Work 'programdata') | Out-Null
$env:APPDATA = Join-Path $Work 'appdata'
$env:PROGRAMDATA = Join-Path $Work 'programdata'
$env:CML_LICENSE_KEY = $null
$env:CML_LICENSE_FILE = $null
$env:CML_PIPE_NAME = '\\.\pipe\cml_licence_agent_' + [Guid]::NewGuid().ToString('N')
$env:CML_CONTROL_PIPE = '\\.\pipe\cml_licence_control_' + [Guid]::NewGuid().ToString('N')

function New-Key([string]$file, [string[]]$dates) {
    & node $tool issue --key $PrivateKey --id 'CI-1' --holder 'Smoke & Söhne Ltd' --plan team --seats 2 @dates --out (Join-Path $Work $file) | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "license.mjs could not issue $file" }
    return (Join-Path $Work $file)
}
# Runs `cml_broker license ... --json`; checks the exit code and returns the answer.
function Licence([int]$expected, [string[]]$arguments) {
    $text = (& $broker license @arguments --json | Out-String)
    if ($LASTEXITCODE -ne $expected) { Fail "license $($arguments -join ' '): exit code $LASTEXITCODE instead of $expected; $text" }
    return ($text | ConvertFrom-Json)
}
function Control([string]$command) {
    $text = (& (Join-Path $Root 'scripts\cml-reload.ps1') -Command $command -TimeoutMs 20000 6>&1 | Out-String)
    return @{ Exit = $LASTEXITCODE; Text = $text }
}
function Start-Broker([string]$log) {
    $script:brokerProc = Start-Process -FilePath $broker -PassThru -WindowStyle Hidden -ArgumentList @('--headless', '--log', (Join-Path $Work $log))
    for ($i = 0; $i -lt 60; $i++) {
        if ($script:brokerProc.HasExited) { Fail "the broker exited with code $($script:brokerProc.ExitCode)" }
        $r = Control 'status'
        if ($r.Exit -eq 0) { return $r.Text }
        Start-Sleep -Milliseconds 300
    }
    Fail "the broker did not answer: $($r.Text)"
}

$trialFile = Join-Path $env:APPDATA 'Chameleon\trial.json'
$s = Licence 0 @('status')
if (-not $s.enforced -or $s.state -ne 'trial') { Fail "a fresh installation is '$($s.state)', enforced=$($s.enforced)" }
if (Test-Path $trialFile) { Fail 'looking at the licence began the trial' }
$text = Start-Broker 'trial.log'
if ($text -notmatch '"state"\s*:\s*"trial"') { Fail "status does not report the trial: $text" }
if (-not (Test-Path $trialFile)) { Fail 'the first start of the broker did not begin the trial' }
Stop-Broker
Note 'trial'

Set-Content -NoNewline -Path $trialFile -Value '{"started":"2020-01-01"}'
$s = Licence 1 @('status')
if ($s.state -ne 'refused' -or $s.id -ne 'CML5998') { Fail "an ended trial is '$($s.state)' $($s.id)" }
$text = Start-Broker 'refused.log'
if ($text -notmatch '"state"\s*:\s*"refused"') { Fail "status does not report the refusal: $text" }
$r = Control 'reload'
if ($r.Exit -ne 1 -or $r.Text -notmatch 'CML5998') { Fail "reload without a licence: exit $($r.Exit), $($r.Text)" }
Note 'refused'

$old = Licence 1 @('install', (New-Key 'old.key' @('--expires', '2020-12-31')))
if ($old.id -ne 'CML5998') { Fail "an expired key: $($old.id)" }
$bad = Licence 1 @('install', 'CML1.bm90.YWtleQ')
if ($bad.id -ne 'CML5988') { Fail "a forged key: $($bad.id)" }
$tooOld = Licence 1 @('install', (New-Key 'perpetual-old.key' @('--updates-until', '2020-12-31')))
if ($tooOld.id -ne 'CML5998') { Fail "a perpetual key for older releases: $($tooOld.id)" }
Note 'bad-keys'

$year = (Get-Date).Year + 1
$s = Licence 0 @('install', (New-Key 'good.key' @('--expires', "$year-12-31")))
if ($s.state -ne 'licensed' -or $s.ends -ne "$year-12-31") { Fail "after installing: '$($s.state)' until '$($s.ends)'" }
$r = Control 'reload'
if ($r.Exit -ne 1 -or $r.Text -notmatch 'CML5300') { Fail "the running broker did not take the licence (expected CML5300, no program): $($r.Text)" }
Note 'install-into-running-broker'

if (-not (Licence 0 @('remove')).removed) { Fail 'remove found nothing' }
$r = Control 'reload'
if ($r.Text -notmatch 'CML5300') { Fail "a broker that was allowed began to refuse: $($r.Text)" }
Stop-Broker
$null = Start-Broker 'again.log'
$r = Control 'reload'
if ($r.Text -notmatch 'CML5998') { Fail "a new broker without the licence reloads: $($r.Text)" }
Stop-Broker
Note 'remove'

$env:CML_LICENSE_KEY = (Get-Content -Raw (New-Key 'perpetual.key' @('--updates-until', "$year-12-31"))).Trim()
$s = Licence 0 @('status')
if ($s.state -ne 'licensed' -or $s.PSObject.Properties.Name -contains 'ends') { Fail "CML_LICENSE_KEY with a perpetual licence: '$($s.state)'" }
Note 'environment-key'
Write-Host 'CML-LICENCE RESULT=PASS'
exit 0

# WP-66 probe (R-65), temporary: removed from the branch with spike/wp66/ once the data is read (docs/wp/WP-66.md names the run).
# Builds the cases of WP-53 (tests/unit/bind/wp53/src + spike/wp66/cases), WP-56, WP-57 and WP-60 (tests/unit/bind/wp60/src +
# spike/wp66/cases60) with cl /O2 /Ob2 /Z7, links each old image twice (link /DEBUG:FULL /OPT:REF /OPT:ICF, and /OPT:NOREF
# /OPT:NOICF), and prints for every case:
#   POS lines        every data record of the case's module with the scopes around it (procedure > inline site > block), read
#                    from llvm-pdbutil's dump (the parent/end offsets), and every S_COMPILE3 version string;
#   the full module dump of the old image and the patch object's CodeView (llvm-readobj), each in a collapsed group;
#   the planner of this commit (plan.exe): records, proc_statics, proc_inlinees, decisions, proofs, verdict.
# The images, PDBs and patch objects are collected under <Out>\inputs (the unit tests' inputs).
param(
  [Parameter(Mandatory = $true)][string]$Out,
  [Parameter(Mandatory = $true)][string]$Plan,
  [Parameter(Mandatory = $true)][string]$PdbUtil
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..')).Path
$ReadObj = Join-Path (Split-Path -Parent $PdbUtil) 'llvm-readobj.exe'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$inputs = Join-Path $Out 'inputs'
New-Item -ItemType Directory -Force -Path $inputs | Out-Null
$stubs = Join-Path $Out 'crt_stubs.obj'
& cl /nologo /O2 /Oi- /GS- /Z7 /TC /c /W0 "$repo\spike\wp66\crt_stubs.c" "/Fo$stubs"
if ($LASTEXITCODE -ne 0) { throw 'crt_stubs.c' }

function Show-Positions([string[]]$lines, [string]$label) {
  # Scope openers carry "end = <offset>" on the line after their header; S_END, S_INLINESITE_END and S_PROC_ID_END close them.
  $stack = New-Object System.Collections.ArrayList
  for ($i = 0; $i -lt $lines.Count; $i++) {
    $l = $lines[$i]
    if ($l -notmatch '^\s*(\d+) \| (S_\w+) \[size = \d+\](.*)$') { continue }
    $off = $Matches[1]; $kind = $Matches[2]; $rest = $Matches[3].Trim()
    $next = if ($i + 1 -lt $lines.Count) { $lines[$i + 1].Trim() } else { '' }
    switch -regex ($kind) {
      '^S_COMPILE3$' { Write-Host "POS $label compile: $next" }
      '^S_(G|L)PROC32(_ID)?$' { [void]$stack.Add("$kind $rest") }
      '^S_BLOCK32$' { [void]$stack.Add("block@$off") }
      '^S_INLINESITE2?$' {
        $who = if ($next -match 'inlinee = (0x[0-9A-Fa-f]+ \([^)]*\)+)') { $Matches[1] } else { $next }
        $range = if ($next -match '(parent = \d+, end = \d+)') { $Matches[1] } else { '' }
        [void]$stack.Add(("site@{0}[{1}; {2}]" -f $off, $who, $range))
      }
      '^S_(THUNK32|SEPCODE|WITH32)$' { [void]$stack.Add("$kind@$off") }
      '^S_(END|INLINESITE_END|PROC_ID_END)$' { if ($stack.Count -gt 0) { $stack.RemoveAt($stack.Count - 1) } }
      '^S_(L|G)(DATA|THREAD)32$' {
        $chain = if ($stack.Count -gt 0) { ($stack -join ' > ') } else { '<module>' }
        Write-Host "POS $label @$off $kind $rest | $next | in: $chain"
      }
    }
  }
}

function Invoke-Case([string]$set, [string]$dir, [string]$c, [string]$support, [string[]]$flags, [string]$ext) {
  Write-Host "=== $set $c"
  & cl @flags "$dir\$c.old.$ext" "/Fo$dir\$c.old.obj" 2>&1 | Out-Null
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR compile $c.old"; & cl @flags "$dir\$c.old.$ext" "/Fo$dir\$c.old.obj"; return }
  & cl @flags "$dir\$c.new.$ext" "/Fo$dir\$c.new.obj" 2>&1 | Out-Null
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR compile $c.new"; & cl @flags "$dir\$c.new.$ext" "/Fo$dir\$c.new.obj"; return }
  $dest = Join-Path $inputs $set
  New-Item -ItemType Directory -Force -Path $dest | Out-Null
  Copy-Item "$dir\$c.new.obj" "$dest\$c.patch.obj"
  foreach ($v in @('ref', 'noref')) {
    $opt = if ($v -eq 'ref') { @('/OPT:REF', '/OPT:ICF') } else { @('/OPT:NOREF', '/OPT:NOICF') }
    $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
    $lo = & link /nologo /DEBUG:FULL @opt /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$dir\$stem.exe" "/PDB:$dir\$stem.pdb" "$dir\$support" "$dir\$c.old.obj" $stubs 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Host "ERROR link $stem"; $lo | ForEach-Object { Write-Host $_ }; continue }
    Copy-Item "$dir\$stem.exe", "$dir\$stem.pdb" $dest
    $dump = (& $PdbUtil dump --symbols "$dir\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    $mod = New-Object System.Collections.Generic.List[string]
    $in = $false
    foreach ($l in $dump) {
      if ($l -match '^Mod \d+ \|') { $in = $l -match [regex]::Escape("$c.old.obj") }
      if ($in) { $mod.Add($l) }
    }
    Write-Host "--- $set $c ${v}: positions"
    Show-Positions $mod.ToArray() "$set/$c/$v"
    Write-Host "::group::$set $c $v module dump"
    $mod | ForEach-Object { Write-Host $_ }
    & $PdbUtil dump --ids "$dir\$stem.pdb" 2>&1 | Select-String -Pattern 'LF_(M)?FUNC_ID|LF_STRING_ID' -Context 0,1 | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
    Write-Host "--- $set $c ${v}: plan"
    $p = & $Plan "$dir\$stem.pdb" "$dir\$c.new.obj" "$c.old.obj" "$dir\$stem.exe" 2>&1
    $p | Where-Object { $_ -notmatch '^\s+log: ' } | ForEach-Object { Write-Host $_ }
    Write-Host "::group::$set $c $v planner log"
    $p | Where-Object { $_ -match '^\s+log: ' } | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
  }
  Write-Host "::group::$set $c patch object CodeView"
  & $ReadObj --codeview "$dir\$c.new.obj" 2>&1 | ForEach-Object { Write-Host $_ }
  Write-Host "::endgroup::"
}

$sets = @(
  @{ name = 'wp53'; src = @("$repo\tests\unit\bind\wp53\src", "$repo\spike\wp66\cases"); std = 'c++20'; def = @('/DSPIKE_NOCRT') },
  @{ name = 'wp56'; src = @("$repo\tests\unit\bind\wp56\src"); std = 'c++20'; def = @('/DSPIKE_NOCRT') },
  @{ name = 'wp57'; src = @("$repo\tests\unit\bind\wp57\src"); std = 'c++17'; def = @() },
  @{ name = 'wp60'; src = @("$repo\tests\unit\bind\wp60\src", "$repo\spike\wp66\cases60"); std = 'c++17'; def = @() }
)
foreach ($s in $sets) {
  $dir = Join-Path $Out $s.name
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  foreach ($d in $s.src) { Copy-Item "$d\*" $dir -Recurse -Force }
  $flags = @('/nologo', '/O2', '/Ob2', '/Z7', "/std:$($s.std)", '/GS-', '/c', '/W0')
  & cl @flags /Oi- @($s.def) "$dir\support.cpp" "/Fo$dir\support.obj"
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR support $($s.name)"; continue }
  $cases = Get-ChildItem "$dir\*.old.cpp" | ForEach-Object { $_.Name -replace '\.old\.cpp$', '' } | Sort-Object
  foreach ($c in $cases) { Invoke-Case $s.name $dir $c 'support.obj' $flags 'cpp' }
  if ($s.name -eq 'wp60') {
    # h15: compiled as C, linked with a support object whose f and g have C linkage.
    & cl @flags /Oi- /DWP60_C_CASE "$dir\support.cpp" "/Fo$dir\support_c.obj"
    $cflags = @('/nologo', '/O2', '/Ob2', '/Z7', '/TC', '/GS-', '/c', '/W0')
    Invoke-Case $s.name $dir 'h15_c_helper' 'support_c.obj' $cflags 'c'
  }
}
Write-Host "inputs:"
Get-ChildItem -Recurse $inputs -File | ForEach-Object { Write-Host ("  {0} {1}" -f $_.FullName.Substring($inputs.Length + 1), $_.Length) }

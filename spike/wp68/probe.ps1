# WP-68 probe (temporary, removed from the branch once the data is read; docs/wp/WP-68.md names the run).
# 1. Builds the inputs of tests/unit/bind/wp66 with build.ps1 (cl /O2 /Ob2 /Z7), for the new case k5_renumbered (R-76 (3)).
# 2. Builds the fixture planner_pairing_o2's scope.cpp before and after edits/scope_13.edit (R-76 (1)) with cl and, where the
#    Visual Studio LLVM is installed, clang-cl, both /O2 /Ob2 /Z7 as the fixture's cells, each old image linked without a CRT.
# For each it prints the POS lines (every data record of the module with the scopes around it), the module dump and this
# commit's plan (plan.exe).
# Round 2: this commit's planner (R-76's rules) and the final scope.cpp / scope_13.edit.
param(
  [Parameter(Mandatory = $true)][string]$Work,
  [Parameter(Mandatory = $true)][string]$Plan,
  [Parameter(Mandatory = $true)][string]$PdbUtil,
  [string]$ClangCl = ''
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..')).Path
$inputs = Join-Path $repo 'tests\unit\bind\wp66'
& "$inputs\build.ps1" -Work $Work

function Show-Positions([string[]]$lines, [string]$label) {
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

function Show-Case([string]$pdb, [string]$obj, [string]$exe, [string]$compiland, [string]$label) {
  if (-not (Test-Path $pdb)) { Write-Host "ERROR missing $pdb"; return }
  $dump = (& $PdbUtil dump --symbols --publics $pdb 2>&1 | Out-String) -split "`r?`n"
  $mod = New-Object System.Collections.Generic.List[string]
  $in = $false
  foreach ($l in $dump) {
    if ($l -match '^Mod \d+ \|') { $in = $l -match [regex]::Escape($compiland) }
    if ($in) { $mod.Add($l) }
  }
  Write-Host "--- ${label}: positions"
  Show-Positions $mod.ToArray() $label
  Write-Host "::group::$label module dump"
  $mod | ForEach-Object { Write-Host $_ }
  Write-Host "::endgroup::"
  Write-Host "::group::$label publics"
  $dump | Where-Object { $_ -match 'scope_h|S_PUB32' } | ForEach-Object { Write-Host $_ }
  Write-Host "::endgroup::"
  Write-Host "--- ${label}: plan"
  $p = & $Plan $pdb $obj $compiland $exe 2>&1
  $p | Where-Object { $_ -notmatch '^\s+log: ' } | ForEach-Object { Write-Host $_ }
  $p | Where-Object { $_ -match '^\s+log: (WP6[46]|R76|WP68)' } | ForEach-Object { Write-Host $_ }
  Write-Host "::group::$label planner log"
  $p | Where-Object { $_ -match '^\s+log: ' } | ForEach-Object { Write-Host $_ }
  Write-Host "::endgroup::"
}

foreach ($c in @('k5_renumbered')) {
  Write-Host "=== $c"
  foreach ($v in @('ref', 'noref')) {
    $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
    Show-Case "$inputs\$stem.pdb" "$inputs\$c.patch.obj" "$inputs\$stem.exe" "$c.old.obj" "$c/$v"
  }
}

# The fixture's scope.cpp before and after scope_13.
$fxsrc = Join-Path $repo 'tests\fixtures\planner_pairing_o2'
$out = Join-Path $repo 'spike\wp68\out'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$fx = Join-Path $Work 'fx'
New-Item -ItemType Directory -Force -Path "$fx\old", "$fx\new" | Out-Null
Copy-Item "$fxsrc\o2.h", "$fxsrc\scope.cpp" "$fx\old"
Copy-Item "$fxsrc\o2.h", "$fxsrc\scope.cpp" "$fx\new"
Push-Location "$fx\new"
& git apply -p1 "$fxsrc\edits\scope_13.edit"
if ($LASTEXITCODE -ne 0) { throw 'git apply scope_13.edit' }
Pop-Location
$compilers = @(@{ name = 'cl'; exe = 'cl' })
if ($ClangCl -and (Test-Path $ClangCl)) { $compilers += @{ name = 'clang-cl'; exe = $ClangCl } }
foreach ($cc in $compilers) {
  $n = $cc.name
  $d = Join-Path $fx $n
  New-Item -ItemType Directory -Force -Path $d | Out-Null
  $flags = @('/nologo', '/O2', '/Ob2', '/Z7', '/std:c++17', '/GS-', '/c', '/W0')
  & $cc.exe @flags /Oi- "$repo\spike\wp68\fx_main.cpp" "/Fo$d\fx_main.obj"
  if ($LASTEXITCODE -ne 0) { throw "fx_main $n" }
  & $cc.exe @flags "$fx\old\scope.cpp" "/Fo$d\fx_scope.old.obj"
  if ($LASTEXITCODE -ne 0) { throw "scope old $n" }
  & $cc.exe @flags "$fx\new\scope.cpp" "/Fo$d\fx_scope.new.obj"
  if ($LASTEXITCODE -ne 0) { throw "scope new $n" }
  & link /nologo /DEBUG:FULL /OPT:REF /OPT:ICF /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$d\fx_scope.exe" "/PDB:$d\fx_scope.pdb" "$d\fx_main.obj" "$d\fx_scope.old.obj" "$Work\crt_stubs.obj"
  if ($LASTEXITCODE -ne 0) { throw "link fx $n" }
  Write-Host "=== fixture scope.cpp / $n"
  Show-Case "$d\fx_scope.pdb" "$d\fx_scope.new.obj" "$d\fx_scope.exe" 'fx_scope.old.obj' "fx_scope/$n"
  Copy-Item "$d\fx_scope.exe" "$out\fx_scope.$n.exe"
  Copy-Item "$d\fx_scope.pdb" "$out\fx_scope.$n.pdb"
  Copy-Item "$d\fx_scope.new.obj" "$out\fx_scope.$n.patch.obj"
}

# Round 2: WP-68's clang cases of tests/unit/bind/wp64 (k11..k16) built with cl, to read what cl records of them.
$k = Join-Path $Work 'wp64cl'
New-Item -ItemType Directory -Force -Path $k | Out-Null
Copy-Item "$repo\tests\unit\bind\wp64\src\*" $k
$kflags = @('/nologo', '/O2', '/Ob2', '/Z7', '/std:c++17', '/GS-', '/c', '/W0')
& cl @kflags /Oi- "$k\support.cpp" "/Fo$k\support.obj"
if ($LASTEXITCODE -ne 0) { throw 'wp64 support.cpp' }
foreach ($c in @('k11_functor', 'k12_cross_scope', 'k13_overload', 'k14_template_args', 'k15_functor_edited', 'k16_functor_outofline')) {
  & cl @kflags "$k\$c.old.cpp" "/Fo$k\$c.old.obj"
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR cl $c.old"; continue }
  & cl @kflags "$k\$c.new.cpp" "/Fo$k\$c.new.obj"
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR cl $c.new"; continue }
  & link /nologo /DEBUG:FULL /OPT:REF /OPT:ICF /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$k\$c.exe" "/PDB:$k\$c.pdb" "$k\support.obj" "$k\$c.old.obj" "$Work\crt_stubs.obj"
  if ($LASTEXITCODE -ne 0) { Write-Host "ERROR link $c"; continue }
  Write-Host "=== wp64 $c / cl"
  Show-Case "$k\$c.pdb" "$k\$c.new.obj" "$k\$c.exe" "$c.old.obj" "$c/cl"
  Copy-Item "$k\$c.exe" "$out\$c.cl.exe"
  Copy-Item "$k\$c.pdb" "$out\$c.cl.pdb"
  Copy-Item "$k\$c.new.obj" "$out\$c.cl.patch.obj"
}

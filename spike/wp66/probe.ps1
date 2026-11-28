# WP-66 round 3 probe (review of 3dcdbd3), temporary: removed from the branch once the data is read (docs/wp/WP-66.md).
# Builds the inputs of tests/unit/bind/wp66 with build.ps1 (cl /O2 /Ob2 /Z7), then for the new cases (k1, k3, k4, z1, z2) and
# each link variant prints the POS lines (every data record of the case's module with the scopes around it: procedure > inline
# site > block, from llvm-pdbutil's parent/end offsets), the module dump (collapsed), and this commit's plan (plan.exe).
param(
  [Parameter(Mandatory = $true)][string]$Work,
  [Parameter(Mandatory = $true)][string]$Plan,
  [Parameter(Mandatory = $true)][string]$PdbUtil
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

foreach ($c in @('k1_elsewhere', 'k3_op_helper', 'k4_resolved', 'z1_init_lambda', 'z2_init_helper')) {
  Write-Host "=== $c"
  foreach ($v in @('ref', 'noref')) {
    $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
    if (-not (Test-Path "$inputs\$stem.pdb")) { Write-Host "ERROR missing $stem.pdb"; continue }
    $dump = (& $PdbUtil dump --symbols "$inputs\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    $mod = New-Object System.Collections.Generic.List[string]
    $in = $false
    foreach ($l in $dump) {
      if ($l -match '^Mod \d+ \|') { $in = $l -match [regex]::Escape("$c.old.obj") }
      if ($in) { $mod.Add($l) }
    }
    Write-Host "--- $c ${v}: positions"
    Show-Positions $mod.ToArray() "$c/$v"
    Write-Host "::group::$c $v module dump"
    $mod | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
    Write-Host "--- $c ${v}: plan"
    $p = & $Plan "$inputs\$stem.pdb" "$inputs\$c.patch.obj" "$c.old.obj" "$inputs\$stem.exe" 2>&1
    $p | Where-Object { $_ -notmatch '^\s+log: ' } | ForEach-Object { Write-Host $_ }
    $p | Where-Object { $_ -match '^\s+log: WP66' } | ForEach-Object { Write-Host $_ }
    Write-Host "::group::$c $v planner log"
    $p | Where-Object { $_ -match '^\s+log: ' } | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
  }
}

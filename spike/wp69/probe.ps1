# WP-69 probe (R-80), temporary: removed from the branch with spike/wp69/ once the data is read (docs/wp/WP-69.md names the run).
# Builds WP-66's d6 (a constant-initialised static of an inlined lambda) and variants with cl /O2 /Ob2 /Z7 (WP-53's common.h and
# support.cpp), links each old image twice (link /DEBUG:FULL /OPT:REF /OPT:ICF, and /OPT:NOREF /OPT:NOICF, no CRT), and prints:
#   POS lines     every data record of the case's module with its scopes (procedure > inline site > block);
#   SC lines      the module's section contributions (section:offset, size, characteristics, data CRC);
#   OBJ lines     the old object's COFF symbols of data sections (where the static lives in the object);
#   the old image's publics and globals, its disassembly, its .data/.bss bytes, the old and patch objects' CodeView, each in
#   a collapsed group; and this commit's plan (plan.exe).
param(
  [Parameter(Mandatory = $true)][string]$Work,
  [Parameter(Mandatory = $true)][string]$Plan,
  [Parameter(Mandatory = $true)][string]$PdbUtil
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..')).Path
$ReadObj = Join-Path (Split-Path -Parent $PdbUtil) 'llvm-readobj.exe'
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$Work = (Resolve-Path $Work).Path
$inputs = Join-Path $Work 'inputs'
New-Item -ItemType Directory -Force -Path $inputs | Out-Null
$stubs = Join-Path $Work 'crt_stubs.obj'
& cl /nologo /O2 /Oi- /GS- /Z7 /TC /c /W0 "$repo\tests\unit\bind\wp66\src\crt_stubs.c" "/Fo$stubs"
if ($LASTEXITCODE -ne 0) { throw 'crt_stubs.c' }
$dir = Join-Path $Work 'wp69'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
Copy-Item "$repo\tests\unit\bind\wp53\src\*" $dir -Recurse -Force
Copy-Item "$repo\spike\wp69\cases\*" $dir -Recurse -Force
$flags = @('/nologo', '/O2', '/Ob2', '/Z7', '/std:c++20', '/GS-', '/c', '/W0')
& cl @flags /Oi- /DSPIKE_NOCRT "$dir\support.cpp" "/Fo$dir\support.obj"
if ($LASTEXITCODE -ne 0) { throw 'support.cpp' }

function Show-Positions([string[]]$lines, [string]$label) {
  $stack = New-Object System.Collections.ArrayList
  for ($i = 0; $i -lt $lines.Count; $i++) {
    $l = $lines[$i]
    if ($l -notmatch '^\s*(\d+) \| (S_\w+) \[size = \d+\](.*)$') { continue }
    $off = $Matches[1]; $kind = $Matches[2]; $rest = $Matches[3].Trim()
    $next = if ($i + 1 -lt $lines.Count) { $lines[$i + 1].Trim() } else { '' }
    switch -regex ($kind) {
      '^S_COMPILE3$' { Write-Host "POS $label compile: $next" }
      '^S_(G|L)PROC32(_ID)?$' { [void]$stack.Add("$kind $rest"); Write-Host "POS $label @$off $kind $rest | $next" }
      '^S_BLOCK32$' { [void]$stack.Add("block@$off") }
      '^S_INLINESITE2?$' {
        $who = if ($next -match 'inlinee = (0x[0-9A-Fa-f]+ \([^)]*\)+)') { $Matches[1] } else { $next }
        $range = if ($next -match '(parent = \d+, end = \d+)') { $Matches[1] } else { '' }
        [void]$stack.Add(("site@{0}[{1}; {2}]" -f $off, $who, $range))
        Write-Host ("POS $label @$off $kind {0} | in: {1}" -f $who, ($stack -join ' > '))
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

$cases = Get-ChildItem "$repo\spike\wp69\cases\*.old.cpp" | ForEach-Object { $_.Name -replace '\.old\.cpp$', '' } | Sort-Object
foreach ($c in $cases) {
  Write-Host "=== $c"
  Write-Host "SRC old: $((Get-Content "$dir\$c.old.cpp") -join ' / ')"
  Write-Host "SRC new: $((Get-Content "$dir\$c.new.cpp") -join ' / ')"
  $ok = $true
  foreach ($side in @('old', 'new')) {
    # (round 3) a case named *_zo is compiled with /Zo- (no S_INLINESITE / S_INLINEES), on both sides
    # (exemption (d)) *_od: /Od instead of /O2 /Ob2; *_ob0: /O2 /Ob0
    $cf = if ($c -match '_zo$') { $flags + @('/Zo-') } elseif ($c -match '_od$') { @($flags | Where-Object { $_ -ne '/O2' -and $_ -ne '/Ob2' }) + @('/Od') } elseif ($c -match '_ob0$') { @($flags | Where-Object { $_ -ne '/Ob2' }) + @('/Ob0') } else { $flags }
    & cl @cf "$dir\$c.$side.cpp" "/Fo$dir\$c.$side.obj" 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "ERROR compile $c.$side"; & cl @cf "$dir\$c.$side.cpp" "/Fo$dir\$c.$side.obj"; $ok = $false }
  }
  if (-not $ok) { continue }
  Copy-Item "$dir\$c.new.obj" "$inputs\$c.patch.obj"
  # Where the static lives in the objects: COFF symbols of the data sections (and every static/external symbol named x/y/z/c/o).
  foreach ($side in @('old', 'new')) {
    $syms = & dumpbin /nologo /symbols "$dir\$c.$side.obj" 2>&1
    $syms | Where-Object { $_ -match '\| \?|\.data|\.bss|\.rdata' -and $_ -notmatch '^\s*$' } | ForEach-Object { Write-Host "OBJ $c/$side $($_.Trim())" }
    $hdr = & dumpbin /nologo /headers "$dir\$c.$side.obj" 2>&1
    $sec = ''
    foreach ($h in $hdr) {
      if ($h -match '^SECTION HEADER #(\w+)') { $sec = $Matches[1] }
      if ($h -match '^\s+(\.\S+) name$') { $sec = "$sec $($Matches[1])" }
      if ($h -match 'size of raw data' -and $sec -match '\.(data|bss)') { Write-Host "OBJSEC $c/$side #$sec $($h.Trim())" }
      if ($h -match 'COMDAT; sym= (.*)$' -and $sec -match '\.(data|bss)') { Write-Host "OBJSEC $c/$side #$sec COMDAT $($Matches[1])" }
    }
  }
  foreach ($v in @('ref', 'noref')) {
    $opt = if ($v -eq 'ref') { @('/OPT:REF', '/OPT:ICF') } else { @('/OPT:NOREF', '/OPT:NOICF') }
    $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
    $lo = & link /nologo /DEBUG:FULL @opt /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$dir\$stem.exe" "/PDB:$dir\$stem.pdb" "$dir\support.obj" "$dir\$c.old.obj" $stubs 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Host "ERROR link $stem"; $lo | ForEach-Object { Write-Host $_ }; continue }
    Copy-Item "$dir\$stem.exe", "$dir\$stem.pdb" $inputs
    $dump = (& $PdbUtil dump --symbols "$dir\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    $mod = New-Object System.Collections.Generic.List[string]
    $in = $false
    $imod = -1
    foreach ($l in $dump) {
      if ($l -match '^\s*Mod (\d+) \|') {
        $num = [int]$Matches[1]
        $in = $l -match [regex]::Escape("$c.old.obj")
        if ($in) { $imod = $num }
      }
      if ($in) { $mod.Add($l) }
    }
    Write-Host "--- $c ${v}: positions (module $imod)"
    Show-Positions $mod.ToArray() "$c/$v"
    $sc = (& $PdbUtil dump --section-contribs "$dir\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    for ($i = 0; $i -lt $sc.Count; $i++) {
      if ($sc[$i] -match "imod = $imod\b|mod = $imod\b") {
        $more = if ($i + 1 -lt $sc.Count) { $sc[$i + 1].Trim() } else { '' }
        Write-Host "SC $c/$v $($sc[$i].Trim()) | $more"
      }
    }
    $pub = (& $PdbUtil dump --publics "$dir\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    $pub | Where-Object { $_ -match 'S_PUB32' } | ForEach-Object { Write-Host "PUB $c/$v $($_.Trim())" }
    $glob = (& $PdbUtil dump --globals "$dir\$stem.pdb" 2>&1 | Out-String) -split "`r?`n"
    $glob | Where-Object { $_ -match 'S_\w+' } | ForEach-Object { Write-Host "GLOB $c/$v $($_.Trim())" }
    Write-Host "::group::$c $v module dump"
    $mod | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
    Write-Host "::group::$c $v disassembly, sections, .data/.bss"
    & dumpbin /nologo /disasm "$dir\$stem.exe" 2>&1 | ForEach-Object { Write-Host $_ }
    & dumpbin /nologo /headers "$dir\$stem.exe" 2>&1 | Select-String -Pattern 'name$|virtual address|virtual size|size of raw data' | ForEach-Object { Write-Host $_ }
    & dumpbin /nologo /rawdata:4 /section:.data "$dir\$stem.exe" 2>&1 | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
    Write-Host "--- $c ${v}: plan"
    $p = & $Plan "$dir\$stem.pdb" "$dir\$c.new.obj" "$c.old.obj" "$dir\$stem.exe" 2>&1
    $p | Where-Object { $_ -notmatch '^\s+log: ' } | ForEach-Object { Write-Host "PLAN $c/$v $_" }
    Write-Host "::group::$c $v planner log"
    $p | Where-Object { $_ -match '^\s+log: ' } | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
  }
  foreach ($side in @('old', 'new')) {
    Write-Host "::group::$c $side object CodeView and symbols"
    & $ReadObj --codeview "$dir\$c.$side.obj" 2>&1 | ForEach-Object { Write-Host $_ }
    & dumpbin /nologo /symbols /relocations "$dir\$c.$side.obj" 2>&1 | ForEach-Object { Write-Host $_ }
    Write-Host "::endgroup::"
  }
  # The objects' CodeView, compact: every data record and the procedure / site around it.
  foreach ($side in @('old', 'new')) {
    $cv = & $ReadObj --codeview "$dir\$c.$side.obj" 2>&1
    $ctx = ''
    foreach ($l in $cv) {
      if ($l -match '^\s+(GlobalProcIdSym|ProcIdSym|GlobalProcSym|ProcSym|InlineSiteSym|DataSym|ProcEnd|InlineSiteEnd) \{') { $ctx = $Matches[1] }
      if ($l -match '^\s+(DisplayName|Inlinee|Kind): (.*)$' -and $ctx -ne '') { Write-Host "CV $c/$side $ctx $($Matches[1]): $($Matches[2])" }
    }
  }
}
Write-Host "inputs:"
Get-ChildItem -Recurse $inputs -File | ForEach-Object { Write-Host ("  {0} {1}" -f $_.Name, $_.Length) }

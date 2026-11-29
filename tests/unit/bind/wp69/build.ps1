# WP-69 (R-80): rebuilds the inputs of test_cl_norecord.cpp with cl (a VS x64 developer prompt; cl and link on PATH).
#   <case>.exe, <case>.pdb  the old image: WP-53's support.cpp + <case>.old.cpp (+ wp66/src/crt_stubs.c), cl /O2 /Ob2 /Z7 /GS-,
#                           link /DEBUG:FULL /OPT:REF /OPT:ICF without a CRT; <case>.noref.* the same with /OPT:NOREF /OPT:NOICF;
#                           d6_zo is compiled with /Zo-
#   <case>.patch.obj        the patch: <case>.new.cpp
# The committed files were built on windows-2022 (cl 19.44) by the probe of WP-69 (docs/wp/WP-69.md); cl 19.52 (windows-2025)
# wrote the same shapes. Absolute paths of the build directory stay in the debug information.
# Usage: tests/unit/bind/wp69/build.ps1 -Work <empty work dir>
param([Parameter(Mandatory = $true)][string]$Work)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bind = Split-Path -Parent $here
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$Work = (Resolve-Path $Work).Path
if ($Work -eq $here -or $Work.StartsWith("$here\")) { throw "build.ps1: the work directory must not be $here or inside it" }
$stubs = Join-Path $Work 'crt_stubs.obj'
& cl /nologo /O2 /Oi- /GS- /Z7 /TC /c /W0 "$bind\wp66\src\crt_stubs.c" "/Fo$stubs"
if ($LASTEXITCODE -ne 0) { throw 'crt_stubs.c' }
$cases = @('d6_const_edit', 's1_const_same', 'z1_zero_edit', 'o1_obj_const_edit', 'm1_two_lambdas_edit', 'n1_new_static', 'r1_renamed',
           't1_two_and_own_edit', 'h1_helper_const_edit', 'q1_nested_const_edit', 'q2_kept_by_pointer_edit', 'q3_in_call_edit', 'n2_new_static_site',
           # review of 14a7e81 (round 3 of the probe): a generic lambda, a lambda in a dropped get(), call<L> inlined and dropped,
           # d6 compiled with /Zo-, a lambda new to the edit
           'w1_generic_edit', 'p1_get_wrapper_edit', 'p2_call_inlined_edit', 'd6_zo', 'k1_new_lambda')
$noref = @('d6_const_edit', 'n1_new_static', 'q1_nested_const_edit', 'p1_get_wrapper_edit', 'w1_generic_edit', 'k1_new_lambda')
$dir = Join-Path $Work 'wp69'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
foreach ($d in @("$bind\wp53\src", "$here\src")) { Copy-Item "$d\*" $dir -Recurse -Force }
$flags = @('/nologo', '/O2', '/Ob2', '/Z7', '/std:c++20', '/GS-', '/c', '/W0')
& cl @flags /Oi- /DSPIKE_NOCRT "$dir\support.cpp" "/Fo$dir\support.obj"
if ($LASTEXITCODE -ne 0) { throw 'support.cpp' }
foreach ($c in $cases) {
  foreach ($side in @('old', 'new')) {
    $cf = if ($c -match '_zo$') { $flags + @('/Zo-') } else { $flags }  # d6_zo: /Zo- on both sides
    & cl @cf "$dir\$c.$side.cpp" "/Fo$dir\$c.$side.obj"
    if ($LASTEXITCODE -ne 0) { throw "$c.$side.cpp" }
  }
  Copy-Item "$dir\$c.new.obj" "$here\$c.patch.obj"
  $variants = @('ref')
  if ($noref -contains $c) { $variants += 'noref' }
  foreach ($v in $variants) {
    $opt = if ($v -eq 'ref') { @('/OPT:REF', '/OPT:ICF') } else { @('/OPT:NOREF', '/OPT:NOICF') }
    $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
    & link /nologo /DEBUG:FULL @opt /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$dir\$stem.exe" "/PDB:$dir\$stem.pdb" "$dir\support.obj" "$dir\$c.old.obj" $stubs
    if ($LASTEXITCODE -ne 0) { throw "link $stem" }
    Copy-Item "$dir\$stem.exe", "$dir\$stem.pdb" $here
  }
}

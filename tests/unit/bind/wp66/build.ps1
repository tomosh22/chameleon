# WP-66 (R-65): rebuilds the inputs of test_cl_inline_sites.cpp with cl (a VS x64 developer prompt; cl and link on PATH).
#   <case>.exe, <case>.pdb  the old image: the set's support.cpp + <case>.old.cpp (+ src/crt_stubs.c), cl /O2 /Ob2 /Z7 /GS-,
#                           link /DEBUG:FULL /OPT:REF /OPT:ICF without a CRT; <case>.noref.* the same with /OPT:NOREF /OPT:NOICF
#   <case>.patch.obj        the patch: <case>.new.cpp
# The committed files were built on windows-2022 (cl 19.44) by the probe of WP-66 (CI run 46179428170, docs/wp/WP-66.md); cl
# 19.52 (windows-2025) wrote the same shapes. WP-70's (n1, n2, e4, e5, y1-y3) by its probe (docs/wp/WP-70.md). Absolute paths
# of the build directory stay in the debug information.
# Usage: tests/unit/bind/wp66/build.ps1 -Work <empty work dir>
param([Parameter(Mandatory = $true)][string]$Work)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bind = Split-Path -Parent $here
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$Work = (Resolve-Path $Work).Path
if ($Work -eq $here -or $Work.StartsWith("$here\")) { throw "build.ps1: the work directory must not be $here or inside it" }
$stubs = Join-Path $Work 'crt_stubs.obj'
& cl /nologo /O2 /Oi- /GS- /Z7 /TC /c /W0 "$here\src\crt_stubs.c" "/Fo$stubs"
if ($LASTEXITCODE -ne 0) { throw 'crt_stubs.c' }
# set, its sources, /std, support defines, the cases, and which of them also get a /OPT:NOREF image
$sets = @(
  @{ name = 'wp53'; src = @("$bind\wp53\src", "$here\src\wp53"); std = 'c++20'; def = @('/DSPIKE_NOCRT');
     cases = @('c1_wp40_once', 'c2_wp40_twice', 'c3_r61', 'c7_r61_const', 'c8_wp40_three', 'c9_own_and_lambda', 'c10_r61_block', 'c11_wp40_other',
               'd1_both_edit', 'd2_own_next_edit', 'd5_nested_edit',
               # review of 3dcdbd3 (round 3): a lambda inlined into another procedure (k1), a call operator that inlined a helper
               # with a static of the name (k3), inner lambdas tied by resolved names (k4), own statics initialised by inlined code (z1, z2)
               'k1_elsewhere', 'k3_op_helper', 'k4_resolved', 'z1_init_lambda', 'z2_init_helper',
               # WP-68 (R-76 (3)): a lambda renumbered by the edit whose only record lies in its site in a kept `call<lambda_2>` (k5)
               'k5_renumbered',
               # WP-70 (R-77): an own static of a procedure without inline sites in a compiland with sites (y1), a lambda new to
               # the edit (y2), an own static whose candidates the filter would cut to site records (y3)
               'y1_own_nosite', 'y2_new_lambda', 'y3_filter_sites');
     noref = @('c9_own_and_lambda', 'k1_elsewhere', 'k3_op_helper', 'k4_resolved', 'z1_init_lambda', 'z2_init_helper', 'k5_renumbered', 'y1_own_nosite') },
  # WP-70 (R-78): WP-56's nested lambdas (n1: another function edited, n2: f edited), built by cl
  @{ name = 'wp56'; src = @("$bind\wp56\src"); std = 'c++20'; def = @('/DSPIKE_NOCRT'); cases = @('n1_r66_other', 'n2_r66_edited');
     noref = @('n1_r66_other', 'n2_r66_edited') },
  @{ name = 'wp57'; src = @("$bind\wp57\src"); std = 'c++17'; def = @(); cases = @('s12_r54_layout'); noref = @() },
  @{ name = 'wp60'; src = @("$bind\wp60\src", "$here\src\wp60"); std = 'c++17'; def = @();
     # WP-70 (R-79): e1 with f unchanged (e4), h's signature changed (e5); review: a function template switched from ctr<1> to
     # ctr<2> (e6), ctr<1> kept with f edited (e7), the template instance h<1> replaced by a plain h (e8; e9 with f edited)
     cases = @('h1_r57', 'h4_helper_edit', 'h13_external_global', 'e1_helper_static_edit', 'e4_helper_same', 'e5_helper_overload',
               'e6_template_switch', 'e7_template_same', 'e8_template_to_plain', 'e9_template_to_plain_edit'); noref = @() }
)
foreach ($s in $sets) {
  $dir = Join-Path $Work $s.name
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  foreach ($d in $s.src) { Copy-Item "$d\*" $dir -Recurse -Force }
  $flags = @('/nologo', '/O2', '/Ob2', '/Z7', "/std:$($s.std)", '/GS-', '/c', '/W0')
  & cl @flags /Oi- @($s.def) "$dir\support.cpp" "/Fo$dir\support.obj"
  if ($LASTEXITCODE -ne 0) { throw "support.cpp of $($s.name)" }
  foreach ($c in $s.cases) {
    foreach ($side in @('old', 'new')) {
      & cl @flags "$dir\$c.$side.cpp" "/Fo$dir\$c.$side.obj"
      if ($LASTEXITCODE -ne 0) { throw "$c.$side.cpp" }
    }
    Copy-Item "$dir\$c.new.obj" "$here\$c.patch.obj"
    $variants = @('ref')
    if ($s.noref -contains $c) { $variants += 'noref' }
    foreach ($v in $variants) {
      $opt = if ($v -eq 'ref') { @('/OPT:REF', '/OPT:ICF') } else { @('/OPT:NOREF', '/OPT:NOICF') }
      $stem = if ($v -eq 'ref') { $c } else { "$c.noref" }
      & link /nologo /DEBUG:FULL @opt /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$dir\$stem.exe" "/PDB:$dir\$stem.pdb" "$dir\support.obj" "$dir\$c.old.obj" $stubs
      if ($LASTEXITCODE -ne 0) { throw "link $stem" }
      Copy-Item "$dir\$stem.exe", "$dir\$stem.pdb" $here
    }
  }
}
# WP-68 (R-76): cl's objects of WP-64's clang cases k11_functor and k12_cross_scope (tests/unit/bind/wp64/src) and of the fixture
# planner_pairing_o2's scope.cpp before and after scope_13, as <case>.cl.exe / .pdb / .patch.obj (/OPT:REF, without a CRT). The
# committed files were built on windows-2025 by WP-68's probe (run 46205918731).
$k = Join-Path $Work 'wp68'
New-Item -ItemType Directory -Force -Path $k | Out-Null
Copy-Item "$bind\wp64\src\*" $k
$fxsrc = Join-Path (Split-Path -Parent (Split-Path -Parent $bind)) 'fixtures\planner_pairing_o2'
New-Item -ItemType Directory -Force -Path "$k\fx\old", "$k\fx\new" | Out-Null
Copy-Item "$fxsrc\o2.h", "$fxsrc\scope.cpp" "$k\fx\old"
Copy-Item "$fxsrc\o2.h", "$fxsrc\scope.cpp" "$k\fx\new"
Push-Location "$k\fx\new"
& git apply -p1 "$fxsrc\edits\scope_13.edit"
if ($LASTEXITCODE -ne 0) { throw 'git apply scope_13.edit' }
Pop-Location
$flags = @('/nologo', '/O2', '/Ob2', '/Z7', '/std:c++17', '/GS-', '/c', '/W0')
& cl @flags /Oi- "$k\support.cpp" "/Fo$k\support.obj"
if ($LASTEXITCODE -ne 0) { throw 'support.cpp of wp64' }
& cl @flags /Oi- "$here\src\fx_scope_main.cpp" "/Fo$k\fx_scope_main.obj"
if ($LASTEXITCODE -ne 0) { throw 'fx_scope_main.cpp' }
$cases = @(
  @{ name = 'k11_functor'; old = "$k\k11_functor.old.cpp"; new = "$k\k11_functor.new.cpp"; main = "$k\support.obj" },
  @{ name = 'k12_cross_scope'; old = "$k\k12_cross_scope.old.cpp"; new = "$k\k12_cross_scope.new.cpp"; main = "$k\support.obj" },
  @{ name = 'fx_scope'; old = "$k\fx\old\scope.cpp"; new = "$k\fx\new\scope.cpp"; main = "$k\fx_scope_main.obj" }
)
foreach ($c in $cases) {
  $n = $c.name
  & cl @flags $c.old "/Fo$k\$n.old.obj"
  if ($LASTEXITCODE -ne 0) { throw "$n old" }
  & cl @flags $c.new "/Fo$k\$n.new.obj"
  if ($LASTEXITCODE -ne 0) { throw "$n new" }
  & link /nologo /DEBUG:FULL /OPT:REF /OPT:ICF /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:CONSOLE /INCREMENTAL:NO "/OUT:$k\$n.cl.exe" "/PDB:$k\$n.cl.pdb" $c.main "$k\$n.old.obj" $stubs
  if ($LASTEXITCODE -ne 0) { throw "link $n" }
  Copy-Item "$k\$n.cl.exe", "$k\$n.cl.pdb" $here
  Copy-Item "$k\$n.new.obj" "$here\$n.cl.patch.obj"
}

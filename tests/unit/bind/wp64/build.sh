#!/bin/bash
# WP-64 (R-72): rebuilds the inputs of test_kept_helpers.cpp from src/ (Linux, LLVM 18: clang-cl and lld-link).
#   <case>.exe, <case>.pdb  the old image: support.cpp + <case>.old.cpp, linked with /DEBUG and no CRT
#   <case>.patch.obj         the patch: <case>.new.cpp
# Paths in the debug information are mapped to C:\wp64, so that the files do not depend on where they were built.
# Usage: tests/unit/bind/wp64/build.sh <work dir> [clang-cl] [lld-link]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:?work directory}
CLANG_CL=${2:-clang-cl}
LLD_LINK=${3:-lld-link}
# The work directory is deleted first: never this directory, one inside it, one that holds it, `.` or `/` (as wp60/build.sh).
W_ABS=$(realpath -m -- "$W")
case "$W" in
  . | ./ | / ) echo "build.sh: refusing work directory '$W'" >&2; exit 2 ;;
esac
if [ "$W_ABS" = "/" ] || [ "$W_ABS" = "$(pwd -P)" ] || [ "$W_ABS" = "$HERE" ] || [ "${W_ABS#"$HERE"/}" != "$W_ABS" ] || [ "${HERE#"$W_ABS"/}" != "$HERE" ]; then
  echo "build.sh: refusing work directory '$W' ($W_ABS): it is /, the current directory, $HERE, inside it, or holds it" >&2
  exit 2
fi
rm -rf "$W"
mkdir -p "$W"
cp "$HERE"/src/*.cpp "$HERE"/src/*.h "$W"/
W=$(cd "$W" && pwd)
cd "$W"
CL=("$CLANG_CL" --target=x86_64-pc-windows-msvc /O2 /Ob2 /Z7 /std:c++17 /c /GS- '-fdebug-compilation-dir=C:\wp64' "/clang:-fdebug-prefix-map=$W=C:\\wp64" /clang:-gno-codeview-command-line)
"${CL[@]}" support.cpp /Fosupport.obj
for c in k1_keep_header k2_keep_samefile k3_header_changed k4_own_and_helper k5_two_callers k6_not_inlined k7_caller_edited k8_own_static k9_template k10_template_switch k11_functor k12_cross_scope k13_overload k14_template_args k15_functor_edited k16_functor_outofline; do
  "${CL[@]}" "$c.old.cpp" "/Fo$c.old.obj"
  "${CL[@]}" "$c.new.cpp" "/Fo$c.new.obj"
  "$LLD_LINK" /DEBUG /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:console '/pdbsourcepath:C:\wp64' "/OUT:$c.exe" "/PDB:$c.pdb" "/PDBALTPATH:$c.pdb" support.obj "$c.old.obj"
  cp "$c.exe" "$c.pdb" "$HERE"/
  cp "$c.new.obj" "$HERE/$c.patch.obj"
done
# The fixture's own sources (tests/fixtures/planner_pairing_o2): keep.cpp before and after keep_9, keepsame.cpp before and after
# ksame_10 and after ksame_11 on top of it, with the same flags as the fixture's clang-cl cells (/O2 /Ob2).
FX="$HERE/../../../fixtures/planner_pairing_o2"
mkdir -p fx/a
cp "$FX"/o2.h "$FX"/keep.h "$FX"/keep.cpp "$FX"/keepsame.cpp fx/
cp "$FX"/o2.h "$FX"/keep.h "$FX"/keep.cpp "$FX"/keepsame.cpp fx/a/
(cd fx/a && patch -s -p1 < "$FX/edits/keep_9.edit" && patch -s -p1 < "$FX/edits/ksame_10.edit")
mkdir -p fx/b
cp fx/a/o2.h fx/a/keepsame.cpp fx/b/
(cd fx/b && patch -s -p1 < "$FX/edits/ksame_11.edit")
#   fx.exe, fx.pdb           the old image: fx_support.cpp + keep.cpp (compiland fx_keep_9.old.obj) + keepsame.cpp (fx_ksame_10.old.obj)
#   fx_keep_9.patch.obj, fx_ksame_10.patch.obj, fx_ksame_11.patch.obj   the patches
"${CL[@]}" fx_support.cpp /Fofx_support.obj
"${CL[@]}" fx/keep.cpp /Fofx_keep_9.old.obj
"${CL[@]}" fx/keepsame.cpp /Fofx_ksame_10.old.obj
"${CL[@]}" fx/a/keep.cpp /Fofx_keep_9.new.obj
"${CL[@]}" fx/a/keepsame.cpp /Fofx_ksame_10.new.obj
"$LLD_LINK" /DEBUG /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:console '/pdbsourcepath:C:\wp64' /OUT:fx.exe /PDB:fx.pdb /PDBALTPATH:fx.pdb fx_support.obj fx_keep_9.old.obj fx_ksame_10.old.obj
cp fx.exe fx.pdb "$HERE"/
cp fx_keep_9.new.obj "$HERE/fx_keep_9.patch.obj"
cp fx_ksame_10.new.obj "$HERE/fx_ksame_10.patch.obj"
"${CL[@]}" fx/b/keepsame.cpp /Fofx_ksame_11.new.obj
cp fx_ksame_11.new.obj "$HERE/fx_ksame_11.patch.obj"
# WP-68 (R-76 (1)): the fixture's scope.cpp before and after scope_13, linked on its own with fxs_support.cpp (fxs.exe, fxs.pdb;
# compiland fx_scope_13.old.obj) and the patch fx_scope_13.patch.obj.
mkdir -p fx/s0 fx/s
cp "$FX"/o2.h "$FX"/scope.cpp fx/s0/ && cp "$FX"/o2.h "$FX"/scope.cpp fx/s/
(cd fx/s && patch -s -p1 < "$FX/edits/scope_13.edit")
"${CL[@]}" fxs_support.cpp /Fofxs_support.obj
"${CL[@]}" fx/s0/scope.cpp /Fofx_scope_13.old.obj
"${CL[@]}" fx/s/scope.cpp /Fofx_scope_13.new.obj
"$LLD_LINK" /DEBUG /NODEFAULTLIB /ENTRY:main /SUBSYSTEM:console '/pdbsourcepath:C:\wp64' /OUT:fxs.exe /PDB:fxs.pdb /PDBALTPATH:fxs.pdb fxs_support.obj fx_scope_13.old.obj
cp fxs.exe fxs.pdb "$HERE"/
cp fx_scope_13.new.obj "$HERE/fx_scope_13.patch.obj"

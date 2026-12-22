#!/bin/bash
# WP-72: rebuilds the inputs of test_type_layouts.cpp from src/ (Linux, LLVM 18: clang-cl and lld-link).
#   types.*, plain.*             the running program (.exe, .pdb); the image is for the fuzz seeds only
#   <source>_<edit>.patch.obj    the patch of one edit; `same` is no edit
# Usage: tests/unit/bind/wp72/build.sh <new, empty work dir> [clang-cl] [lld-link]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:?work directory}
mkdir "$W"  # fails when it exists: nothing is deleted
W=$(cd "$W" && pwd)
cp "$HERE"/src/* "$W"/
cd "$W"
CL=("${2:-clang-cl}" --target=x86_64-pc-windows-msvc /Od /Z7 /c /GS- /GR- /W0 '-fdebug-compilation-dir=C:\wp72' "/clang:-fdebug-prefix-map=$W=C:\\wp72" /clang:-gno-codeview-command-line)
build() {  # source file, language switch, edits...
  local name=${1%.*} src=$1 lang=$2
  shift 2
  "${CL[@]}" $lang "$src" "/Fo$name.old.obj"
  "${LLD:-lld-link}" /DEBUG /NODEFAULTLIB /ENTRY:start /SUBSYSTEM:console '/pdbsourcepath:C:\wp72' "/OUT:$name.exe" "/PDB:$name.pdb" "/PDBALTPATH:$name.pdb" "$name.old.obj"
  cp "$name.exe" "$name.pdb" "$HERE"/
  for e in same "$@"; do
    "${CL[@]}" $lang "/DEDIT_$e" "$src" "/Fo$HERE/${name}_$e.patch.obj"
  done
}
LLD=${3:-lld-link}
build types.cpp /std:c++17 body swapped hidden renamed retyped unsigned enumerated constant bits grown_union appended static_member method virtual override unnamed new_type array lambda function_static local
build plain.c /TC body node typedef

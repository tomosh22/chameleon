# tests/fixtures

Small console apps, one per feature (plan §10). Each prints `TICK k=v ...` every 100 ms and is
declared with `cml_add_fixture(<name> SOURCES ...)` from `CmlFixture.cmake`, which creates:

- `fixture_<name>_objs`: OBJECT library (consumers read per-TU objects via `$<TARGET_OBJECTS:...>`)
- `fixture_<name>`: the exe (`$<TARGET_FILE:...>`, PDB via `$<TARGET_PDB_FILE:...>`)

Flags: `/Gy /hotpatch`, link `/DEBUG:FULL /INCREMENTAL:NO /OPT:NOREF /OPT:NOICF /FUNCTIONPADMIN`,
`/Ob0` in RelWithDebInfo, and the normal exception-enabled STL (the project-wide
`_HAS_EXCEPTIONS=0` is removed for this directory). Everything else is the compiler's ordinary
Debug/RelWithDebInfo flags, as in a user project.

Fixtures can use the agent (`agent/include/Chameleon_API.h` is on their include path). They never link
it: the header loads `cml_agent.dll` and finds it beside the fixture exe, because the whole project
builds into one runtime output directory; `cml_add_fixture` only adds build-order dependencies on
`cml_agent` and `cml_broker`. `--agent` (opt-in, WP-11) makes `basic` and `c_only` create the agent and
enable their own module; `--agent-wait MS` bounds the wait for the broker's answer at exit.

Each fixture keeps its unified-diff edits in `<name>/edits/*.edit` (applied with `-p1` relative
to the fixture directory).

| Fixture | Status | Notes |
|---|---|---|
| `basic` | present | `logic.cpp` is the patch target (two externals: `g_tick`, `fixture_note`); `extras.cpp` covers COFF features for reader tests; edit `value_2.edit` changes the printed value 1 → 2 |
| `c_only` | present (WP-11) | one C99 TU using the C API of `Chameleon_API.h`; `main.c` prints `TICK n=<k> value=7`; `--agent` creates the agent, enables its own module, calls the sync point every iteration |
| `pch` | present (WP-05) | `target_precompile_headers(pch.h)`: a generated `/Yc` TU (`cmake_pch.cxx`) and two `/Yu` TUs (`main.cpp`, `logic.cpp`); `TICK n=<k> value=<v> base=100`; edits `value_2.edit` (TU change) and `pch_header.edit` (PCH header change, must be rejected). WP-37 added `overloads.cpp`, a third `/Yu` TU with a static overload set (`ov=240`; edit `pick_int.edit` → `ov=1240`). WP-72 added `kept.cpp` (`kept=42`; edits `kept_*.edit`: a new member, a longer array, a changed body). Used for the `/Zi` + `/Yu` recompile investigation in `docs/wp/WP-05.md` |
| `statics` | present | file-static, function-local static with guard, static member, `.rdata` const; edit `value_30` (value 3 → 30, `calls=` must keep counting) |
| `virtuals` | present | objects created at startup; edit `square_doubled` (value 19 → 28 via virtual calls on old objects) |
| `templates` | present | header template COMDAT in two TUs + TU-local template; edit `offset_100` (value 13 → 211) |
| `lambdas` | present | capturing lambda stored in `std::function` at startup; edit `lambda_times_10` (value (n%3)+5 → (n%3)+50) |
| `new_function` | present | edit `add_helper` adds a new external function called by `compute_value` (value 1 → 42) |
| `new_global` | present | edit `add_tracker` adds a global with dynamic initialiser and destructor (value 1 → 7) |
| `exe_plus_dll` | present (WP-16) | exe + `fixture_exe_plus_dll_lib.dll`, both enabled; `TICK dll= cb= imp=`; edits `dll_scale_30` (DLL) and `exe_changes` (exe callback + code reading `__imp_lib_offset`) |
| `static_overloads` | present (WP-37) | `overloads.h` holds `static inline` overload sets (`so_floor(float)` / `so_floor(const SoVec2&)`, three `so_weight`), included by `tu_a.cpp` and `tu_b.cpp`; `TICK af= av= aw= bf= bv= acalls= bcalls=`; edit `floor_plus_100` changes only the float overload (af 7 → 107, bf 21 → 121 in both TUs; av, bv, aw unchanged; the call counters keep counting) |
| `type_layouts` | present (WP-72) | one `Player` on the heap and an array of four; `TICK mark= score= lives=`; edits that they do not fit are refused (`member`: CML3103, `array`: CML3105), `harmless` reloads, `accepted` reloads with `accept_layout_changes` |
| `lambda_statics` | present (WP-37) | the function-local statics of Godot's `scene_tree.cpp`. `LS_NAME(id)` (the shape of `SNAME`) is a lambda with a static `sname`: `ls_step()` uses it three times, the overloads `ls_over(int)` / `ls_over(double)` once each, the member functions `LsTree::flush()` / `::timers()` once each in block 11 or later (cl writes such a block in letters in the decorated name), a function of an anonymous namespace twice (`anon.cpp`, never edited). `LsTree::options()` has two `static const LsList names` in two blocks (cl: paired by their place in the function, warning CML3570; clang-cl: placed by the section layout). `TICK mark= a= b= c= oi= od= tf= tt= nx= ny= p0= p1= made=`; edit `mark_2` (mark 1 → 2; every static keeps counting in its own range, `made=11` stays) |
| `planner_pairing` | present (WP-40) | one function per bind-planner pairing defect of R-48: a new file-scope `static int helper(int)` next to `PpScope::helper` (item 3), a new guarded static in `pp_fresh()` (item 2), two same-named block statics under `/Zc:threadSafeInit-` (item 7) and in an internal-linkage function (item 11), two lambdas with different call operators that swap places (item 5, refused), a new guarded static next to an old one in a block (item 8, refused). `TICK member= local= fresh= gt= s0= s1= sm= i0= i1= im= la= lb= ta= tb= n0= n1= made=`; edits `pairing_1`, `tsi_2`, `tsi_back_3`, `twins_4` (two lambdas with the same call operator swap places: paired by their code), `swap_5`, `swap_back_6`, `sibling_7` |
| `planner_pairing_o2` | present (WP-40) | built with `/O2 /Ob2` in every cell: three lambdas with a static each, inlined (item 1, clang-cl records the statics in the caller), and an internal array clang-cl splits into `name.N` (item 4). `nested.cpp` (WP-52, R-60): a static in a nested lambda, whose guard clang 18 spells with other back-references than the static. `TICK mark= a= b= c= parts= pm= made= nest= nmade= nmark=`; edits `parts_1` (clang-cl: refused, CML3601), `parts_back_2`, `mark_3` (statics keep their values or the reload is refused), `nest_4` (applied in every cell since WP-56: `nest` keeps counting, `nmade=1`). `o2_nest2_step()` (WP-56, R-66): the same nest inlined all the way, `TICK ... nest2= n2made=` (after `bmark=`), keeps counting through `nest_4`. `bitmask.cpp` (WP-59, R-67, `/Zc:threadSafeInit-`): an inline function's two statics share clang-cl's `??_B` bitmask; `TICK ... bits= bsec= bmade= bmark=`, edit `bits_5` (clang-cl: applied, both keep counting, `bmade=2`; cl: applied or refused). `helpers.cpp` and `r57.cpp` (WP-60, R-57): `TICK ... help= hmade= hmark= r57= rmade= rmark=`; edit `help_6` (an own static next to an inlined `static` helper, the caller unchanged: applied in every cell, `help` keeps counting), `r57_7` (the inlined helper deleted and its static's name declared in the caller: refused in every cell, CML3207) and `r57_back_8` |
| `two_processes` | present (WP-16) | `fixture_two_processes` (server) and `fixture_two_processes_client` share `fixture_two_processes_lib.dll`; edit `value_70` (7 → 70, per-process call counter) |
| `elision` | present (WP-25) | one TU: template (two instantiations), string literal, small function + caller; edits `base_20` and, stacked, `outer_2`, `inner_7` and `comment`; scenario `only_one_function_changed` |
| `imgrel` | present (WP-36) | C: `imgrel.c` has a switch with a jump table that reads and writes global arrays and a function indexing two global arrays, the shapes for which cl with optimisation emits `sym@IMGREL` displacements (ADDR32NB, corpus finding F-2); `main.c` (never patched) reads and writes the same globals; edit `dispatch_v2` changes both functions (`key` 1 → 2, `seed` 4252 → 1004251, `wide` 4328 → 2004328); scenario `imgrel` |
| `jump_tables` | present (WP-49) | one TU: two dense switches (`jt_dense`, `jt_other`; a jump table in the function's own code under cl, in `.rdata` under clang-cl) and `jt_value`; `TICK n=<k> d1=50 d2=3 o=95 v=1`; edits `value_2` and, stacked, `swap_cases` (`case 1:` and `case 2:` of `jt_dense` exchange their bodies: d1 50 -> 3, d2 3 -> 50, only the table differs) and `value_3`; scenario `jump_tables` |
| `revert` | present (WP-22) | three versions of `compute_value()` (1, then 2 via edit `to_b` adding `revert_helper()`, then 3 via the stacked edit `edits/stacked/to_c`); scenario `revert` reloads twice, reverts `last` and `all`, reloads again |
| `atomic_reload` | present (WP-47) | `scale.h` (no code: `kScale`, `CML_EXTRA_TLS`) is included by `tu_a.cpp`, `tu_b.cpp`, `tu_c.cpp` (with `shared.h`, an inline function each has a copy of); `main.cpp` owns a `thread_local`. `TICK n= a= b= c= frames=` (11, 101, 1001); edit `scale_2_tls` (kScale 1 → 2 and a new `thread_local` in `tu_c.cpp`, the third compiland: refused, CML3400, nothing applied), then the stacked `edits/stacked/no_tls` (the `thread_local` gone: all three reload, 22, 202, 2002); scenario `atomic_reload` |

Fixtures after `basic` share `common/fixture_runtime.h` (TICK loop, `--ticks`, `--agent`,
`--agent-wait`), which only `main.cpp` includes; scenarios never patch `main.cpp`.


Multi-module fixtures (WP-16) declare their DLLs with `cml_add_fixture_dll(<target> SOURCES ...)` and list them in
`cml_fixture::extra_modules()` (file names beside the exe) before calling `cml_fixture::run()`, which enables them next to the
exe. `--force-load-collisions N` makes the agent find the image range of the first N patch loads taken (relink test).

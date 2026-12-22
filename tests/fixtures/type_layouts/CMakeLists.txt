# Fixture `type_layouts` (WP-72): edits that the object and the array the running program has do not fit.
#
#   edits/member    a new member in the middle of Player: CML3103 (member_undo takes it back)
#   edits/array     g_table grows from 4 to 8 entries: CML3105 (array_undo)
#   edits/harmless  a member renamed, a member function added: reloads
#   edits/accepted  a new member at the end, reloaded with accept_layout_changes
cml_add_fixture(type_layouts SOURCES main.cpp logic.cpp)

add_test(NAME fixture.type_layouts.runs COMMAND fixture_type_layouts --ticks 3)
set_tests_properties(fixture.type_layouts.runs PROPERTIES
    PASS_REGULAR_EXPRESSION "TICK n=2 mark=1 score=3 lives=3"
    TIMEOUT 30)

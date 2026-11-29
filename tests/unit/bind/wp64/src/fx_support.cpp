// WP-64 unit-test inputs (tests/unit/bind/wp64, built by build.sh): main and the runtime stubs for the fixture's keep.cpp and
// keepsame.cpp (tests/fixtures/planner_pairing_o2), linked on their own as the old image of cases fx_keep_9 and fx_ksame_10.
void o2_keep_step();
void o2_ksame_step();
int main() { o2_keep_step(); o2_ksame_step(); return 0; }
extern "C" {
int _tls_index = 0;
__declspec(thread) int _Init_thread_epoch = 0;
void _Init_thread_header(int*) {}
void _Init_thread_footer(int*) {}
}

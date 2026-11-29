// WP-68 probe (temporary): the main of the probe's image of the fixture's scope.cpp, linked without a CRT.
void o2_scope_step();
int o2_scope_a();
int o2_scope_b();
volatile int g_out;
int main()
{
    o2_scope_step();
    g_out = o2_scope_a() + o2_scope_b();
    return 0;
}

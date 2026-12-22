/* WP-72: C, where clang-cl writes no unique names. */
struct Node {
    struct Node* next;
#ifdef EDIT_node
    int weight;
#endif
    int value;
};
typedef struct {
    int a;
#ifdef EDIT_typedef
    int b;
#endif
} Pair;
struct Node g_node;
Pair g_pair;
int g_count;
int start(void) {
#ifdef EDIT_body
    g_count += 2;
#endif
    return g_node.value + g_pair.a + ++g_count;
}

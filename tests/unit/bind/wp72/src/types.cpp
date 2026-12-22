// WP-72 (ADR-0051): one program and its edits. EDIT_<name> is the edit; without one this is the running program.
enum Mode { kIdle, kBusy };
struct Vec {
#ifdef EDIT_swapped
    float y, x;
#else
    float x, y;
#endif
};
namespace {
struct Hidden {
#ifdef EDIT_hidden
    int before;
#endif
    int value;
};
Hidden g_hidden;
}  // namespace

struct Item {
#ifdef EDIT_renamed
    int amount;
#elif defined(EDIT_retyped)
    float count;
#elif defined(EDIT_unsigned)
    unsigned count;
#else
    int count;
#endif
#ifdef EDIT_enumerated
    Mode mode;
#else
    int mode;
#endif
#ifdef EDIT_constant
    const char* name;
#else
    char* name;
#endif
#ifdef EDIT_bits
    unsigned flags : 4;
    unsigned more : 4;
#else
    unsigned flags : 3;
    unsigned more : 5;
#endif
    union {
        int i;
#ifdef EDIT_grown_union
        double f;
#else
        float f;
#endif
    };
    Vec position;
#ifdef EDIT_appended
    int extra;
#endif
    static int total;
#ifdef EDIT_static_member
    static int other;
#endif
#ifdef EDIT_method
    int thrice() { return mode * 3; }
#endif
    int twice() { return mode * 2; }
};
int Item::total = 0;

struct Shape {
    virtual int area() { return 1; }
#ifdef EDIT_virtual
    virtual int corners() { return 9; }
#endif
    virtual int sides() { return 4; }
};
struct Square : Shape {
    int area() override { return 2; }
#ifdef EDIT_override
    int sides() override { return 5; }
#endif
};

template <class T>
struct Box {
    T value;
};

typedef struct {
#ifdef EDIT_unnamed
    int z;
#endif
    int a;
} Unnamed;

#ifdef EDIT_new_type
struct Fresh {
    int z;
};
Fresh g_fresh;
#endif

Item g_item;
Box<Item> g_box;
Square g_square;
Unnamed g_unnamed;
#ifdef EDIT_array
int g_table[8];
#else
int g_table[4];
#endif
#ifdef EDIT_lambda
auto g_other = [](int x, int y) { return x + y; };
#endif
auto g_lambda = [](int x) { return x; };

int step(int i) {
#ifdef EDIT_function_static
    static long long calls = 0;
#else
    static int calls = 0;
#endif
    struct Local {
        int l;
#ifdef EDIT_local
        int m;
#endif
    };
    static Local s_local;
    Square* made = &g_square;
#ifdef EDIT_body
    i += 5;
#endif
    calls += i;
    return static_cast<int>(calls) + s_local.l + g_item.twice() + g_box.value.mode + made->sides() + g_table[i & 3] + g_lambda(i) + g_unnamed.a + g_hidden.value;
}

extern "C" {
int _fltused = 1;
int start() { return step(1); }
}

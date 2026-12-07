/* Tests upstream Boehm GC (bdwgc 8.2.8) parallel marking (PARALLEL_MARK) as built by Radical:
 * - GC_set_markers_count(2) + GC_start_mark_threads() starts 1 parallel mark helper (GC_get_parallel() == 1);
 * - deep object graphs survive parallel full collections (GC_gcollect) with every leaf intact;
 * - unreachable graphs are reclaimed by parallel collections;
 * - incremental mode (GC_enable_incremental + MANUAL_VDB write barriers) coexists cleanly with PARALLEL_MARK
 *   across both incremental cycles and explicit full collections. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gc.h>

typedef struct Node {
    struct Node* left;
    struct Node* right;
    uint32_t tag;
    uint32_t depth;
} Node;

static int g_failed = 0, g_passed = 0;

static void expect(int ok, const char* what)
{
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        printf("FAILED: %s\n", what);
    }
}

static Node* build_tree(uint32_t depth, uint32_t seed)
{
    Node* n = (Node*)GC_MALLOC(sizeof(Node));
    n->tag = seed ^ (depth * 0x9e3779b9u);
    n->depth = depth;
    if (depth > 0) {
        Node* l = build_tree(depth - 1, seed * 31u + 1u);
        Node* r = build_tree(depth - 1, seed * 31u + 2u);
        GC_end_stubborn_change(n);
        n->left = l;
        n->right = r;
    } else {
        n->left = NULL;
        n->right = NULL;
    }
    return n;
}

static uint64_t checksum_tree(const Node* n, uint32_t depth, uint32_t seed, int* bad)
{
    if (!n) {
        *bad = 1;
        return 0;
    }
    if (n->depth != depth || n->tag != (seed ^ (depth * 0x9e3779b9u))) {
        *bad = 1;
    }
    uint64_t sum = n->tag;
    if (depth > 0) {
        sum += checksum_tree(n->left, depth - 1, seed * 31u + 1u, bad);
        sum += checksum_tree(n->right, depth - 1, seed * 31u + 2u, bad);
    }
    return sum;
}

static Node* volatile g_root_a = NULL;
static Node* volatile g_root_b = NULL;
static GC_hidden_pointer g_dead_weaks[64];

static __attribute__((noinline)) void allocate_dead_batch(void)
{
    int i;
    for (i = 0; i < 64; i++) {
        Node* dead = build_tree(8, (uint32_t)(0xdead0000u + i));
        g_dead_weaks[i] = GC_HIDE_POINTER(dead);
        GC_general_register_disappearing_link((void**)&g_dead_weaks[i], dead);
    }
}

static __attribute__((noinline)) void scrub_stack(void)
{
    volatile char junk[64 * 1024];
    memset((void*)junk, 0, sizeof junk);
}

int main(void)
{
    GC_set_markers_count(2);
    GC_INIT();
    GC_allow_register_threads();
    GC_start_mark_threads();

    expect(GC_get_parallel() == 1, "PARALLEL_MARK started 1 mark helper thread (2 total markers)");

    /* Build two live binary trees (~65k nodes total) to give parallel work stealing real mark work. */
    g_root_a = build_tree(14, 0x1111u);
    g_root_b = build_tree(14, 0x2222u);

    int bad = 0;
    const uint64_t ref_a = checksum_tree(g_root_a, 14, 0x1111u, &bad);
    const uint64_t ref_b = checksum_tree(g_root_b, 14, 0x2222u, &bad);
    expect(!bad && ref_a != 0 && ref_b != 0, "initial trees valid");

    allocate_dead_batch();
    scrub_stack();
    GC_gcollect();
    GC_gcollect();

    bad = 0;
    const uint64_t after_a = checksum_tree(g_root_a, 14, 0x1111u, &bad);
    const uint64_t after_b = checksum_tree(g_root_b, 14, 0x2222u, &bad);
    expect(!bad && after_a == ref_a && after_b == ref_b, "live trees intact after parallel GC_gcollect");

    int reclaimed = 0;
    for (int i = 0; i < 64; i++) reclaimed += (g_dead_weaks[i] == 0);
    expect(reclaimed >= 60, "unreachable trees reclaimed by parallel GC_gcollect");

    /* Enable incremental mode (MANUAL_VDB) and verify incremental + full parallel collections coexist. */
    GC_enable_incremental();
    expect(GC_is_incremental_mode() != 0, "incremental mode enabled alongside PARALLEL_MARK");
    expect(GC_get_parallel() == 1, "parallel mark helpers remain active in incremental mode");

    allocate_dead_batch();
    scrub_stack();
    GC_start_incremental_collection();
    while (GC_collect_a_little()) {}
    GC_gcollect();

    bad = 0;
    expect(!bad && checksum_tree(g_root_a, 14, 0x1111u, &bad) == ref_a &&
               checksum_tree(g_root_b, 14, 0x2222u, &bad) == ref_b && !bad,
           "live trees intact after incremental + parallel full GC");

    reclaimed = 0;
    for (int i = 0; i < 64; i++) reclaimed += (g_dead_weaks[i] == 0);
    expect(reclaimed >= 60, "unreachable trees reclaimed after incremental + parallel full GC");

    printf("gc_parallel_mark_test: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

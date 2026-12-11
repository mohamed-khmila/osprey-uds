/*
 * test_main.c - runs every test listed in test_list.h.
 */
#include <stdio.h>
#include <string.h>

#include "test.h"

int g_test_failures;
const char *g_test_name;
static int g_current_failed;

void test_fail(const char *file, int line, const char *msg)
{
    printf("    FAIL %s:%d: %s\n", file, line, msg);
    g_test_failures++;
    g_current_failed = 1;
}

void test_fail_eq(const char *file, int line, const char *ea, const char *eb, long a, long b)
{
    printf("    FAIL %s:%d: %s == %s (got %ld / 0x%lX, expected %ld / 0x%lX)\n",
           file, line, ea, eb, a, (unsigned long)a, b, (unsigned long)b);
    g_test_failures++;
    g_current_failed = 1;
}

int test_mem_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    return memcmp(a, b, n) == 0;
}

void test_fail_mem(const char *file, int line, const char *ea, const uint8_t *a,
                   const uint8_t *b, size_t n)
{
    size_t i;
    printf("    FAIL %s:%d: bytes of %s differ\n      got     ", file, line, ea);
    for (i = 0; i < n; i++) {
        printf(" %02X", a[i]);
    }
    printf("\n      expected");
    for (i = 0; i < n; i++) {
        printf(" %02X", b[i]);
    }
    printf("\n");
    g_test_failures++;
    g_current_failed = 1;
}

#define X(name) void test_##name(void);
#include "test_list.h"
#undef X

typedef struct {
    const char *name;
    void (*fn)(void);
} test_case_t;

static const test_case_t cases[] = {
#define X(name) { #name, test_##name },
#include "test_list.h"
#undef X
};

int main(int argc, char **argv)
{
    size_t i;
    int passed = 0;
    int run = 0;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (argc > 1 && strstr(cases[i].name, argv[1]) == NULL) {
            continue;
        }
        g_test_name = cases[i].name;
        g_current_failed = 0;
        cases[i].fn();
        run++;
        if (!g_current_failed) {
            passed++;
            printf("  ok    %s\n", cases[i].name);
        } else {
            printf("  FAIL  %s\n", cases[i].name);
        }
    }
    printf("\n%d/%d tests passed, %d failed checks\n", passed, run, g_test_failures);
    return g_test_failures == 0 ? 0 : 1;
}

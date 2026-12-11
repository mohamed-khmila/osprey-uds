/*
 * test.h - a deliberately tiny unit-test harness (no dependencies).
 *
 *   TEST(isotp_single_frame) { CHECK_EQ(..., ...); }
 *
 * Every TEST is listed in tests/unit/test_list.h; test_main.c runs them all
 * and exits non-zero if any check failed.
 */
#ifndef OSPREY_TEST_H
#define OSPREY_TEST_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

extern int g_test_failures;
extern const char *g_test_name;

void test_fail(const char *file, int line, const char *msg);
void test_fail_eq(const char *file, int line, const char *ea, const char *eb, long a, long b);
void test_fail_mem(const char *file, int line, const char *ea, const uint8_t *a,
                   const uint8_t *b, size_t n);
int test_mem_eq(const uint8_t *a, const uint8_t *b, size_t n);

#define TEST(name) void test_##name(void); void test_##name(void)

#define CHECK(c) \
    do { if (!(c)) { test_fail(__FILE__, __LINE__, #c); } } while (0)

#define CHECK_EQ(a, b) \
    do { long a_ = (long)(a), b_ = (long)(b); \
         if (a_ != b_) { test_fail_eq(__FILE__, __LINE__, #a, #b, a_, b_); } } while (0)

/* Compare a byte buffer against a literal list: CHECK_BYTES(buf, len, 0x62, 0xF1, 0x90) */
#define CHECK_BYTES(buf, len, ...) \
    do { const uint8_t exp_[] = { __VA_ARGS__ }; \
         CHECK_EQ((len), sizeof exp_); \
         if ((size_t)(len) == sizeof exp_ && !test_mem_eq((buf), exp_, sizeof exp_)) { \
             test_fail_mem(__FILE__, __LINE__, #buf, (buf), exp_, sizeof exp_); } } while (0)

#endif /* OSPREY_TEST_H */

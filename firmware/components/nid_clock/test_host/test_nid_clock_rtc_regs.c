/* Tests sur PC des registres d'heure DS1307 / DS3231 (nid_clock_rtc_regs.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nid_clock_rtc_regs.h"

static int s_fail;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("ÉCHEC ligne %d : ", __LINE__);        \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
            s_fail++;                                     \
        }                                                 \
    } while (0)

static void test_known_dates(void)
{
    uint8_t r[NID_RTC_REG_COUNT];
    int64_t t = 0;
    /* 2026-12-11 14:41:00 UTC, vendredi */
    CHECK(nid_rtc_encode(1797000060LL, r), "encodage 2026");
    const uint8_t exp[NID_RTC_REG_COUNT] = { 0x00, 0x41, 0x14, 5, 0x11, 0x12, 0x26 };
    CHECK(memcmp(r, exp, sizeof(exp)) == 0, "registres 2026-12-11 (%02x %02x %02x %u %02x %02x %02x)", r[0], r[1],
          r[2], r[3], r[4], r[5], r[6]);
    CHECK(nid_rtc_decode(r, &t) && t == 1797000060LL, "décodage 2026 (%lld)", (long long)t);
    /* 2028-02-29 23:59:59 (année bissextile) */
    const uint8_t leap[NID_RTC_REG_COUNT] = { 0x59, 0x59, 0x23, 2, 0x29, 0x02, 0x28 };
    CHECK(nid_rtc_decode(leap, &t) && t == 1835481599LL, "29 février 2028 (%lld)", (long long)t);
    const uint8_t bad_leap[NID_RTC_REG_COUNT] = { 0x00, 0x00, 0x00, 1, 0x29, 0x02, 0x27 };
    CHECK(!nid_rtc_decode(bad_leap, &t), "29 février 2027 refusé");
}

static void test_flags_and_modes(void)
{
    int64_t t = 0;
    /* Bit CH du DS1307 et bit siècle du DS3231 ignorés par le décodage. */
    const uint8_t ch[NID_RTC_REG_COUNT] = { 0x80 | 0x30, 0x00, 0x12, 1, 0x01, 0x80 | 0x01, 0x26 };
    CHECK(nid_rtc_decode(ch, &t) && t == 1767268830LL, "CH et siècle masqués (%lld)", (long long)t);
    /* Mode 12 h : 12 AM = 0 h, 12 PM = 12 h, 3 PM = 15 h */
    uint8_t h[NID_RTC_REG_COUNT] = { 0x00, 0x00, 0x40 | 0x12, 1, 0x01, 0x01, 0x26 };
    CHECK(nid_rtc_decode(h, &t) && t % 86400 == 0, "12 AM");
    h[2] = 0x40 | 0x20 | 0x12;
    CHECK(nid_rtc_decode(h, &t) && t % 86400 == 12 * 3600, "12 PM");
    h[2] = 0x40 | 0x20 | 0x03;
    CHECK(nid_rtc_decode(h, &t) && t % 86400 == 15 * 3600, "3 PM");
    /* Valeurs d'un circuit jamais réglé ou d'un bus perturbé */
    const uint8_t ff[NID_RTC_REG_COUNT] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    CHECK(!nid_rtc_decode(ff, &t), "0xFF refusé");
    const uint8_t zero[NID_RTC_REG_COUNT] = { 0 };
    CHECK(!nid_rtc_decode(zero, &t), "date 00/00 refusée");
    uint8_t r[NID_RTC_REG_COUNT];
    CHECK(!nid_rtc_encode(946684800LL - 1, r), "1999 refusé");
    CHECK(!nid_rtc_encode(4102444800LL, r), "2100 refusé");
}

static void test_round_trip(void)
{
    srand(1234);
    for (int i = 0; i < 200000; i++) {
        const int64_t utc = 946684800LL + (int64_t)(((uint64_t)rand() << 16) ^ (uint64_t)rand()) % 3155760000LL;
        uint8_t r[NID_RTC_REG_COUNT];
        int64_t back = -1;
        if (!nid_rtc_encode(utc, r) || !nid_rtc_decode(r, &back) || back != utc) {
            CHECK(0, "aller-retour %lld → %lld", (long long)utc, (long long)back);
            return;
        }
        const time_t tt = (time_t)utc;
        struct tm tm;
        gmtime_r(&tt, &tm);
        const unsigned wday = tm.tm_wday == 0 ? 7u : (unsigned)tm.tm_wday;
        if (r[3] != wday || nid_rtc_bcd2bin(r[4]) != (unsigned)tm.tm_mday ||
            nid_rtc_bcd2bin(r[5]) != (unsigned)tm.tm_mon + 1) {
            CHECK(0, "%lld : jour %u/%u date %u", (long long)utc, r[3], wday, nid_rtc_bcd2bin(r[4]));
            return;
        }
    }
}

int main(void)
{
    test_known_dates();
    test_flags_and_modes();
    test_round_trip();
    if (s_fail) {
        printf("%d échec(s)\n", s_fail);
        return 1;
    }
    printf("nid_clock_rtc_regs : tous les tests réussis\n");
    return 0;
}

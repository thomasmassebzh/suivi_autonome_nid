/*
 * nid_clock — registres d'heure des horloges DS1307 / DS3231 (calculs purs,
 * testés sur PC, test_host/)
 *
 * Les deux circuits rangent l'heure aux registres 0x00 à 0x06, en BCD :
 * secondes, minutes, heures, jour de la semaine, date, mois, année (00-99).
 * L'heure y est conservée en UTC (le fuseau horaire n'est appliqué qu'à
 * l'affichage), en mode 24 h.
 *  - DS1307 : bit 7 des secondes = CH (oscillateur arrêté : heure non valide) ;
 *  - DS3231 : bit 7 du mois = siècle (ignoré : années 2000-2099).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NID_RTC_REG_COUNT       7

static inline uint8_t nid_rtc_bcd2bin(uint8_t v)
{
    return (uint8_t)((v >> 4) * 10u + (v & 0x0Fu));
}

static inline uint8_t nid_rtc_bin2bcd(unsigned v)
{
    return (uint8_t)(((v / 10u) << 4) | (v % 10u));
}

static inline bool nid_rtc_bcd_ok(uint8_t v)
{
    return (v & 0x0Fu) <= 9u && (v >> 4) <= 9u;
}

/** Jours depuis le 1970-01-01 pour une date du calendrier grégorien (H. Hinnant). */
static inline int64_t nid_rtc_days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static inline void nid_rtc_civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d)
{
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yoe + era * 400) + (*m <= 2);
}

static inline unsigned nid_rtc_days_in_month(int y, unsigned m)
{
    static const uint8_t dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return (m == 2 && leap) ? 29u : dim[m - 1];
}

/**
 * Registres 0x00-0x06 → secondes UTC depuis 1970. Faux si un champ est hors
 * plage (circuit jamais réglé, pile retirée, bus perturbé). Le bit CH du
 * DS1307 n'est pas examiné ici (voir l'appelant).
 */
static inline bool nid_rtc_decode(const uint8_t r[NID_RTC_REG_COUNT], int64_t *utc)
{
    const uint8_t sec = r[0] & 0x7Fu, min = r[1] & 0x7Fu, mon = r[5] & 0x1Fu, yr = r[6];
    uint8_t date = r[4] & 0x3Fu;
    if (!nid_rtc_bcd_ok(sec) || !nid_rtc_bcd_ok(min) || !nid_rtc_bcd_ok(date) || !nid_rtc_bcd_ok(mon) ||
        !nid_rtc_bcd_ok(yr)) {
        return false;
    }
    unsigned hour;
    if (r[2] & 0x40u) {                         /* mode 12 h (réglé par un autre outil) */
        const uint8_t h12 = r[2] & 0x1Fu;
        if (!nid_rtc_bcd_ok(h12)) {
            return false;
        }
        hour = nid_rtc_bcd2bin(h12);
        if (hour < 1 || hour > 12) {
            return false;
        }
        hour = (hour % 12u) + ((r[2] & 0x20u) ? 12u : 0u);
    } else {
        const uint8_t h24 = r[2] & 0x3Fu;
        if (!nid_rtc_bcd_ok(h24)) {
            return false;
        }
        hour = nid_rtc_bcd2bin(h24);
    }
    const unsigned s = nid_rtc_bcd2bin(sec), mi = nid_rtc_bcd2bin(min), d = nid_rtc_bcd2bin(date);
    const unsigned mo = nid_rtc_bcd2bin(mon);
    const int y = 2000 + nid_rtc_bcd2bin(yr);
    if (s > 59 || mi > 59 || hour > 23 || mo < 1 || mo > 12 || d < 1 || d > nid_rtc_days_in_month(y, mo)) {
        return false;
    }
    *utc = nid_rtc_days_from_civil(y, mo, d) * 86400 + (int64_t)hour * 3600 + mi * 60 + s;
    return true;
}

/** Secondes UTC → registres 0x00-0x06 (24 h, CH = 0). Faux hors 2000-2099. */
static inline bool nid_rtc_encode(int64_t utc, uint8_t r[NID_RTC_REG_COUNT])
{
    int64_t days = utc / 86400;
    int64_t rem = utc % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    int y;
    unsigned m, d;
    nid_rtc_civil_from_days(days, &y, &m, &d);
    if (y < 2000 || y > 2099) {
        return false;
    }
    const unsigned wday = (unsigned)((days % 7 + 3) % 7) + 1u;   /* 1 = lundi … 7 = dimanche */
    r[0] = nid_rtc_bin2bcd((unsigned)(rem % 60));
    r[1] = nid_rtc_bin2bcd((unsigned)((rem / 60) % 60));
    r[2] = nid_rtc_bin2bcd((unsigned)(rem / 3600));
    r[3] = (uint8_t)wday;
    r[4] = nid_rtc_bin2bcd(d);
    r[5] = nid_rtc_bin2bcd(m);
    r[6] = nid_rtc_bin2bcd((unsigned)(y - 2000));
    return true;
}

#ifdef __cplusplus
}
#endif

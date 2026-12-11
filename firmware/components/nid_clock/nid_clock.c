/*
 * nid_clock — heure système de l'ESP32-P4, sans horloge externe
 *
 * Base de temps : le compteur basse consommation (« RTC timer ») de l'ESP32-P4
 * tourne pendant la veille profonde ; l'heure système (time(), gettimeofday())
 * en découle et reste juste d'un réveil à l'autre. ESP-IDF étalonne l'horloge
 * lente sur le quartz principal (40 MHz) : l'écart fixe du quartz 32 kHz est
 * déjà corrigé ; il reste la dérive en température et l'erreur du quartz
 * principal (quelques ppm à 10 ppm : 10 à 15 s sur 14 jours).
 *
 * Sources possibles de l'horloge lente (relevées à l'exécution) :
 *  - quartz 32,768 kHz de la carte (CONFIG_RTC_CLK_SRC_EXT_CRYS) : P4X ;
 *  - oscillateur RC interne 150 kHz si le quartz est absent ou ne démarre pas
 *    (ESP-IDF bascule seul dessus) : dérive de plusieurs minutes par jour ;
 * et pile de sauvegarde (VBAT, CONFIG_ESP_VBAT_INIT_AUTO) : support de pile
 * rechargeable des cartes Waveshare. Sans pile, une coupure d'alimentation
 * (échange de batterie) fait perdre l'heure : elle se règle alors depuis le
 * téléphone (page d'installation, réglage automatique à l'ouverture).
 *
 * Correction de dérive : à chaque mise à l'heure depuis le téléphone, l'écart
 * constaté depuis la mise à l'heure précédente (au moins 24 h plus tôt, sans
 * perte d'heure entre les deux) donne la dérive propre de la carte, en
 * milliardièmes (ppb). Elle est enregistrée en NVS et compensée à chaque
 * réveil (nid_clock_sync_from_rtc). Résolution : heure du téléphone à la
 * milliseconde, soit ≈ 2 ppm sur 24 h ; erreur résiduelle visée ≤ 5 s sur
 * 14 jours avec le quartz 32 kHz (FP1.6 : ≤ 1 min).
 *
 * Horloge externe DS1307 / DS3231 (bus I2C, adresse 0x68), facultative : elle
 * garde l'heure pendant une coupure d'alimentation grâce à sa pile. Le temps
 * reste compté par l'horloge interne (plus fine, dérive corrigée) ; l'horloge
 * externe sert de sauvegarde :
 *  - démarrage à froid (heure interne perdue) : heure reprise de l'horloge
 *    externe si elle est valide (oscillateur en marche, champs cohérents) ;
 *  - mise à l'heure (téléphone) : écrite aussi dans l'horloge externe, à la
 *    seconde pile ;
 *  - à chaque réveil, si l'horloge externe s'écarte de plus de 2 s de
 *    l'heure interne, elle est recalée (sa dérive, 20 à 100 ppm pour un
 *    DS1307, ne s'accumule pas).
 * Alarme non gérée ; température lue sur le DS3231 seulement.
 */
#include "nid_clock.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/rtc.h"
#if CONFIG_ESP_VBAT_INIT_AUTO
#include "esp_vbat.h"
#endif

#include "nid_clock_calc.h"
#include "nid_clock_rtc_regs.h"

static const char *TAG = "nid_clock";

#define NVS_NAMESPACE       "nid_clock"
#define NVS_KEY_REF_MS      "ref_ms"        /* instant (UTC, ms) de la dernière mise à l'heure */
#define NVS_KEY_CORR        "corr_ppb"      /* dérive mesurée de la carte (ppb, > 0 : la carte avance) */
#define NVS_KEY_SAMPLES     "mesures"       /* nombre de mesures de dérive retenues */
#define ANCHOR_MAGIC        0x4E434C4Bu     /* « NCLK » */

/* Horloge externe (DS1307 / DS3231) */
#define RTC_I2C_HZ          100000          /* DS1307 : 100 kHz au plus */
#define RTC_TIMEOUT_MS      50
#define RTC_REG_TIME        0x00
#define DS1307_REG_CONTROL  0x07
#define DS1307_CH           0x80            /* secondes, bit 7 : oscillateur arrêté */
#define DS3231_REG_CONTROL  0x0E
#define DS3231_REG_STATUS   0x0F
#define DS3231_EOSC         0x80            /* contrôle : oscillateur arrêté sur pile */
#define DS3231_OSF          0x80            /* état : oscillateur arrêté depuis le dernier réglage */
#define DS3231_REG_TEMP     0x11
#define RTC_PROBE_REG       0x12            /* RAM sur DS1307, température (lecture seule) sur DS3231 */
#define RTC_RESYNC_S        2               /* écart toléré avant de recaler l'horloge externe */

/* Point de départ de la compensation, conservé pendant la veille profonde. */
static RTC_DATA_ATTR uint32_t s_anchor_magic;
static RTC_DATA_ATTR int64_t  s_anchor_us;  /* heure système (µs UTC) à la dernière compensation */
/* Heure reprise de l'horloge externe depuis la dernière mise à l'heure par le
 * téléphone : l'heure interne n'est pas continue, pas de mesure de dérive. */
static RTC_DATA_ATTR bool     s_from_ext;

static bool     s_inited;
static int64_t  s_ref_ms;                   /* 0 : jamais mise à l'heure depuis le téléphone */
static int32_t  s_corr_ppb;
static uint32_t s_samples;
static nid_clock_source_t s_source = NID_CLOCK_SRC_UNKNOWN;
static i2c_master_dev_handle_t s_rtc;       /* NULL : pas d'horloge externe */
static nid_rtc_model_t s_model = NID_RTC_MODEL_NONE;
static bool     s_rtc_tried;

/* ------------------------------------------------------------------------- */
/* Outils                                                                     */
/* ------------------------------------------------------------------------- */

static int64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
}

static void set_now_us(int64_t us)
{
    struct timeval tv = {
        .tv_sec = (time_t)(us / 1000000LL),
        .tv_usec = (suseconds_t)(us % 1000000LL),
    };
    if (tv.tv_usec < 0) {
        tv.tv_sec -= 1;
        tv.tv_usec += 1000000;
    }
    settimeofday(&tv, NULL);
}

static bool nvs_ready(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* nid_state fait de même : NVS réinitialisée seulement si illisible. */
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    return err == ESP_OK;
}

static void load_nvs(void)
{
    nvs_handle_t h;
    if (!nvs_ready() || nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int64_t ref = 0;
    int32_t corr = 0;
    uint32_t n = 0;
    if (nvs_get_i64(h, NVS_KEY_REF_MS, &ref) == ESP_OK) {
        s_ref_ms = ref;
    }
    if (nvs_get_i32(h, NVS_KEY_CORR, &corr) == ESP_OK && nid_clock_ppb_plausible(corr)) {
        s_corr_ppb = corr;
    }
    if (nvs_get_u32(h, NVS_KEY_SAMPLES, &n) == ESP_OK) {
        s_samples = n;
    }
    nvs_close(h);
}

static void save_nvs(void)
{
    nvs_handle_t h;
    if (!nvs_ready() || nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS indisponible : correction de dérive non enregistrée");
        return;
    }
    nvs_set_i64(h, NVS_KEY_REF_MS, s_ref_ms);
    nvs_set_i32(h, NVS_KEY_CORR, s_corr_ppb);
    nvs_set_u32(h, NVS_KEY_SAMPLES, s_samples);
    nvs_commit(h);
    nvs_close(h);
}

static nid_clock_source_t detect_source(void)
{
    if (rtc_clk_slow_src_get() == SOC_RTC_SLOW_CLK_SRC_XTAL32K) {
        return NID_CLOCK_SRC_XTAL32K;
    }
    return NID_CLOCK_SRC_RC;
}

/**
 * Dérive maximale estimée (ppm) : quartz 32 kHz ≈ 10 ppm (quartz principal de
 * référence) + 5 ppm (température), ramenés à 5 ppm après une mesure ;
 * oscillateur RC : 2000 ppm, 500 après une mesure (estimations prudentes).
 */
static uint32_t ppm_bound(void)
{
    if (s_from_ext) {
        return 100u;    /* heure reprise d'un DS1307 : quartz de montre non compensé */
    }
    if (s_source == NID_CLOCK_SRC_RC) {
        return s_samples > 0 ? 500u : 2000u;
    }
    return s_samples > 0 ? 5u : 15u;
}

static bool vbat_present(void)
{
#if CONFIG_ESP_VBAT_INIT_AUTO
    return true;
#else
    return s_rtc != NULL;   /* horloge externe sur pile : l'heure survit aussi à une coupure */
#endif
}

/* ------------------------------------------------------------------------- */
/* Horloge externe DS1307 / DS3231                                            */
/* ------------------------------------------------------------------------- */

static esp_err_t rtc_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_rtc, &reg, 1, buf, len, RTC_TIMEOUT_MS);
}

static esp_err_t rtc_write(uint8_t reg, const uint8_t *buf, size_t len)
{
    uint8_t tmp[1 + NID_RTC_REG_COUNT];
    if (len > NID_RTC_REG_COUNT) {
        return ESP_ERR_INVALID_SIZE;
    }
    tmp[0] = reg;
    memcpy(&tmp[1], buf, len);
    return i2c_master_transmit(s_rtc, tmp, len + 1, RTC_TIMEOUT_MS);
}

static const char *rtc_name(void)
{
    return s_model == NID_RTC_MODEL_DS3231 ? "DS3231" : "DS1307";
}

/** DS1307 : RAM au registre 0x12 (une valeur écrite se relit) ; DS3231 : température en lecture seule. */
static nid_rtc_model_t rtc_detect(void)
{
#if CONFIG_NID_RTC_DS3231
    return NID_RTC_MODEL_DS3231;
#elif CONFIG_NID_RTC_DS1307
    return NID_RTC_MODEL_DS1307;
#else
    uint8_t orig = 0;
    uint8_t back = 0;
    if (rtc_read(RTC_PROBE_REG, &orig, 1) != ESP_OK) {
        return NID_RTC_MODEL_NONE;
    }
    const uint8_t test = (uint8_t)(orig ^ 0x15u);    /* bits 0, 2, 4 : toujours à 0 sur le DS3231 */
    if (rtc_write(RTC_PROBE_REG, &test, 1) != ESP_OK || rtc_read(RTC_PROBE_REG, &back, 1) != ESP_OK) {
        return NID_RTC_MODEL_NONE;
    }
    if (back == test) {
        rtc_write(RTC_PROBE_REG, &orig, 1);
        return NID_RTC_MODEL_DS1307;
    }
    return NID_RTC_MODEL_DS3231;
#endif
}

static void rtc_attach(i2c_master_bus_handle_t bus)
{
#if CONFIG_NID_RTC_NONE
    (void)bus;
#else
    if (s_rtc_tried || bus == NULL) {
        return;
    }
    s_rtc_tried = true;
    if (i2c_master_probe(bus, CONFIG_NID_RTC_I2C_ADDR, RTC_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGI(TAG, "pas d'horloge externe à l'adresse 0x%02x : horloge interne seule", CONFIG_NID_RTC_I2C_ADDR);
        return;
    }
    const i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = CONFIG_NID_RTC_I2C_ADDR,
        .scl_speed_hz = RTC_I2C_HZ,
    };
    if (i2c_master_bus_add_device(bus, &dev, &s_rtc) != ESP_OK) {
        s_rtc = NULL;
        return;
    }
    s_model = rtc_detect();
    if (s_model == NID_RTC_MODEL_NONE) {
        ESP_LOGW(TAG, "circuit à l'adresse 0x%02x muet : horloge externe ignorée", CONFIG_NID_RTC_I2C_ADDR);
        i2c_master_bus_rm_device(s_rtc);
        s_rtc = NULL;
    }
#endif
}

/** Heure de l'horloge externe ; ESP_ERR_INVALID_STATE si arrêtée, jamais réglée ou incohérente. */
static esp_err_t rtc_get(int64_t *utc)
{
    if (s_rtc == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t r[NID_RTC_REG_COUNT];
    esp_err_t err = rtc_read(RTC_REG_TIME, r, sizeof(r));
    if (err != ESP_OK) {
        return err;
    }
    if (s_model == NID_RTC_MODEL_DS1307 && (r[0] & DS1307_CH)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_model == NID_RTC_MODEL_DS3231) {
        uint8_t st = 0;
        err = rtc_read(DS3231_REG_STATUS, &st, 1);
        if (err != ESP_OK) {
            return err;
        }
        if (st & DS3231_OSF) {
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (!nid_rtc_decode(r, utc) || *utc < NID_CLOCK_VALID_MIN_UTC) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/** Écrit l'heure (secondes UTC) ; relance l'oscillateur et efface les drapeaux d'arrêt. */
static esp_err_t rtc_set(int64_t utc)
{
    if (s_rtc == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t r[NID_RTC_REG_COUNT];
    if (!nid_rtc_encode(utc, r)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = rtc_write(RTC_REG_TIME, r, sizeof(r));     /* CH = 0, mode 24 h */
    if (err != ESP_OK) {
        return err;
    }
    if (s_model == NID_RTC_MODEL_DS1307) {
        const uint8_t ctrl = 0x00;      /* sortie SQW coupée (moins de consommation sur pile) */
        return rtc_write(DS1307_REG_CONTROL, &ctrl, 1);
    }
    uint8_t v = 0;
    if (rtc_read(DS3231_REG_CONTROL, &v, 1) == ESP_OK && (v & DS3231_EOSC)) {
        v &= (uint8_t)~DS3231_EOSC;
        rtc_write(DS3231_REG_CONTROL, &v, 1);
    }
    if (rtc_read(DS3231_REG_STATUS, &v, 1) == ESP_OK && (v & DS3231_OSF)) {
        v &= (uint8_t)~DS3231_OSF;
        rtc_write(DS3231_REG_STATUS, &v, 1);
    }
    return ESP_OK;
}

/**
 * Écrit l'heure interne dans l'horloge externe. L'écriture des secondes remet
 * à zéro le diviseur du circuit : précis = attendre le passage de la seconde
 * (≈ 10 ms d'erreur, jusqu'à 1 s d'attente : mise à l'heure seulement) ; sinon
 * seconde la plus proche (± 0,5 s, aucune attente : chemin du réveil).
 */
static esp_err_t rtc_store_now(bool precise)
{
    if (s_rtc == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    int64_t sec;
    if (precise) {
        const int64_t wait_ms = 1000 - (now_us() % 1000000LL) / 1000;
        vTaskDelay(pdMS_TO_TICKS(wait_ms) > 0 ? pdMS_TO_TICKS(wait_ms) : 1);
        sec = (now_us() + 500000LL) / 1000000LL;    /* seconde qui vient de commencer */
    } else {
        sec = (now_us() + 500000LL) / 1000000LL;
    }
    esp_err_t err = rtc_set(sec);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "écriture de l'heure dans le %s impossible : %s", rtc_name(), esp_err_to_name(err));
    }
    return err;
}

/**
 * Démarrage : heure interne perdue → reprise de l'horloge externe ; heure
 * interne valide et horloge externe arrêtée ou décalée → horloge externe recalée.
 */
static void rtc_reconcile(void)
{
    if (s_rtc == NULL) {
        return;
    }
    int64_t ext = 0;
    const esp_err_t ext_err = rtc_get(&ext);
    if (!nid_clock_time_is_valid()) {
        if (ext_err == ESP_OK) {
            set_now_us(ext * 1000000LL + 500000LL);     /* milieu de la seconde lue */
            s_anchor_magic = ANCHOR_MAGIC;
            s_anchor_us = now_us();
            s_from_ext = true;
            char txt[32];
            nid_clock_format_local((time_t)ext, "%Y-%m-%d %H:%M:%S", txt, sizeof(txt));
            ESP_LOGI(TAG, "heure perdue : reprise du %s (%s, heure locale)", rtc_name(), txt);
        } else {
            ESP_LOGW(TAG, "heure perdue et %s %s : la régler depuis la page d'installation", rtc_name(),
                     ext_err == ESP_ERR_INVALID_STATE ? "arrêté ou jamais réglé (pile ?)" : "illisible");
        }
        return;
    }
    const int64_t now_s = now_us() / 1000000LL;
    if (ext_err != ESP_OK || nid_clock_abs64(ext - now_s) > RTC_RESYNC_S) {
        if (ext_err == ESP_OK) {
            ESP_LOGI(TAG, "%s décalé de %+lld s : recalé sur l'heure interne", rtc_name(), (long long)(ext - now_s));
        } else {
            ESP_LOGI(TAG, "%s arrêté ou jamais réglé : réglé sur l'heure interne", rtc_name());
        }
        rtc_store_now(false);
    }
}

/* ------------------------------------------------------------------------- */
/* API                                                                        */
/* ------------------------------------------------------------------------- */

esp_err_t nid_clock_init(i2c_master_bus_handle_t bus)
{
    if (s_inited) {
        if (bus != NULL && !s_rtc_tried) {      /* premier appel sans bus (horloge interne seule) */
            rtc_attach(bus);
            rtc_reconcile();
        }
        return ESP_OK;
    }
    s_source = detect_source();
    load_nvs();
    if (s_anchor_magic != ANCHOR_MAGIC) {
        /* Démarrage à froid : pas de point de départ (la compensation repart d'ici). */
        s_anchor_magic = ANCHOR_MAGIC;
        s_anchor_us = 0;
    }
    s_inited = true;
    rtc_attach(bus);
    rtc_reconcile();

    if (s_source == NID_CLOCK_SRC_RC) {
        ESP_LOGW(TAG, "horloge lente sur l'oscillateur RC interne (quartz 32 kHz absent ou arrêté) : "
                 "dérive de plusieurs minutes par jour, l'heure sera corrigée à chaque passage");
    }
    char corr[24];
    nid_clock_ppb_str(s_corr_ppb, corr, sizeof(corr));
    ESP_LOGI(TAG, "horloge %s%s, correction de dérive %s (%" PRIu32 " mesure(s))", nid_clock_model_str(),
             vbat_present() ? ", pile de sauvegarde" : "", corr, s_samples);
    return ESP_OK;
}

nid_rtc_model_t nid_clock_model(void)
{
    return s_rtc != NULL ? s_model : NID_RTC_MODEL_NONE;
}

const char *nid_clock_model_str(void)
{
    const bool ext = s_rtc != NULL;
    const bool ds3231 = s_model == NID_RTC_MODEL_DS3231;
    switch (s_source) {
    case NID_CLOCK_SRC_XTAL32K:
        return !ext ? "interne (quartz 32 kHz)" : ds3231 ? "interne (quartz 32 kHz) + DS3231" : "interne (quartz 32 kHz) + DS1307";
    case NID_CLOCK_SRC_RC:
        return !ext ? "interne (oscillateur RC)" : ds3231 ? "interne (oscillateur RC) + DS3231" : "interne (oscillateur RC) + DS1307";
    default:
        return !ext ? "interne" : ds3231 ? "interne + DS3231" : "interne + DS1307";
    }
}

esp_err_t nid_clock_sync_from_rtc(bool *rtc_valid)
{
    if (!s_inited) {
        nid_clock_init(NULL);
    }
    const bool valid = nid_clock_time_is_valid();
    if (rtc_valid != NULL) {
        *rtc_valid = valid;
    }
    if (!valid) {
        s_anchor_us = 0;
        return ESP_ERR_INVALID_STATE;
    }
    /* Compensation de la dérive mesurée depuis le dernier point de départ. */
    const int64_t now = now_us();
    if (s_anchor_us == 0 || now < s_anchor_us) {
        s_anchor_us = now;
        return ESP_OK;
    }
    const int64_t delta = nid_clock_drift_delta_us(now - s_anchor_us, s_corr_ppb);
    if (delta != 0) {
        set_now_us(now + delta);
        s_anchor_us = now + delta;
        ESP_LOGD(TAG, "dérive compensée : %+lld µs", (long long)delta);
    }
    return ESP_OK;
}

esp_err_t nid_clock_set_time_ms(int64_t utc_ms)
{
    if (!s_inited) {
        nid_clock_init(NULL);
    }
    if (utc_ms < (int64_t)NID_CLOCK_VALID_MIN_UTC * 1000LL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Écart de la carte au moment du réglage (compensation à jour). Heure
     * reprise de l'horloge externe : pas de continuité, pas de mesure. */
    const bool was_valid = nid_clock_time_is_valid() && !s_from_ext;
    if (was_valid) {
        nid_clock_sync_from_rtc(NULL);
    }
    const int64_t board_ms = now_us() / 1000;

    nid_clock_drift_t m;
    const int32_t max_ppb = (s_source == NID_CLOCK_SRC_RC) ? NID_CLOCK_MAX_PPB_RC : NID_CLOCK_MAX_PPB_XTAL;
    const nid_clock_measure_t r = nid_clock_measure(was_valid, s_ref_ms, board_ms, utc_ms, s_corr_ppb, max_ppb, &m);
    char a[24], b[24];
    switch (r) {
    case NID_CLOCK_MEASURE_OK:
        nid_clock_ppb_str(s_corr_ppb, a, sizeof(a));
        nid_clock_ppb_str(m.new_corr_ppb, b, sizeof(b));
        ESP_LOGI(TAG, "écart de %+lld ms en %.1f h : correction de dérive %s → %s",
                 (long long)(board_ms - utc_ms), (double)m.elapsed_ms / 3.6e6, a, b);
        s_corr_ppb = m.new_corr_ppb;
        s_samples++;
        break;
    case NID_CLOCK_MEASURE_TOO_SOON:
        ESP_LOGI(TAG, "écart de %+lld ms (moins de 24 h depuis le réglage précédent : dérive non mesurée)",
                 (long long)(board_ms - utc_ms));
        break;
    case NID_CLOCK_MEASURE_IMPLAUSIBLE:
        ESP_LOGW(TAG, "écart de %+lld ms en %.1f h invraisemblable (heure réglée à la main ?) : dérive non mise à jour",
                 (long long)(board_ms - utc_ms), (double)m.elapsed_ms / 3.6e6);
        break;
    case NID_CLOCK_MEASURE_NO_REFERENCE:
    default:
        break;
    }

    set_now_us(utc_ms * 1000LL);
    s_anchor_magic = ANCHOR_MAGIC;
    s_anchor_us = utc_ms * 1000LL;
    /* La prochaine mesure part d'ici (l'écart vient d'être remis à zéro). */
    s_ref_ms = utc_ms;
    s_from_ext = false;
    save_nvs();
    if (s_rtc != NULL && rtc_store_now(true) == ESP_OK) {
        ESP_LOGI(TAG, "heure écrite dans le %s", rtc_name());
    }
    return ESP_OK;
}

esp_err_t nid_clock_set_time(time_t utc)
{
    return nid_clock_set_time_ms((int64_t)utc * 1000LL);
}

bool nid_clock_time_is_valid(void)
{
    return (int64_t)time(NULL) >= NID_CLOCK_VALID_MIN_UTC;
}

void nid_clock_get_info(nid_clock_info_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_inited) {
        nid_clock_init(NULL);
    }
    memset(out, 0, sizeof(*out));
    out->source = s_source;
    out->vbat = vbat_present();
    out->correction_ppb = s_corr_ppb;
    out->measurements = s_samples;
    out->last_set_utc = s_ref_ms / 1000;
    if (nid_clock_time_is_valid() && s_ref_ms > 0) {
        const int64_t since_s = (int64_t)time(NULL) - s_ref_ms / 1000;
        out->max_error_s = nid_clock_error_bound_s(since_s > 0 ? since_s : 0, ppm_bound());
    }
}

void nid_clock_set_timezone(const char *posix_tz)
{
    setenv("TZ", posix_tz, 1);
    tzset();
}

size_t nid_clock_format_local(time_t t, const char *fmt, char *buf, size_t len)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return strftime(buf, len, fmt, &tm);
}

esp_err_t nid_clock_set_alarm(time_t utc)
{
    (void)utc;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t nid_clock_clear_alarm(bool *fired)
{
    if (fired != NULL) {
        *fired = false;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t nid_clock_get_temperature(float *celsius)
{
    if (s_rtc == NULL || s_model != NID_RTC_MODEL_DS3231 || celsius == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t t[2];
    esp_err_t err = rtc_read(DS3231_REG_TEMP, t, sizeof(t));
    if (err == ESP_OK) {
        *celsius = (float)(int8_t)t[0] + (float)(t[1] >> 6) * 0.25f;
    }
    return err;
}

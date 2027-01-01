// splinter — BLE privacy / anti-tracking decoy for the ESP32 family (ESP-IDF + NimBLE)
//
// Continuously fabricates a churning crowd of plausible-but-fake BLE devices so
// that, in a space you control, a tracking/scanning system sees lots of ordinary
// traffic and your real device(s) do not stand out.
//
// Two build flavours, selected automatically by the target's BLE capability:
//   * Classic ESP32 (BT 4.2): ONE legacy advertiser, rotated at maximum rate —
//     a single MAC on air at a time that churns into a large crowd over time.
//   * BLE-5 chips, e.g. ESP32-C5 / C3 (CONFIG_BT_NIMBLE_EXT_ADV): up to
//     CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES *concurrent* legacy-PDU advertising
//     sets, each with its own MAC. Starts and refreshes are staggered by default.
//
// Decoy guardrails (see decoy_vendors.h): advertising is NON-CONNECTABLE and the
// payload is never shaped like Apple Continuity / Microsoft Swift Pair / Google
// Fast Pair, so it creates realistic presence without popping pairing dialogs on
// bystanders' devices.

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs_flash.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nimble/hci_common.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"

#include "decoy_vendors.h"

static const char *TAG = "splinter";

// ---- tunables -------------------------------------------------------------
#define SPLINTER_ROTATE_MS   250   // paced mode: delay between decoys (BENCHMARK=0)
#define SPLINTER_NAME_PROB    40   // % chance a decoy advertises a device name
#define SPLINTER_MFG_PROB     90   // % chance a decoy carries vendor mfg data
#define SPLINTER_ADV_MS      100   // on-air advertising interval per decoy (ms)
#define SPLINTER_STAGGER_REFRESH 1  // BLE 5: 1 = evenly spaced, 0 = grouped
#define SPLINTER_IDENTITY_LIFETIME_SECONDS 69  // BLE 5: seconds per identity
#define SPLINTER_RIDESHARE 1  // BLE 5: 1 = simulate trips, 0 = regular rotation
#define SPLINTER_TRIP_STAGE_SECONDS 69  // time between pickups or drop-offs

// 1 = flood/benchmark (max rate, reports devices/sec). 0 = paced decoy.
#define SPLINTER_BENCHMARK     1

// BLE advertising interval is expressed in 0.625 ms units.
#define ADV_ITVL_UNITS(ms)   ((uint16_t)(((ms) * 1000) / 625))

static volatile bool s_host_synced = false;

// Build a valid random-static address: 6 random bytes with the two most
// significant bits set (out[5] is the most-significant octet). Regenerates the
// astronomically rare all-zero / all-ones random part that NimBLE would reject.
static void make_random_static_addr(uint8_t out[6])
{
    for (;;) {
        for (int i = 0; i < 6; i++) {
            out[i] = (uint8_t)(esp_random() & 0xff);
        }
        out[5] |= 0xc0;

        int ones = __builtin_popcount(out[5] & 0x3f);
        for (int i = 0; i < 5; i++) {
            ones += __builtin_popcount(out[i]);
        }
        if (ones != 0 && ones != 46) {
            return;
        }
    }
}

// Shared: populate a non-connectable decoy's advertising fields. `mfg` must point
// to a >=10 byte scratch buffer that outlives the field's use/serialization. The
// manufacturer body is uniform random — intentionally NOT a pop-up-triggering
// Continuity / Swift Pair / Fast Pair shape.
static void build_decoy_fields(struct ble_hs_adv_fields *f, uint8_t *mfg)
{
    const vendor_t *v = &VENDORS[esp_random() % VENDOR_COUNT];

    memset(f, 0, sizeof(*f));
    f->flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    bool used_name = false;
    if (v->name != NULL && (esp_random() % 100) < SPLINTER_NAME_PROB) {
        f->name = (uint8_t *)v->name;
        f->name_len = strlen(v->name);
        f->name_is_complete = 1;
        used_name = true;
    }

    if ((esp_random() % 100) < SPLINTER_MFG_PROB) {
        size_t body = used_name ? 3 : (3 + (esp_random() % 5));
        mfg[0] = (uint8_t)(v->company_id & 0xff);
        mfg[1] = (uint8_t)((v->company_id >> 8) & 0xff);
        for (size_t i = 0; i < body; i++) {
            mfg[2 + i] = (uint8_t)(esp_random() & 0xff);
        }
        f->mfg_data = mfg;
        f->mfg_data_len = 2 + body;
    }

    f->tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    f->tx_pwr_lvl_is_present = 1;
}

#ifdef CONFIG_BT_NIMBLE_EXT_ADV
// =========================================================================
// BLE 5 path: several CONCURRENT extended-advertising instances (e.g. C5/C3)
// =========================================================================
#if CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES > 0
#define SPLINTER_INSTANCES   CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES
#else
#define SPLINTER_INSTANCES   1
#endif

// Configure one instance as a legacy-PDU, non-connectable advertiser so it is
// visible to ordinary (legacy) scanners. Done once per instance at startup.
static int configure_instance(uint8_t instance)
{
    struct ble_gap_ext_adv_params p;
    memset(&p, 0, sizeof(p));
    p.legacy_pdu    = 1;                 // legacy PDUs -> seen by all scanners
    p.connectable   = 0;
    p.scannable     = 0;                 // NONCONN legacy = legacy_pdu only
    p.own_addr_type = BLE_OWN_ADDR_RANDOM;
    p.primary_phy   = BLE_HCI_LE_PHY_1M;
    p.secondary_phy = BLE_HCI_LE_PHY_1M;
    p.sid           = instance;
    p.itvl_min      = ADV_ITVL_UNITS(SPLINTER_ADV_MS);
    p.itvl_max      = ADV_ITVL_UNITS(SPLINTER_ADV_MS + 30);
    p.tx_power      = 127;               // controller clamps to its max
    return ble_gap_ext_adv_configure(instance, &p, NULL, NULL, NULL);
}

// Keep the serialized payload as well as the address so a returning advertising
// set looks like the same device throughout a trip.
typedef struct {
    ble_addr_t addr;
    uint8_t data[BLE_HS_ADV_MAX_SZ];
    uint8_t len;
} decoy_identity_t;

static int make_identity(decoy_identity_t *identity)
{
    identity->addr.type = BLE_ADDR_RANDOM;
    make_random_static_addr(identity->addr.val);

    struct ble_hs_adv_fields fields;
    uint8_t mfg[10];
    build_decoy_fields(&fields, mfg);
    identity->len = 0;
    return ble_hs_adv_set_fields(&fields, identity->data, &identity->len, sizeof(identity->data));
}

static int advertise_identity(uint8_t instance, const decoy_identity_t *identity)
{
    ble_gap_ext_adv_stop(instance);      // ok if it wasn't running
    int rc = ble_gap_ext_adv_set_addr(instance, &identity->addr);
    if (rc != 0) return rc;

    struct os_mbuf *om = ble_hs_mbuf_from_flat(identity->data, identity->len);
    if (om == NULL) return BLE_HS_ENOMEM;
    rc = ble_gap_ext_adv_set_data(instance, om);   // consumes om
    if (rc != 0) return rc;

    return ble_gap_ext_adv_start(instance, 0, 0);  // duration 0 = forever
}

static void run_rideshare(void)
{
    enum { DRIVER, RIDER_A, RIDER_B, PEOPLE };
    // A shared ride: pick up A, pick up B, drop off A, drop off B, repeat.
    static const bool trips[][PEOPLE] = {
        {true, false, false}, {true, true, false},
        {true, true, true},   {true, false, true},
    };
    _Static_assert(SPLINTER_TRIP_STAGE_SECONDS >= PEOPLE, "Allow one second per occupant");
    decoy_identity_t devices[PEOPLE][SPLINTER_INSTANCES];
    bool aboard[PEOPLE] = {false};
    int on_air = -1;
    TickType_t next = xTaskGetTickCount();
    for (;;) {
        for (size_t stage = 0; stage < sizeof(trips) / sizeof(trips[0]); stage++) {
            for (int p = DRIVER; p < PEOPLE; p++) {
                if (aboard[p] == trips[stage][p]) continue;
                aboard[p] = trips[stage][p];
                ESP_LOGI(TAG, "Occupant %d %s", p, aboard[p] ? "boarded" : "left");
                if (!aboard[p]) continue;
                for (int i = 0; i < SPLINTER_INSTANCES; i++) {
                    int rc = make_identity(&devices[p][i]);
                    if (rc != 0) {
                        ESP_LOGE(TAG, "Cannot encode occupant %d device %d: rc=%d", p, i, rc);
                        devices[p][i].len = 0;
                    }
                }
            }

            int p = DRIVER;
            for (unsigned second = 0; second < SPLINTER_TRIP_STAGE_SECONDS; second++) {
                if (on_air != p) {
                    on_air = p;
                    for (uint8_t i = 0; i < SPLINTER_INSTANCES; i++) {
                        if (devices[p][i].len == 0) {
                            ble_gap_ext_adv_stop(i);
                            continue;
                        }
                        int rc = advertise_identity(i, &devices[p][i]);
                        if (rc != 0) {
                            ESP_LOGW(TAG, "Occupant %d device %u failed rc=%d", p, i, rc);
                            on_air = -1; // retry even if the same occupant is next
                        }
                    }
                }
                xTaskDelayUntil(&next, configTICK_RATE_HZ);
                do {
                    p = (p + 1) % PEOPLE;
                } while (!aboard[p]);
            }
        }
    }
}

static void splinter_run(void)
{
    for (uint8_t i = 0; i < SPLINTER_INSTANCES; i++) {
        int rc = configure_instance(i);
        if (rc != 0) {
            ESP_LOGW(TAG, "configure instance %u failed rc=%d", i, rc);
        }
    }
    if (SPLINTER_RIDESHARE) {
        run_rideshare();
        return;
    }
    ESP_LOGI(TAG, "BLE5: %d advertising sets, %d-second identity lifetime",
             SPLINTER_INSTANCES, SPLINTER_IDENTITY_LIFETIME_SECONDS);

    _Static_assert(SPLINTER_IDENTITY_LIFETIME_SECONDS >= 1 && SPLINTER_IDENTITY_LIFETIME_SECONDS <= 86400,
                   "BLE identity lifetime must be between 1 and 86400 seconds");
    const TickType_t lifetime = SPLINTER_IDENTITY_LIFETIME_SECONDS * configTICK_RATE_HZ;
    TickType_t refresh_at = xTaskGetTickCount();
    for (;;) {
        for (uint8_t i = 0; i < SPLINTER_INSTANCES; i++) {
            decoy_identity_t identity;
            int rc = make_identity(&identity);
            if (rc == 0) rc = advertise_identity(i, &identity);
            if (rc == 0) {
                ESP_LOGI(TAG, "Refreshed advertising set %u", i);
            } else {
                ESP_LOGW(TAG, "refresh instance %u failed rc=%d", i, rc);
            }

#if SPLINTER_STAGGER_REFRESH
            // Round slot boundaries, not individual delays, to keep the full lifetime.
            TickType_t slot_start = lifetime * i / SPLINTER_INSTANCES;
            TickType_t slot_end = lifetime * (i + 1) / SPLINTER_INSTANCES;
            TickType_t delay = slot_end - slot_start;
#else
            TickType_t delay = i + 1 == SPLINTER_INSTANCES ? lifetime : 0;
#endif
            if (delay > 0) {
                xTaskDelayUntil(&refresh_at, delay);
            }
        }
    }
}

#else
// =========================================================================
// Classic ESP32 (BT 4.2) path: one legacy advertiser, rotated fast
// =========================================================================

// Quiet (no per-cycle logging) so it can be driven at the controller's maximum
// identity-switch rate without the UART becoming the bottleneck.
static int start_one_decoy(void)
{
    int rc;

    uint8_t addr[6];
    make_random_static_addr(addr);
    rc = ble_hs_id_set_rnd(addr);
    if (rc != 0) return rc;

    struct ble_hs_adv_fields fields;
    uint8_t mfg[10];
    build_decoy_fields(&fields, mfg);

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) return rc;

    struct ble_gap_adv_params advp;
    memset(&advp, 0, sizeof(advp));
    advp.conn_mode = BLE_GAP_CONN_MODE_NON;   // non-connectable: pure presence
    advp.disc_mode = BLE_GAP_DISC_MODE_GEN;
    advp.itvl_min  = ADV_ITVL_UNITS(SPLINTER_ADV_MS);
    advp.itvl_max  = ADV_ITVL_UNITS(SPLINTER_ADV_MS + 30);

    return ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER,
                             &advp, NULL, NULL);
}

static void splinter_run(void)
{
#if SPLINTER_BENCHMARK
    ESP_LOGW(TAG, "BENCHMARK/flood: rotating one legacy advertiser at max rate");
    uint32_t t0 = esp_log_timestamp(), ok = 0, fail = 0;
    for (;;) {
        ble_gap_adv_stop();
        if (start_one_decoy() == 0) {
            ok++;
        } else {
            fail++;
        }
        uint32_t now = esp_log_timestamp();
        if (now - t0 >= 1000) {
            ESP_LOGW(TAG, "rate: %lu devices/sec (fail=%lu)",
                     (unsigned long)ok, (unsigned long)fail);
            ok = 0;
            fail = 0;
            t0 = now;
        }
    }
#else
    ESP_LOGI(TAG, "splinter active — rotating a decoy every %d ms", SPLINTER_ROTATE_MS);
    for (;;) {
        ble_gap_adv_stop();
        if (start_one_decoy() != 0) {
            ESP_LOGW(TAG, "decoy cycle failed");
        }
        vTaskDelay(pdMS_TO_TICKS(SPLINTER_ROTATE_MS));
    }
#endif
}
#endif // CONFIG_BT_NIMBLE_EXT_ADV

static void splinter_task(void *arg)
{
    while (!s_host_synced) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    splinter_run();
}

static void on_sync(void)
{
    s_host_synced = true;
    ESP_LOGI(TAG, "NimBLE host synced");
}

static void on_reset(int reason)
{
    s_host_synced = false;
    ESP_LOGW(TAG, "NimBLE host reset, reason=%d", reason);
}

static void nimble_host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // NimBLE logs every GAP procedure at INFO; at high rotation rates that UART
    // spam would dominate and throttle the loop. Keep only warnings+.
    esp_log_level_set("NimBLE", ESP_LOG_WARN);

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();

    nimble_port_freertos_init(nimble_host_task);
    xTaskCreate(splinter_task, "splinter", 4096, NULL, 5, NULL);
}

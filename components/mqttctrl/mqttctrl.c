#include "mqttctrl.h"
#include "settings.h"
#include "netclock.h"
#include "rtc_clock.h"
#include "antipoison.h"
#include "temps.h"
#include "alarm.h"
#include "control.h"
#include "netcfg.h"
#include "bh1750.h"
#include "shellytime.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"

static const char *TAG = "mqttctrl";

#define SW_VERSION   "0.6"
#define DISC_PREFIX  "homeassistant"        // HA default discovery prefix
#define STATE_PERIOD_MS 5000                // periodic full-state publish
#define MAX_ROM_LIST 8                      // discovered DS18B20 ROMs to list

// HA discovery goes out at QoS 0 (still retained). At QoS 1 every config sat in
// esp-mqtt's outbox until its PUBACK, and PUBACKs aren't read until the connect
// handler returns, so the ~60-entity burst held ~38 KB at once. Over TLS (which
// keeps ~33 KB) that took free heap down to 6.6 KB. QoS 0 loses nothing that
// matters: a message is only dropped if the connection drops, and every
// reconnect republishes all of discovery.
#define DISC_QOS 0

// Identifiers/topics, all derived from the STA MAC at start().
static char s_node[24];     // e.g. "nixie-a1b2c3"
static char s_base[40];     // e.g. "nixieclock/nixie-a1b2c3"
static char s_state[56];    // base/state
static char s_avail[56];    // base/availability
static char s_cmd[56];      // base/cmd   (we subscribe to base/cmd/#)
static char s_dev[200];     // shared HA "dev":{...} block

static esp_mqtt_client_handle_t s_client;
static volatile bool s_connected = false;

// Broker URI + credentials, kept alive for the client (it stores pointers).
static netcfg_t s_nc;
static char     s_uri[80];

// Build an MQTT config from the current netcfg creds. Refreshes s_nc/s_uri.
// TLS (mqtts://) checks the server cert against the built-in CA bundle
// (CONFIG_MBEDTLS_CERTIFICATE_BUNDLE, full set) and the host name, so the host
// must be the cert's DNS name, not an IP. mbedTLS doesn't check cert dates here
// (MBEDTLS_HAVE_TIME_DATE off), so a clock without valid time still connects.
static esp_mqtt_client_config_t build_cfg(void)
{
    netcfg_get(&s_nc);
    snprintf(s_uri, sizeof(s_uri), "%s://%s:%s",
             s_nc.mqtt_tls ? "mqtts" : "mqtt", s_nc.mqtt_host, s_nc.mqtt_port);
    esp_mqtt_client_config_t cfg = {
        // NULL for plain: esp_mqtt_set_config copies it, so a TLS -> plain
        // switch clears it.
        .broker.verification.crt_bundle_attach =
            s_nc.mqtt_tls ? esp_crt_bundle_attach : NULL,
        .broker.address.uri = s_uri,
        .credentials.username = s_nc.mqtt_user,
        .credentials.authentication.password = s_nc.mqtt_pass,
        .session.last_will = {
            .topic = s_avail,
            .msg = "offline",
            .msg_len = 0,
            .qos = 1,
            .retain = true,
        },
        .session.keepalive = 30,
        // The event handler publishes discovery + full state on connect/command,
        // which needs more than the default client-task stack.
        .task.stack_size = 8192,
    };
    return cfg;
}

// Last MQTT-pushed temperature per slot (centi-deg), echoed back so the HA
// number entity reflects the commanded value.
static int s_temp_in[TEMP_SLOTS];

// --- small helpers ----------------------------------------------------------
// Settings parsing/validation lives in the shared control core; mqttctrl only
// needs the bits used by state publishing + the temp-input echo below.
static const char *onoff(bool v) { return v ? "ON" : "OFF"; }

static const char *night_mode_name(uint8_t m)
{
    switch (m) {
    case NIGHT_MODE_SUN: return "sun";
    case NIGHT_MODE_LUX: return "lux";
    default:             return "fixed";
    }
}

static const char *src_name(uint8_t s)
{
    switch (s) {
    case TEMP_SRC_MQTT:    return "mqtt";
    case TEMP_SRC_DS18B20: return "ds18b20";
    case TEMP_SRC_SHELLY:  return "shelly";
    default:               return "none";
    }
}

// Parse a decimal temperature string ("23.45", "-5.3") to centi-degrees.
static int parse_centi(const char *s)
{
    double f = atof(s);
    return (int)(f * 100.0 + (f < 0 ? -0.5 : 0.5));
}

// Format centi-degrees as "23.45" / "-5.34" into buf.
static void fmt_centi(int centi, char *buf, size_t n)
{
    int v = centi, neg = v < 0;
    if (neg) v = -v;
    snprintf(buf, n, "%s%d.%02d", neg ? "-" : "", v / 100, v % 100);
}

// --- state publishing -------------------------------------------------------
static void publish_state(void)
{
    if (!s_connected) return;

    clock_settings_t c;
    settings_get(&c);

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int mins = lt.tm_hour * 60 + lt.tm_min;

    char ip[16] = "0.0.0.0";
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ipi;
    if (nif && esp_netif_get_ip_info(nif, &ipi) == ESP_OK)
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ipi.ip));

    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;

    // Per-slot current displayed temperature (or "None") and echoed input.
    // Every reading here feeds a numeric HA sensor (unit / dev_cla set): HA
    // rejects "unknown" with a ValueError, and if that happens on the
    // availability "online" transition the entity sticks at unavailable. "None"
    // (exact, capital N) is the payload HA's MQTT sensor maps to the unknown
    // state. /api/state (control.c) keeps "unknown": the web UI tests for it.
    char t0[12], t1[12], in0[12], in1[12];
    int16_t cv;
    if (temps_get(0, &cv)) fmt_centi(cv, t0, sizeof(t0)); else snprintf(t0, sizeof(t0), "None");
    if (temps_get(1, &cv)) fmt_centi(cv, t1, sizeof(t1)); else snprintf(t1, sizeof(t1), "None");
    fmt_centi(s_temp_in[0], in0, sizeof(in0));
    fmt_centi(s_temp_in[1], in1, sizeof(in1));
    char off0[12], off1[12];
    fmt_centi(c.temp_offset[0], off0, sizeof(off0));
    fmt_centi(c.temp_offset[1], off1, sizeof(off1));
    char lat[12], lon[12];
    fmt_centi(c.lat_e2, lat, sizeof(lat));   // e2 hundredths -> "50.08"
    fmt_centi(c.lon_e2, lon, sizeof(lon));
    int lux = bh1750_read_lux();

    // Assigned DS18B20 ROM per slot (16 hex, or "" if unset).
    char rom0[TEMP_ROM_STRLEN] = "", rom1[TEMP_ROM_STRLEN] = "";
    uint64_t a;
    memcpy(&a, c.temp_rom[0], 8); if (a) temps_rom_to_str(c.temp_rom[0], rom0);
    memcpy(&a, c.temp_rom[1], 8); if (a) temps_rom_to_str(c.temp_rom[1], rom1);

    // Discovered ROMs on the bus, comma-separated (for the read-only sensor).
    char roms[MAX_ROM_LIST * (TEMP_ROM_STRLEN + 1)] = "";
    char one[TEMP_ROM_STRLEN];
    char list[MAX_ROM_LIST][TEMP_ROM_STRLEN];
    int nr = temps_list_roms(list, MAX_ROM_LIST);
    for (int i = 0; i < nr; i++) {
        if (i) strlcat(roms, ",", sizeof(roms));
        snprintf(one, sizeof(one), "%s", list[i]);
        strlcat(roms, one, sizeof(roms));
    }
    if (nr == 0) snprintf(roms, sizeof(roms), "none");

    // Per-sensor readings keyed by ROM, e.g. {"EE06..":"23.45","9C06..":"5.10"}.
    // Each discovered DS18B20 has its own HA temperature entity reading from here
    // (see publish_ds_discovery), so a sensor that isn't assigned to a display
    // slot is still visible in Home Assistant.
    char dsobj[MAX_ROM_LIST * 40] = "";
    temps_ds_info_t dinfo[MAX_ROM_LIST];
    int nd = temps_list_ds(dinfo, MAX_ROM_LIST);
    for (int i = 0; i < nd; i++) {
        char tv[12];
        if (dinfo[i].valid) fmt_centi(dinfo[i].centi, tv, sizeof(tv));
        else snprintf(tv, sizeof(tv), "None");   // HA: unknown (see above)
        char de[64];
        snprintf(de, sizeof(de), "%s\"%s\":\"%s\"", i ? "," : "", dinfo[i].rom, tv);
        strlcat(dsobj, de, sizeof(dsobj));
    }

    char alstat[24];
    alarm_status_str(&c, &lt, alstat, sizeof(alstat));

    // Assigned Shelly MAC per slot (or "") and its battery % (or "None"; the
    // battery entity is numeric too, see the temperature note above).
    char mac0[18] = "", mac1[18] = "";
    static const uint8_t zmac[6] = {0};
    if (memcmp(c.shelly_mac[0], zmac, 6) != 0)
        snprintf(mac0, sizeof(mac0), "%02X:%02X:%02X:%02X:%02X:%02X",
                 c.shelly_mac[0][0], c.shelly_mac[0][1], c.shelly_mac[0][2],
                 c.shelly_mac[0][3], c.shelly_mac[0][4], c.shelly_mac[0][5]);
    if (memcmp(c.shelly_mac[1], zmac, 6) != 0)
        snprintf(mac1, sizeof(mac1), "%02X:%02X:%02X:%02X:%02X:%02X",
                 c.shelly_mac[1][0], c.shelly_mac[1][1], c.shelly_mac[1][2],
                 c.shelly_mac[1][3], c.shelly_mac[1][4], c.shelly_mac[1][5]);
    char bt0[12], bt1[12];
    int p0 = temps_battery(0), p1 = temps_battery(1);
    if (p0 < 0) snprintf(bt0, sizeof(bt0), "None"); else snprintf(bt0, sizeof(bt0), "%d", p0);
    if (p1 < 0) snprintf(bt1, sizeof(bt1), "None"); else snprintf(bt1, sizeof(bt1), "%d", p1);

    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
        "{\"brightness\":%u,\"night_enabled\":\"%s\",\"night_mode\":\"%s\","
        "\"latitude\":\"%s\",\"longitude\":\"%s\",\"sun_offset\":%d,"
        "\"bh1750\":\"%s\",\"lux\":%d,"
        "\"night_brightness\":%u,"
        "\"night_start\":\"%02u:%02u\",\"night_end\":\"%02u:%02u\","
        "\"blink_colon\":\"%s\",\"h24\":\"%s\",\"ap_enabled\":\"%s\","
        "\"ap_period\":%lu,\"ap_duration\":%lu,\"ap_speed\":%u,\"ap_anim\":\"%s\",\"ap_pause\":\"%s\","
        "\"alarm_enabled\":\"%s\",\"alarm_time\":\"%02u:%02u\",\"alarm_melody\":%u,"
        "\"alarm_snooze\":%u,\"alarm_ringing\":\"%s\",\"alarm_status\":\"%s\","
        "\"temp_enabled\":\"%s\","
        "\"temp1_src\":\"%s\",\"temp2_src\":\"%s\","
        "\"temp1_in\":%s,\"temp2_in\":%s,"
        "\"temp1_rom\":\"%s\",\"temp2_rom\":\"%s\",\"ds_roms\":\"%s\",\"ds\":{%s},"
        "\"temp1_mac\":\"%s\",\"temp2_mac\":\"%s\","
        "\"temp1_offset\":%s,\"temp2_offset\":%s,"
        "\"temp1_sec\":%u,\"temp1_len\":%u,\"temp2_sec\":%u,\"temp2_len\":%u,"
        "\"date_enabled\":\"%s\",\"date_sec\":%u,\"date_len\":%u,\"tz\":\"%s\","
        "\"shelly_time_daily\":\"%s\","
        "\"temp1\":\"%s\",\"temp2\":\"%s\","
        "\"temp1_batt\":\"%s\",\"temp2_batt\":\"%s\","
        "\"night_active\":\"%s\",\"synced\":\"%s\",\"rtc\":\"%s\","
        "\"ip\":\"%s\",\"rssi\":%d}",
        c.brightness, onoff(c.night_enabled), night_mode_name(c.night_mode),
        lat, lon, c.sun_offset_min, onoff(bh1750_present()), lux, c.night_brightness,
        c.night_start_min / 60, c.night_start_min % 60,
        c.night_end_min / 60, c.night_end_min % 60,
        onoff(c.blink_colon), onoff(c.h24), onoff(c.ap_enabled),
        (unsigned long)(c.ap_period_s / 60), (unsigned long)(c.ap_duration_ms / 1000),
        c.ap_step_ms, antipoison_anim_name(c.ap_anim), onoff(c.ap_pause_ild),
        onoff(c.alarm_enabled), c.alarm_hour, c.alarm_min, c.alarm_melody,
        c.alarm_snooze_min, onoff(alarm_is_ringing()), alstat,
        onoff(c.temp_enabled),
        src_name(c.temp_src[0]), src_name(c.temp_src[1]),
        in0, in1, rom0, rom1, roms, dsobj, mac0, mac1, off0, off1,
        c.temp_sec[0], c.temp_len[0], c.temp_sec[1], c.temp_len[1],
        onoff(c.date_enabled), c.date_sec, c.date_len, c.tz,
        onoff(c.shelly_time_daily == SHELLY_TIME_DAILY_ON),
        t0, t1, bt0, bt1,
        onoff(settings_is_night_now(&c, now, mins)), onoff(netclock_synced()),
        onoff(rtc_present()), ip, rssi);
    if (n > 0)
        esp_mqtt_client_publish(s_client, s_state, buf, 0, 0, 0);
}

// --- HA discovery -----------------------------------------------------------
// Entity with state: `comp` is the HA platform; `field` is the JSON key in the
// state payload; `extra` carries command_topic + platform-specific keys and
// must start with a comma (or be "").
static void disc(const char *comp, const char *suffix, const char *name,
                 const char *field, const char *extra)
{
    char topic[140];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config",
             DISC_PREFIX, comp, s_node, suffix);

    char buf[760];
    snprintf(buf, sizeof(buf),
        "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"avty_t\":\"%s\","
        "\"stat_t\":\"%s\",\"val_tpl\":\"{{value_json.%s}}\"%s,%s}",
        name, s_node, suffix, s_avail, s_state, field, extra, s_dev);

    esp_mqtt_client_publish(s_client, topic, buf, 0, DISC_QOS, true);
}

// Command-only entity (e.g. a button): no state topic.
static void disc_cmd(const char *comp, const char *suffix, const char *name,
                     const char *extra)
{
    char topic[140];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config",
             DISC_PREFIX, comp, s_node, suffix);

    char buf[600];
    snprintf(buf, sizeof(buf),
        "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"avty_t\":\"%s\"%s,%s}",
        name, s_node, suffix, s_avail, extra, s_dev);

    esp_mqtt_client_publish(s_client, topic, buf, 0, DISC_QOS, true);
}

// Remove a previously-published discovery entity (retained empty payload), so
// Home Assistant drops it instead of leaving a stale entity behind.
static void disc_remove(const char *comp, const char *suffix)
{
    char topic[140];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config",
             DISC_PREFIX, comp, s_node, suffix);
    esp_mqtt_client_publish(s_client, topic, "", 0, DISC_QOS, true);
}

static void publish_discovery(void)
{
    char ex[260];

    // Controllable: brightness (number slider)
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/brightness\",\"min\":0,\"max\":255,\"step\":1,\"mode\":\"slider\"", s_cmd);
    disc("number", "brightness", "Brightness", "brightness", ex);

    // Night dimming enable (switch)
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/night_enabled\"", s_cmd);
    disc("switch", "night_enabled", "Night dimming", "night_enabled", ex);

    // Night mode: fixed window / sunrise-sunset / BH1750 lux (select). All three
    // are always offered in HA; "lux" simply falls back to sun if no sensor.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/night_mode\",\"options\":[\"fixed\",\"sun\",\"lux\"]", s_cmd);
    disc("select", "night_mode", "Night mode", "night_mode", ex);

    // Latitude / longitude for the sunrise-sunset calc (numbers, degrees).
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/latitude\",\"min\":-90,\"max\":90,\"step\":0.01,"
        "\"mode\":\"box\",\"entity_category\":\"config\"", s_cmd);
    disc("number", "latitude", "Latitude", "latitude", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/longitude\",\"min\":-180,\"max\":180,\"step\":0.01,"
        "\"mode\":\"box\",\"entity_category\":\"config\"", s_cmd);
    disc("number", "longitude", "Longitude", "longitude", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/sun_offset\",\"min\":-120,\"max\":120,\"step\":5,"
        "\"unit_of_meas\":\"min\",\"mode\":\"box\",\"entity_category\":\"config\"", s_cmd);
    disc("number", "sun_offset", "Twilight offset", "sun_offset", ex);

    // Ambient light from the BH1750 (sensor; -1 / stays put when none present).
    snprintf(ex, sizeof(ex),
        ",\"unit_of_meas\":\"lx\",\"dev_cla\":\"illuminance\","
        "\"entity_category\":\"diagnostic\"");
    disc("sensor", "lux", "Ambient light", "lux", ex);

    // Night brightness (number)
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/night_brightness\",\"min\":0,\"max\":255,\"step\":1,\"mode\":\"slider\"", s_cmd);
    disc("number", "night_brightness", "Night brightness", "night_brightness", ex);

    // Night start / end (text HH:MM)
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/night_start\",\"pattern\":\"^[0-2][0-9]:[0-5][0-9]$\"", s_cmd);
    disc("text", "night_start", "Night start", "night_start", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/night_end\",\"pattern\":\"^[0-2][0-9]:[0-5][0-9]$\"", s_cmd);
    disc("text", "night_end", "Night end", "night_end", ex);

    // Colon blink + 24h format (switches)
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/blink_colon\"", s_cmd);
    disc("switch", "blink_colon", "Blink colon", "blink_colon", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/h24\"", s_cmd);
    disc("switch", "h24", "24-hour format", "h24", ex);

    // Anti-poison enable (switch) + manual trigger (button)
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/ap_enabled\"", s_cmd);
    disc("switch", "ap_enabled", "Anti-poisoning", "ap_enabled", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/antipoison_now\"", s_cmd);
    disc_cmd("button", "antipoison_now", "Anti-poison now", ex);
    // Scrub tuning: interval, length, speed, animation, pause-for-interludes.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/ap_period\",\"min\":1,\"max\":1440,\"step\":1,\"unit_of_meas\":\"min\","
        "\"entity_category\":\"config\"", s_cmd);
    disc("number", "ap_period", "Anti-poison interval", "ap_period", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/ap_duration\",\"min\":1,\"max\":120,\"step\":1,\"unit_of_meas\":\"s\","
        "\"entity_category\":\"config\"", s_cmd);
    disc("number", "ap_duration", "Anti-poison length", "ap_duration", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/ap_speed\",\"min\":20,\"max\":1000,\"step\":10,\"unit_of_meas\":\"ms\","
        "\"entity_category\":\"config\"", s_cmd);
    disc("number", "ap_speed", "Anti-poison step time", "ap_speed", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/ap_anim\",\"options\":[\"cascade\",\"sync\",\"random\",\"reels\",\"wave\",\"mix\"],"
        "\"entity_category\":\"config\"", s_cmd);
    disc("select", "ap_anim", "Anti-poison animation", "ap_anim", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/ap_pause\",\"entity_category\":\"config\"", s_cmd);
    disc("switch", "ap_pause", "Anti-poison: pause for interludes", "ap_pause", ex);

    // Alarm: enable (switch), time (text), melody (number)
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/alarm_enabled\"", s_cmd);
    disc("switch", "alarm_enabled", "Alarm", "alarm_enabled", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/alarm_time\",\"pattern\":\"^[0-2][0-9]:[0-5][0-9]$\"", s_cmd);
    disc("text", "alarm_time", "Alarm time", "alarm_time", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/alarm_melody\",\"min\":0,\"max\":7,\"step\":1", s_cmd);
    disc("number", "alarm_melody", "Alarm melody", "alarm_melody", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/alarm_snooze\",\"min\":1,\"max\":60,\"step\":1,\"unit_of_meas\":\"min\"", s_cmd);
    disc("number", "alarm_snooze", "Snooze minutes", "alarm_snooze", ex);
    // Day-of-week mask (bit0=Sun..bit6=Sat; 0=every day). Exposed as a raw 0-127
    // number; the web UI offers friendly day checkboxes that compute the same.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/alarm_dow\",\"min\":0,\"max\":127,\"step\":1", s_cmd);
    disc("number", "alarm_dow", "Alarm days (bitmask)", "alarm_dow", ex);
    disc("binary_sensor", "alarm_ringing", "Alarm ringing", "alarm_ringing", "");
    // Human-readable state ("ringing" / "snoozed 6m" / "off 23h59m" / "armed 7h12m").
    disc("sensor", "alarm_status", "Alarm status", "alarm_status", "");
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/alarm_snooze_now\"", s_cmd);
    disc_cmd("button", "alarm_snooze_now", "Snooze", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/alarm_dismiss\"", s_cmd);
    disc_cmd("button", "alarm_dismiss", "Dismiss alarm", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/alarm_test\"", s_cmd);
    disc_cmd("button", "alarm_test", "Test melody", ex);

    // Temperature display: master enable + decimals + per-slot source/input/reading
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/temp_enabled\"", s_cmd);
    disc("switch", "temp_enabled", "Temperature display", "temp_enabled", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/temp_decimals\",\"min\":0,\"max\":2,\"step\":1", s_cmd);
    disc("number", "temp_decimals", "Temp decimals", "temp_decimals", ex);

    for (int i = 0; i < TEMP_SLOTS; i++) {
        int n = i + 1;
        char suf[20], nm[28];

        snprintf(suf, sizeof(suf), "temp%d_src", n);
        snprintf(nm, sizeof(nm), "Temp slot %d source", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_source\",\"options\":[\"none\",\"mqtt\",\"ds18b20\",\"shelly\"]", s_cmd, n);
        disc("select", suf, nm, suf, ex);

        // Interlude schedule for this slot: which second it shows + how long.
        snprintf(suf, sizeof(suf), "temp%d_sec", n);
        snprintf(nm, sizeof(nm), "Temp slot %d second", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_sec\",\"min\":0,\"max\":59,\"step\":1,"
            "\"entity_category\":\"config\"", s_cmd, n);
        disc("number", suf, nm, suf, ex);
        snprintf(suf, sizeof(suf), "temp%d_len", n);
        snprintf(nm, sizeof(nm), "Temp slot %d length", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_len\",\"min\":1,\"max\":8,\"step\":1,\"unit_of_meas\":\"s\","
            "\"entity_category\":\"config\"", s_cmd, n);
        disc("number", suf, nm, suf, ex);

        snprintf(suf, sizeof(suf), "temp%d_in", n);
        snprintf(nm, sizeof(nm), "Temp slot %d input", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_input\",\"min\":-50,\"max\":80,\"step\":0.01,"
            "\"unit_of_meas\":\"\\u00b0C\",\"mode\":\"box\"", s_cmd, n);
        disc("number", suf, nm, suf, ex);

        // DS18B20 ROM assignment for this slot (paste a 16-hex address; only
        // used when the slot source is ds18b20). See the "DS18B20 sensors"
        // sensor for the list of addresses present on the bus.
        snprintf(suf, sizeof(suf), "temp%d_rom", n);
        snprintf(nm, sizeof(nm), "Temp slot %d DS18B20 ROM", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_rom\",\"pattern\":\"^([0-9A-Fa-f]{16})?$\"", s_cmd, n);
        disc("text", suf, nm, suf, ex);

        // Shelly BLU MAC for this slot (used when source is shelly). The web UI
        // has a live picker; this text entity is the HA-side equivalent.
        snprintf(suf, sizeof(suf), "temp%d_mac", n);
        snprintf(nm, sizeof(nm), "Temp slot %d Shelly MAC", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_mac\",\"pattern\":\"^([0-9A-Fa-f:]{17})?$\"", s_cmd, n);
        disc("text", suf, nm, suf, ex);

        // Calibration offset added to this slot's reading before it is shown /
        // reported. Command routes through control_apply_kv (temp%d_offset).
        snprintf(suf, sizeof(suf), "temp%d_offset", n);
        snprintf(nm, sizeof(nm), "Temp slot %d offset", n);
        snprintf(ex, sizeof(ex),
            ",\"cmd_t\":\"%s/temp%d_offset\",\"min\":-10,\"max\":10,\"step\":0.1,"
            "\"unit_of_meas\":\"\\u00b0C\",\"mode\":\"box\",\"entity_category\":\"config\"", s_cmd, n);
        disc("number", suf, nm, suf, ex);

        snprintf(suf, sizeof(suf), "temp%d", n);
        snprintf(nm, sizeof(nm), "Temp slot %d", n);
        snprintf(ex, sizeof(ex),
            ",\"unit_of_meas\":\"\\u00b0C\",\"dev_cla\":\"temperature\"");
        disc("sensor", suf, nm, suf, ex);

        // Battery of the slot's Shelly sensor. Non-Shelly sources publish "None",
        // which HA shows as unknown (see publish_state).
        snprintf(suf, sizeof(suf), "temp%d_batt", n);
        snprintf(nm, sizeof(nm), "Temp slot %d battery", n);
        snprintf(ex, sizeof(ex),
            ",\"unit_of_meas\":\"%%\",\"dev_cla\":\"battery\",\"entity_category\":\"diagnostic\"");
        disc("sensor", suf, nm, suf, ex);
    }

    // Date interlude: enable + which second + how long.
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/date_enabled\"", s_cmd);
    disc("switch", "date_enabled", "Date display", "date_enabled", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/date_sec\",\"min\":0,\"max\":59,\"step\":1,"
        "\"entity_category\":\"config\"", s_cmd);
    disc("number", "date_sec", "Date second", "date_sec", ex);
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/date_len\",\"min\":1,\"max\":8,\"step\":1,\"unit_of_meas\":\"s\","
        "\"entity_category\":\"config\"", s_cmd);
    disc("number", "date_len", "Date length", "date_len", ex);

    // Timezone (POSIX string). Command routes through control_apply_kv.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/tz\",\"entity_category\":\"config\"", s_cmd);
    disc("text", "tz", "Timezone (POSIX)", "tz", ex);

    // Shelly BLE time beacon: optional daily sync (yields to NTP) + sync-now button.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/shelly_time_daily\",\"entity_category\":\"config\"", s_cmd);
    disc("switch", "shelly_time_daily", "Daily Shelly time sync", "shelly_time_daily", ex);
    snprintf(ex, sizeof(ex), ",\"cmd_t\":\"%s/shelly_sync\",\"entity_category\":\"config\"", s_cmd);
    disc_cmd("button", "shelly_sync", "Sync time from Shelly", ex);

    // Discovered DS18B20 ROM addresses on the bus (read-only, comma-separated).
    disc("sensor", "ds_roms", "DS18B20 sensors", "ds_roms", "");

    // Read-only sensors. (The Time sensor was removed — it republished every 5 s
    // and just spammed HA logs; delete any retained discovery from older builds.)
    disc_remove("sensor", "time");
    snprintf(ex, sizeof(ex), ",\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\"");
    disc("sensor", "rssi", "WiFi signal", "rssi", ex);
    disc("sensor", "ip", "IP address", "ip", "");
    disc("binary_sensor", "synced", "Time synced", "synced", "");
    disc("binary_sensor", "night_active", "Night active", "night_active", "");
    disc("binary_sensor", "rtc", "RTC present", "rtc", "");

    // Factory reset (destructive): a button whose press payload is a fixed token,
    // so a stray/retained empty message can't trigger a wipe. Marked as a config
    // entity + restart device-class so HA styles it as a system action.
    snprintf(ex, sizeof(ex),
        ",\"cmd_t\":\"%s/factory_reset\",\"payload_press\":\"RESET\","
        "\"entity_category\":\"config\",\"device_class\":\"restart\"", s_cmd);
    disc_cmd("button", "factory_reset", "Factory reset", ex);

    ESP_LOGI(TAG, "published HA discovery for %s", s_node);
}

// One HA temperature sensor per DS18B20 on the bus. These are dynamic (the set
// depends on what's wired up), so unlike the static entities above they're
// (re)published whenever the bus scan changes. Each reads its value out of the
// "ds" object in the state payload, keyed by ROM — so even a sensor that isn't
// assigned to a display slot shows up in Home Assistant.
static void disc_ds(const char *rom)
{
    char topic[160];
    snprintf(topic, sizeof(topic), "%s/sensor/%s/ds_%s/config",
             DISC_PREFIX, s_node, rom);
    char buf[800];
    snprintf(buf, sizeof(buf),
        "{\"name\":\"DS18B20 %s\",\"uniq_id\":\"%s_ds_%s\",\"avty_t\":\"%s\","
        "\"stat_t\":\"%s\",\"val_tpl\":\"{{value_json.ds['%s']}}\","
        "\"unit_of_meas\":\"\\u00b0C\",\"dev_cla\":\"temperature\",%s}",
        rom + 10, s_node, rom, s_avail, s_state, rom, s_dev);
    esp_mqtt_client_publish(s_client, topic, buf, 0, DISC_QOS, true);
}

static void publish_ds_discovery(void)
{
    char list[MAX_ROM_LIST][TEMP_ROM_STRLEN];
    int nr = temps_list_roms(list, MAX_ROM_LIST);
    for (int i = 0; i < nr; i++) disc_ds(list[i]);
    if (nr) ESP_LOGI(TAG, "published %d DS18B20 sensor entities", nr);
}

// --- command handling -------------------------------------------------------
static void handle_command(const char *topic, int tlen, const char *data, int dlen)
{
    // topic = base/cmd/<name> ; isolate <name>.
    int plen = (int)strlen(s_cmd) + 1;   // base/cmd + '/'
    if (tlen <= plen) return;
    const char *name = topic + plen;
    int nlen = tlen - plen;

    char val[24];
    int vl = dlen < (int)sizeof(val) - 1 ? dlen : (int)sizeof(val) - 1;
    memcpy(val, data, vl);
    val[vl] = '\0';

    // Commands that don't touch the settings blob.
    #define ISN(s) (nlen == (int)strlen(s) && strncmp(name, s, nlen) == 0)
    if (ISN("antipoison_now")) {
        antipoison_trigger();
        ESP_LOGI(TAG, "cmd antipoison_now");
        return;
    }
    if (ISN("alarm_snooze_now")) { alarm_snooze();  publish_state(); return; }
    if (ISN("alarm_dismiss"))    { alarm_dismiss(); publish_state(); return; }
    if (ISN("alarm_test"))       { alarm_preview_melody(); return; }
    if (ISN("shelly_sync"))      { shellytime_request_sync(); ESP_LOGI(TAG, "cmd shelly_sync"); return; }
    if (ISN("factory_reset")) {
        // Require the exact token so an accidental/empty payload can't wipe NVS.
        if (vl == 5 && strncmp(val, "RESET", 5) == 0) {
            ESP_LOGW(TAG, "factory_reset command accepted");
            netcfg_factory_reset();   // erases NVS + reboots (does not return)
        }
        ESP_LOGW(TAG, "factory_reset ignored (bad token '%s')", val);
        return;
    }
    if (ISN("temp1_input") || ISN("temp2_input")) {
        int slot = (name[4] == '2') ? 1 : 0;
        int centi = parse_centi(val);
        s_temp_in[slot] = centi;
        temps_set_mqtt(slot, centi);
        ESP_LOGI(TAG, "cmd temp%d_input = %s", slot + 1, val);
        publish_state();
        return;
    }
    #undef ISN

    // Everything else is a settings key, handled by the shared control core.
    char key[24];
    int kl = nlen < (int)sizeof(key) - 1 ? nlen : (int)sizeof(key) - 1;
    memcpy(key, name, kl);
    key[kl] = '\0';

    if (control_apply_kv(key, val, vl))
        publish_state();             // reflect the change back immediately
    else
        ESP_LOGW(TAG, "ignored cmd %s = %s", key, val);
}

// --- MQTT events ------------------------------------------------------------
// Heap snapshot for the log (the clock has no serial). A TLS handshake needs
// roughly 40 KB, including one ~17 KB contiguous block for the mbedTLS input
// buffer. "min" is the low-water mark since boot: compare it at "connecting"
// and "connected" to see what the handshake cost.
static void log_heap(const char *when)
{
    ESP_LOGI(TAG, "heap %s: free %u, min %u, largest block %u", when,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args; (void)base;
    esp_mqtt_event_handle_t e = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_BEFORE_CONNECT:
        log_heap("connecting");
        break;
    case MQTT_EVENT_ERROR:
        if (e->error_handle &&
            e->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            // esp-tls codes: 0x801a = handshake failed, 0x8017 = SSL setup
            // failed (often out of memory), 0x8001 = DNS lookup failed;
            // nonzero cert flags = the server cert was rejected.
            ESP_LOGW(TAG, "transport error: esp-tls 0x%x, tls stack -0x%x, "
                     "cert flags 0x%x, errno %d",
                     e->error_handle->esp_tls_last_esp_err,
                     -e->error_handle->esp_tls_stack_err,
                     e->error_handle->esp_tls_cert_verify_flags,
                     e->error_handle->esp_transport_sock_errno);
        } else if (e->error_handle &&
                   e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            ESP_LOGW(TAG, "broker refused connection (code %d)",
                     e->error_handle->connect_return_code);
        }
        break;
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "broker connected (%s)", s_nc.mqtt_tls ? "TLS" : "plain");
        log_heap("connected");
        esp_mqtt_client_publish(s_client, s_avail, "online", 0, 1, true);
        {
            char sub[60];
            snprintf(sub, sizeof(sub), "%s/#", s_cmd);
            esp_mqtt_client_subscribe(s_client, sub, 0);
        }
        publish_discovery();
        publish_ds_discovery();
        publish_state();
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "broker disconnected");
        break;
    case MQTT_EVENT_DATA:
        handle_command(e->topic, e->topic_len, e->data, e->data_len);
        break;
    default:
        break;
    }
}

// Periodic state publisher (also publishes promptly when settings change).
static void state_task(void *arg)
{
    (void)arg;
    uint32_t last_ver = settings_version();
    uint32_t last_scan = temps_scan_generation();
    int64_t last_pub = 0;
    for (;;) {
        if (s_connected) {
            uint32_t v = settings_version();
            uint32_t sg = temps_scan_generation();
            int64_t now = esp_timer_get_time() / 1000;
            bool scan_changed = (sg != last_scan);
            if (v != last_ver || scan_changed || now - last_pub >= STATE_PERIOD_MS) {
                last_ver = v;
                last_scan = sg;
                last_pub = now;
                if (scan_changed) publish_ds_discovery();   // new/removed sensors
                publish_state();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void mqttctrl_start(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_node, sizeof(s_node), "nixie-%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_base, sizeof(s_base), "nixieclock/%s", s_node);
    snprintf(s_state, sizeof(s_state), "%s/state", s_base);
    snprintf(s_avail, sizeof(s_avail), "%s/availability", s_base);
    snprintf(s_cmd, sizeof(s_cmd), "%s/cmd", s_base);
    snprintf(s_dev, sizeof(s_dev),
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Nixie Clock\","
        "\"mf\":\"Michal\",\"mdl\":\"UCB32 Nixie\",\"sw\":\"%s\"}",
        s_node, SW_VERSION);

    esp_mqtt_client_config_t cfg = build_cfg();
    s_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    // No broker configured (e.g. after a factory reset with WiFi-only provisioning)
    // -> create the client but don't connect, so we're not spinning on errors to a
    // bogus mqtt://:1883. mqttctrl_reconnect() starts it once a host is set.
    if (s_nc.mqtt_host[0]) {
        esp_mqtt_client_start(s_client);
        ESP_LOGI(TAG, "MQTT client started -> %s (node %s)", s_uri, s_node);
    } else {
        ESP_LOGI(TAG, "MQTT idle: no broker configured (node %s)", s_node);
    }

    // 8 KB stack: publish_state builds a ~1.5 KB JSON buffer plus the DS-sensor
    // list, and publish_ds_discovery has an ~800 B per-entity buffer — too much
    // for the default 4 KB.
    xTaskCreate(state_task, "mqtt_state", 8192, NULL, 4, NULL);
}

void mqttctrl_reconnect(void)
{
    if (!s_client) return;
    esp_mqtt_client_config_t cfg = build_cfg();

    if (!s_nc.mqtt_host[0]) {
        // Broker cleared -> stop the client and go idle.
        esp_mqtt_client_stop(s_client);
        s_connected = false;
        ESP_LOGI(TAG, "MQTT stopped: no broker configured");
        return;
    }

    // Apply the new broker/credentials. start() if it was idle, else bounce it.
    esp_mqtt_set_config(s_client, &cfg);
    if (esp_mqtt_client_start(s_client) == ESP_OK) {
        ESP_LOGI(TAG, "MQTT started -> %s", s_uri);
    } else {
        // Already running: reconnect with the new config.
        esp_mqtt_client_disconnect(s_client);
        esp_mqtt_client_reconnect(s_client);
        ESP_LOGI(TAG, "MQTT reconnecting -> %s", s_uri);
    }
}

bool mqttctrl_connected(void)
{
    return s_connected;
}

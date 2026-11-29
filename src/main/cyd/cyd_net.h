#pragma once
/* The board's Wi-Fi connection, clock and upload server: system settings
 * (MENU -> WI-FI SETUP, plug_setup.c), used by the tools that need a network.
 *
 * The SDR and Wi-Fi share one radio, so the board is online only while
 * somebody holds the radio: net_radio_take(), net_up(), net_poll() until
 * NET_UP, ..., net_down(), net_radio_give(). All calls from the app task. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_netif.h"

#define NET_PW_MAX    65
#define NET_URL_MAX   96
#define NET_TOKEN_MAX 96

typedef enum { NET_OFF, NET_JOINING, NET_UP, NET_FAILED } net_state_t;

/* At boot: settings from NVS, time zone. */
void net_init(void);

/* ---------- the network ---------- */
bool net_have(void);
const char *net_ssid(void);
/* Password on record for a network (this one, or WI-FI WATCH's). */
bool net_known_password(const char *ssid, char *out, size_t n);
/* Use this network for the next net_up(). It replaces the saved one only once
 * the board got an IP address with it: a wrong password never replaces a
 * working one. */
void net_candidate(const char *ssid, const char *pw);
void net_candidate_drop(void);
void net_forget(void);

/* ---------- the connection ---------- */
void net_radio_take(void); /* from the SDR, all bands */
void net_radio_give(void); /* also drops the connection */
void net_up(void);
void net_down(void);
net_state_t net_poll(void);
/* "TIMED OUT", "WRONG PASSWORD?": why NET_FAILED */
const char *net_fail_text(void);
/* 0 while not connected, network byte order */
uint32_t net_ip(void);
/* The one STA interface (WI-FI WATCH joins by itself). NULL: no memory. */
esp_netif_t *net_netif(void);

/* ---------- the clock ---------- */
/* Start (again) asking the time servers; needs an IP address. */
void net_sntp_start(void);
/* Set by a time server since boot: the last moment it was, on both clocks. */
bool net_clock(int64_t *t_us, int64_t *epoch_ms);
/* Local time minus UTC now, minutes. */
int net_tz_minutes(void);
const char *net_tz_name(void);
void net_tz_next(void);
bool net_boot_sync(void);
void net_boot_sync_set(bool on);
/* Join, set the clock, leave; blocks up to ms. For the start-up screen. */
bool net_sync_blocking(uint32_t ms);

/* ---------- the upload server (SURVEY) ---------- */
const char *net_url(void);
const char *net_token(void);
void net_server_set(const char *url, const char *token); /* NULL = keep */
/* Read /survey.conf (api_url=..., SURVEY_TOKEN=...) from the SD card into the
 * settings and delete the file. Returns true when something was taken over. */
bool net_import_conf(void);

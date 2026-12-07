// Copy this file to config.h (git-ignored) and fill in real values.
// Never commit config.h.
#pragma once

#define WIFI_SSID      "your-wifi-ssid"
#define WIFI_PASSWORD  "your-wifi-password"

#define NETPIE_HOST    "mqtt.netpie.io"
#define NETPIE_PORT    8883
#define NETPIE_CLIENT  "netpie-client-id"
#define NETPIE_TOKEN   "netpie-token"
#define NETPIE_SECRET  "netpie-secret"

// Discord webhook URL. Leave "" to disable alerts.
#define WEBHOOK_URL    ""

#define OTA_HOSTNAME   "gateway-esp32"
#define OTA_PASSWORD   "change-me"

// Demo thresholds (same as simulator/thresholds.example.json hazard values).
// These are not validated battery-safety limits.
#define TEMP_THRESHOLD 55.0f
#define GAS_THRESHOLD  2500

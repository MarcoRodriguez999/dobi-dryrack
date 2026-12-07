#pragma once

constexpr char WIFI_SSID[] = "";
constexpr char WIFI_PASSWORD[] = "";
constexpr char DOBI_DEVICE_ID[] = "dobidryrack-01";
constexpr char DOBI_PROVISION_KEY[] = "";

// Deja DOBI_MQTT_URL vacia para enviar las metricas por la API HTTPS.
#define DOBI_API_URL "https://dobi.guru"
#define DOBI_MQTT_URL ""
#define DOBI_MQTT_USERNAME DOBI_DEVICE_ID
#define DOBI_MQTT_PASSWORD DOBI_PROVISION_KEY

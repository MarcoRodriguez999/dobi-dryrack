#include <Arduino.h>
#include <DHT.h>
#include <atomic>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <mqtt_client.h>
#include <string_view>
#include "DobiHttp.h"

#if __has_include("dryrack_config.h")
#include "dryrack_config.h"
#else
#include "dryrack_config.example.h"
#endif

#ifndef DOBI_API_URL
#define DOBI_API_URL "https://dobi.guru"
#endif
#ifndef DOBI_MQTT_URL
#define DOBI_MQTT_URL ""
#endif
#ifndef DOBI_MQTT_USERNAME
#define DOBI_MQTT_USERNAME DOBI_DEVICE_ID
#endif
#ifndef DOBI_MQTT_PASSWORD
#define DOBI_MQTT_PASSWORD DOBI_PROVISION_KEY
#endif

constexpr int DHT_PIN = 4;
constexpr uint32_t SAMPLE_MS = 5000;
constexpr uint32_t HEARTBEAT_MS = 30000;
constexpr uint32_t RETRY_MS = 5000;
constexpr uint32_t ACTION_POLL_MS = 5000;
constexpr std::string_view MQTT_URL = DOBI_MQTT_URL;
constexpr bool USE_MQTT = !MQTT_URL.empty();
constexpr bool MQTT_TLS = MQTT_URL.starts_with("mqtts://");

enum class Cycle { Idle, Drying, ReviewDue };
enum class LaundryCommand { Wet, Dry, Review };

struct Sample {
  float temperature = 0;
  float humidity = 0;
  bool sensorOk = false;
  Cycle cycle = Cycle::Idle;
  long cycleId = 0;
  uint32_t cycleElapsedSeconds = 0;
  long appliedActionId = 0;
};

struct LaundryAction {
  long id;
  LaundryCommand command;
  long cycleId;
};

DHT dht(DHT_PIN, DHT11);
QueueHandle_t samples = nullptr;
QueueHandle_t laundryActions = nullptr;
std::atomic<bool> mqttConnected{false};

constexpr bool validOrigin(std::string_view url, std::string_view scheme) {
  if (!url.starts_with(scheme)) return false;
  url.remove_prefix(scheme.size());
  if (url.ends_with('/')) url.remove_suffix(1);
  return !url.empty() && url.find_first_of("/@?# \\\t\r\n") == std::string_view::npos;
}

static_assert(validOrigin(DOBI_API_URL, "https://"), "DOBI_API_URL debe ser un origen HTTPS sin ruta");
static_assert(!USE_MQTT || validOrigin(MQTT_URL, "mqtts://") || validOrigin(MQTT_URL, "mqtt://"),
              "DOBI_MQTT_URL debe usar mqtts:// o mqtt:// con el host y puerto del broker");
static_assert(validOrigin("https://dobi.guru/", "https://"));
static_assert(!validOrigin("https://dobi.guru/api", "https://"));
static_assert(!validOrigin("mqtts://user@broker:8883", "mqtts://"));

constexpr Cycle cycleForAction(Cycle cycle, LaundryCommand command) {
  if (command == LaundryCommand::Dry) return Cycle::Idle;
  if (command == LaundryCommand::Review) return cycle == Cycle::Idle ? Cycle::Idle : Cycle::ReviewDue;
  return cycle == Cycle::Idle ? Cycle::Drying : cycle;
}

static_assert(cycleForAction(Cycle::Idle, LaundryCommand::Wet) == Cycle::Drying);
static_assert(cycleForAction(Cycle::Drying, LaundryCommand::Wet) == Cycle::Drying);
static_assert(cycleForAction(Cycle::ReviewDue, LaundryCommand::Wet) == Cycle::ReviewDue);
static_assert(cycleForAction(Cycle::ReviewDue, LaundryCommand::Dry) == Cycle::Idle);
static_assert(cycleForAction(Cycle::Idle, LaundryCommand::Review) == Cycle::Idle);
static_assert(cycleForAction(Cycle::Drying, LaundryCommand::Review) == Cycle::ReviewDue);
static_assert(cycleForAction(Cycle::ReviewDue, LaundryCommand::Review) == Cycle::ReviewDue);

constexpr bool matchesCycle(long activeCycleId, long requestedCycleId) {
  return requestedCycleId > 0 && requestedCycleId == activeCycleId;
}

static_assert(matchesCycle(42, 42));
static_assert(!matchesCycle(42, 41));
static_assert(!matchesCycle(0, 0));

template <typename T>
void addMetric(JsonArray metrics, const char* name, T value, const char* unit) {
  JsonObject metric = metrics.add<JsonObject>();
  metric["name"] = name;
  metric["value"] = value;
  metric["unit"] = unit;
}

JsonDocument telemetry(const Sample& sample) {
  JsonDocument body;
  JsonArray metrics = body["metrics"].to<JsonArray>();
  addMetric(metrics, "sensor_ok", sample.sensorOk, "boolean");
  if (sample.sensorOk) {
    addMetric(metrics, "temperature", sample.temperature, "C");
    addMetric(metrics, "humidity", sample.humidity, "%");
  }
  addMetric(metrics, "cycle_active", sample.cycle != Cycle::Idle, "boolean");
  addMetric(metrics, "cycle_id", sample.cycleId, "id");
  addMetric(metrics, "cycle_elapsed_s", sample.cycleElapsedSeconds, "s");
  addMetric(metrics, "review_due", sample.cycle == Cycle::ReviewDue, "boolean");
  return body;
}

void logMqttEvent(void*, esp_event_base_t, int32_t eventId, void* eventData) {
  switch (eventId) {
    case MQTT_EVENT_BEFORE_CONNECT:
      Serial.printf("DOBI MQTT conectando a %s\n", DOBI_MQTT_URL);
      break;
    case MQTT_EVENT_CONNECTED:
      mqttConnected.store(true);
      Serial.println("DOBI MQTT conectado al broker");
      break;
    case MQTT_EVENT_DISCONNECTED:
      mqttConnected.store(false);
      Serial.println("DOBI MQTT desconectado. Reintentando.");
      break;
    case MQTT_EVENT_ERROR: {
      const auto event = static_cast<esp_mqtt_event_handle_t>(eventData);
      const auto error = event ? event->error_handle : nullptr;
      if (error && error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        Serial.printf("DOBI MQTT conexion rechazada por el broker (CONNACK %d)\n", error->connect_return_code);
      } else if (error && error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        Serial.printf("DOBI MQTT error de transporte (%s, TLS %d, socket %d)\n",
                      esp_err_to_name(error->esp_tls_last_esp_err), error->esp_tls_stack_err,
                      error->esp_transport_sock_errno);
      } else {
        Serial.println("DOBI MQTT error de cliente");
      }
      break;
    }
  }
}

esp_mqtt_client_handle_t startMqtt() {
  esp_mqtt_client_config_t config{};
  config.broker.address.uri = DOBI_MQTT_URL;
  if (MQTT_TLS) config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
  config.credentials.client_id = DOBI_DEVICE_ID;
  config.credentials.username = DOBI_MQTT_USERNAME;
  config.credentials.authentication.password = DOBI_MQTT_PASSWORD;
  config.network.reconnect_timeout_ms = RETRY_MS;
  config.network.timeout_ms = 5000;

  const auto client = esp_mqtt_client_init(&config);
  if (!client) {
    Serial.println("DOBI MQTT no pudo inicializar el cliente");
    return nullptr;
  }
  esp_err_t result = esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, logMqttEvent, nullptr);
  if (result == ESP_OK) result = esp_mqtt_client_start(client);
  if (result == ESP_OK) return client;
  Serial.printf("DOBI MQTT no pudo iniciar (%s)\n", esp_err_to_name(result));
  esp_mqtt_client_destroy(client);
  return nullptr;
}

void pollAction(const String& path) {
  static bool available = false;
  JsonDocument response;
  if (!requestDobi(DOBI_PROVISION_KEY, path, nullptr, &response, DOBI_API_URL)) {
    available = false;
    return;
  }
  if (!available) {
    available = true;
    Serial.println("DOBI acciones HTTPS disponibles");
  }
  const JsonObjectConst action = response["data"][0].as<JsonObjectConst>();
  const long id = action["id"] | 0L;
  if (id <= 0) return;

  const JsonVariantConst state = action["parameters"]["state"];
  const bool wet = state == "wet";
  const bool dry = state == "dry";
  const bool setState = action["action_type"] == "set_laundry_state";
  const bool review = action["action_type"] == "mark_laundry_for_review";
  const JsonVariantConst cycleId = action["parameters"]["cycle_id"];
  const long requestedCycleId = cycleId | 0L;
  const char* requestedState = wet ? "wet" : (dry ? "dry" : "invalido");
  const char* actionType = review ? "mark_laundry_for_review" : (setState ? "set_laundry_state" : "no_admitido");
  Serial.printf("DOBI HTTPS RX accion id=%ld tipo=%s state=%s\n",
                id, actionType, review ? "review_due" : requestedState);

  const char* error = nullptr;
  Sample latest;
  if (!setState && !review) error = "Accion no admitida";
  else if (setState && !wet && !dry) error = "state debe ser wet o dry";
  else if (review && (!cycleId.is<long>() || requestedCycleId <= 0)) error = "cycle_id debe ser un entero positivo";
  else if (!xQueuePeek(samples, &latest, 0)) return;
  else if (review && !matchesCycle(latest.cycleId, requestedCycleId)) error = "cycle_id no coincide con la tanda activa";
  else if (latest.appliedActionId != id) {
    const auto command = review ? LaundryCommand::Review : (wet ? LaundryCommand::Wet : LaundryCommand::Dry);
    const LaundryAction queued{id, command, requestedCycleId};
    xQueueOverwrite(laundryActions, &queued);
    return;
  }

  JsonDocument reply;
  const char* status = error ? "failed" : "completed";
  reply["status"] = status;
  if (error) reply["error_message"] = error;
  else if (review) reply["result"]["cycle_id"] = requestedCycleId;
  else reply["result"]["state"] = requestedState;
  const bool sent = requestDobi(DOBI_PROVISION_KEY, path + "/" + String(id) + "/result", &reply, nullptr, DOBI_API_URL);
  Serial.printf("DOBI HTTPS TX resultado accion id=%ld status=%s %s (%s)\n",
                id, status, sent ? "aceptado" : "fallo", error ? error : requestedState);
}

void dobiTask(void*) {
  const String base = String("/api/devices/") + DOBI_DEVICE_ID;
  const String heartbeatPath = base + "/heartbeat";
  const String actionsPath = base + "/actions";
  const String mqttTopic = USE_MQTT ? String("dobi/") + DOBI_DEVICE_ID + "/telemetry" : String();
  esp_mqtt_client_handle_t mqtt = nullptr;
  if constexpr (USE_MQTT) Serial.printf("DOBI MQTT topico %s\n", mqttTopic.c_str());
  Serial.printf("DOBI acciones por HTTPS en %s\n", DOBI_API_URL);
  Serial.println("Wi-Fi conectando");
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  bool wasConnected = false;
  bool sentOk = false;
  uint32_t lastAttempt = millis() - RETRY_MS;
  uint32_t lastPoll = millis() - ACTION_POLL_MS;
  Sample sent;
  for (;;) {
    const bool connected = WiFi.status() == WL_CONNECTED;
    if (connected != wasConnected) {
      wasConnected = connected;
      sentOk = false;
      Serial.println(connected ? "Wi-Fi conectado" : "Wi-Fi desconectado");
      if (connected) {
        configTime(0, 0, "pool.ntp.org");
        if (time(nullptr) < 1700000000) Serial.println("DOBI esperando hora de red para las conexiones cifradas");
      }
    }

    if (connected) {
      if (USE_MQTT && !mqttConnected.load()) sentOk = false;
      const bool clockReady = time(nullptr) >= 1700000000;
      const bool telemetryReady = clockReady || (USE_MQTT && !MQTT_TLS);
      Sample latest;
      const uint32_t elapsed = millis() - lastAttempt;
      if (telemetryReady && elapsed >= RETRY_MS && xQueuePeek(samples, &latest, 0) &&
          (!sentOk || elapsed >= HEARTBEAT_MS || latest.cycle != sent.cycle ||
           latest.cycleId != sent.cycleId || latest.sensorOk != sent.sensorOk)) {
        if constexpr (USE_MQTT) {
          if (!mqtt) mqtt = startMqtt();
        }
        if (!USE_MQTT || (mqtt && mqttConnected.load())) {
          const JsonDocument body = telemetry(latest);
          String payload;
          if constexpr (USE_MQTT) {
            serializeJson(body, payload);
            sentOk = esp_mqtt_client_publish(mqtt, mqttTopic.c_str(), payload.c_str(), payload.length(), 0, 0) >= 0;
          } else {
            sentOk = requestDobi(DOBI_PROVISION_KEY, heartbeatPath, &body, nullptr, DOBI_API_URL);
            serializeJson(body, payload);
          }
          const char* status = sentOk ? (USE_MQTT ? "publicadas" : "aceptadas") : "fallo";
          Serial.printf("DOBI %s TX metricas %s %s\n", USE_MQTT ? "MQTT" : "HTTPS", status, payload.c_str());
        }
        lastAttempt = millis();
        if (sentOk) sent = latest;
      }
      if (clockReady && millis() - lastPoll >= ACTION_POLL_MS) {
        pollAction(actionsPath);
        lastPoll = millis();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void setup() {
  Serial.begin(115200);
  dht.begin();

  if (!WIFI_SSID[0] || !validDeviceId(DOBI_DEVICE_ID) || !DOBI_PROVISION_KEY[0]) {
    Serial.println("Configura Wi-Fi, ID y clave en dryrack_config.h. Lecturas locales activas.");
    return;
  }
  Serial.println(USE_MQTT ? "Telemetria DOBI por MQTT" : "DOBI MQTT desactivado. Telemetria por HTTPS");
  samples = xQueueCreate(1, sizeof(Sample));
  laundryActions = xQueueCreate(1, sizeof(LaundryAction));
  if (!samples || !laundryActions || xTaskCreate(dobiTask, "Dobi", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("No se pudo iniciar la conexion con Dobi");
  }
}

void loop() {
  static Sample sample;
  static uint32_t lastRead = 0;
  static int64_t cycleStartedUs = 0;
  const uint32_t now = millis();
  const uint32_t elapsed = now - lastRead;

  if (elapsed >= SAMPLE_MS) {
    lastRead = now;
    sample.temperature = dht.readTemperature();
    sample.humidity = dht.readHumidity();
    sample.sensorOk = sample.temperature >= 0 && sample.temperature <= 50 &&
                      sample.humidity > 0 && sample.humidity <= 100;

    const int64_t nowUs = esp_timer_get_time();
    LaundryAction action;
    if (laundryActions && xQueueReceive(laundryActions, &action, 0) == pdPASS &&
        (action.command != LaundryCommand::Review || matchesCycle(sample.cycleId, action.cycleId))) {
      const Cycle next = cycleForAction(sample.cycle, action.command);
      if (sample.cycle == Cycle::Idle && next == Cycle::Drying) {
        sample.cycleId = action.id;
        cycleStartedUs = nowUs;
      }
      if (next == Cycle::Idle) sample.cycleId = 0;
      sample.cycle = next;
      sample.appliedActionId = action.id;
      Serial.printf("DOBI accion aplicada id=%ld ciclo=%ld\n", action.id, sample.cycleId);
    }

    sample.cycleElapsedSeconds = sample.cycleId > 0 ? static_cast<uint32_t>((nowUs - cycleStartedUs) / 1000000) : 0;

    if (samples) xQueueOverwrite(samples, &sample);
    const char* mqttStatus = "";
    if constexpr (USE_MQTT) mqttStatus = mqttConnected.load() ? "MQTT conectado | " : "MQTT desconectado | ";
    char reading[48] = "DHT11 sin lectura valida";
    if (sample.sensorOk) snprintf(reading, sizeof(reading), "%.1f C | %.1f %% HR", sample.temperature, sample.humidity);
    const char* cycleStatus = "Sin tanda activa";
    if (sample.cycle == Cycle::ReviewDue) cycleStatus = "Hora de revisar la ropa";
    else if (sample.cycle == Cycle::Drying) cycleStatus = "Tanda en curso";
    Serial.printf("%s%s | %s (%lu s)\n", mqttStatus, reading,
                  cycleStatus, static_cast<unsigned long>(sample.cycleElapsedSeconds));
  }
  delay(50);
}

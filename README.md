# Dobi Dryrack

I wanted a reminder to check the laundry so I could free up the rack sooner. The build uses a DOIT ESP32 DEVKIT V1, a DHT11 for air temperature and humidity, and a digital photoresistor module that reports whether the light is above its threshold.

The ESP32 estimates drying time locally and sends the readings and the estimate to DOBI, the IoT backend for this build. A monitoring agent in DOBI can raise a “check the laundry” alert when the estimate reaches zero. I check the clothes by hand before marking the load as dry.

## Wiring

Use 3.3 V-compatible sensor modules and share ground with the ESP32.

```text
ESP32 3V3    ── DHT11 VCC and LDR VCC
ESP32 GND    ── DHT11 GND and LDR GND
ESP32 GPIO4  ── DHT11 DATA
ESP32 GPIO34 ── LDR DO
```

For a bare DHT11, add a 10 kΩ pull-up from `DATA` to `3V3`. Keep the DHT11 shaded and ventilated, and put the LDR where it gets roughly the same light as the clothes. Cover and uncover the LDR while watching `DO HIGH` or `DO LOW` in the serial monitor, then set `LDR_BRIGHT_LEVEL` to match your module.

## How the estimate works

The ESP32 samples every five seconds. The code uses vapor pressure deficit as a proxy for how quickly water can evaporate and applies a light factor of `1.4` or `0.6`.

```cpp
float dryingRate(const Sample& sample) {
  const float saturationKpa = 0.6108f * expf(17.27f * sample.temperature / (sample.temperature + 237.3f));
  const float deficitKpa = saturationKpa * (1.0f - sample.humidity / 100.0f);
  return (deficitKpa / 1.584f) * (sample.lightDetected ? 1.4f : 0.6f);
}
```

The starting reference is 180 minutes at 25 °C and 50% relative humidity, before the light adjustment. `REFERENCE_DRYING_MINUTES` is the value to tune against a real load. A bad DHT11 reading pauses the countdown.

## Firmware and DOBI setup

1. Open `dobidryrack.ino` in Arduino IDE and select **DOIT ESP32 DEVKIT V1**. Use Arduino ESP32 core 3.x, ArduinoJson 7, Adafruit's DHT sensor library, and Adafruit Unified Sensor.
2. Register an **IoT Sensor** in DOBI. Copy `dryrack_config.example.h` to `dryrack_config.h` next to the sketch and add your 2.4 GHz Wi-Fi settings, device ID, and provisioning key. [DOBI ESP32 setup guide](https://dobi.guru/guides/esp32-getting-started)
3. Upload the sketch and open the serial monitor at **115200 baud**. Leave `DOBI_MQTT_URL` empty for HTTPS telemetry, or set it to a broker connected to DOBI to publish to `dobi/<device-id>/telemetry`. In both modes, the ESP32 polls for commands and posts their results over HTTPS.
4. Add the custom action `set_laundry_state` with a required string parameter named `state` that accepts `wet` or `dry`. Send `wet` when you hang a load and `dry` after checking it. Link the device to a custom DOBI monitoring agent and set a warning rule for `review_due >= 1`.

## Bench test

The ESP32 connected to Wi-Fi and MQTT, printed `TX metricas publicadas`, and successfully polled for actions over HTTPS. The full `wet` to `dry` action test and calibration with a real load are still pending.

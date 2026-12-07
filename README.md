# Dobi Dryrack

I wanted a reminder to check the laundry so I could free up the rack sooner. The build uses a DOIT ESP32 DEVKIT V1 and a DHT11 to measure the air temperature and humidity near the rack.

The ESP32 reports temperature, humidity, and how long the load has been hanging. The DOBI agent uses those readings to calculate when to check the laundry. If the estimate is up, the agent can request a reminder in the dashboard. I check the clothes by hand before marking the load as dry.

## Wiring

Use a DHT11 compatible with 3.3 V and share ground with the ESP32.

```text
ESP32 3V3    ── DHT11 VCC
ESP32 GND    ── DHT11 GND
ESP32 GPIO4  ── DHT11 DATA
```

For a bare DHT11, add a 10 kΩ pull-up from `DATA` to `3V3`. Keep the sensor shaded and ventilated near the clothes, where it will stay dry.

## How the estimate works

The ESP32 samples every five seconds and keeps measuring elapsed time if Wi-Fi drops. Restarting the board clears the active load. The agent uses the vapor pressure deficit at the current temperature and humidity to scale the drying time, then subtracts the elapsed time.

The starting reference is 180 minutes at 25 °C and 50% relative humidity. Tune `reference_minutes` in the agent prompt against a real load.

## Firmware and DOBI setup

1. Open `dobidryrack.ino` in Arduino IDE and select **DOIT ESP32 DEVKIT V1**. Use Arduino ESP32 core 3.x, ArduinoJson 7, Adafruit's DHT sensor library, and Adafruit Unified Sensor.
2. Register an **IoT Sensor** in DOBI. Copy `dryrack_config.example.h` to `dryrack_config.h` next to the sketch and add your 2.4 GHz Wi-Fi settings, device ID, and provisioning key. [DOBI ESP32 setup guide](https://dobi.guru/guides/esp32-getting-started)
3. Upload the sketch and open the serial monitor at **115200 baud**. Leave `DOBI_MQTT_URL` empty for HTTPS telemetry, or set it to a broker connected to DOBI to publish to `dobi/<device-id>/telemetry`. In both modes, the ESP32 polls for commands and posts their results over HTTPS.
4. Add the custom action `set_laundry_state` with a required string parameter named `state` that accepts `wet` or `dry`. Send `wet` when you hang a load and `dry` once you confirm it’s dry. Link the device to a custom DOBI monitoring agent and paste the instructions below into **Behavior**.

## Agent instructions

With the DAM’s LLM available, use this prompt in **Behavior**.

```text
Use these rules when asked for the estimate and when evaluating the linked rack. If the device is offline or the sample is more than 90 seconds old, ask for fresh telemetry. If cycle_active=0, say there is no active load. If review_due=1, ask the user to check the clothes by hand.
To calculate, require cycle_active=1, review_due=0, sensor_ok=1, a positive cycle_id, and valid temperature (0 to 50 °C), humidity (above 0 through 100%), and cycle_elapsed_s (0 or more). If required data is missing or invalid, say the estimate is unavailable.
Use reference_minutes=180. Define VPD(T,RH)=0.6108*exp(17.27*T/(T+237.3))*(1-RH/100), with T in °C and RH as a percentage. Compute rate=VPD(temperature,humidity)/VPD(25,50). If rate<0.05, say drying would be too slow to estimate.
Compute minutes_left=ceil(max(0, reference_minutes/rate - cycle_elapsed_s/60)) without rounding until the final step. If minutes_left>0, give the approximate minutes, the readings used, and the assumption that current conditions apply to the entire load.
If minutes_left=0, ask the user to check the clothes by hand. If policy permits, send mark_laundry_for_review with cycle_id from the latest sample. Use set_laundry_state with {"state":"wet"} when the user says they hung a wet load and {"state":"dry"} when they confirm the clothes are dry.
```

At 25 °C and 50% humidity with 60 minutes elapsed, the expected answer is **about 120 minutes until you should check the clothes**. The estimate can shift when conditions change because it uses the latest reading for the whole load.

## Review alert

Register `mark_laundry_for_review` as a custom action with this parameter schema. The ESP32 accepts it for the current load ID.

```json
{
  "cycle_id": {
    "type": "number",
    "required": true,
    "label": "Load ID"
  }
}
```

Set a warning rule for `review_due >= 1` in **Behavior**. For automatic reminders, turn on **Autonomous actions**, permit `mark_laundry_for_review` for this device, check that the agent has an available model and budget, and start the DAM. When the board applies the review command, it reports `review_due = 1`. Sending `dry` clears the flag.

## Bench test

In an earlier bench test, the ESP32 connected to Wi-Fi and MQTT, printed `TX metricas publicadas`, and polled for actions over HTTPS. For a quick test, temporarily set `reference_minutes=3`, send `wet`, and compare the agent’s estimate with the formula using the latest readings in **Metrics**. When the estimate reaches zero, look for the review command and its acknowledgment before sending `dry`. Restore your usual reference afterward. The live agent test and calibration with a real load are still pending.

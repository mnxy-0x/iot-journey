# Week 7 — DHT22 → ESP-IDF → MQTT


## Result (3 lines, no story)

- Device: ESP32 DevKit V1 + DHT22, ESP-IDF 6.1
- Behaviour: publishes `{"id","ts","t","h"}` every 10 s to `10.208.230.56` over MQTT, QoS 1
- Status: **Success** — verified on `14-12-2026`

## Proof (each row points to a file)

| Claim | Evidence | Where to look |
|---|---|---|
| a few readings ~10 s apart leave the board | `evidence/serial-log.txt` | lines `1-7`: payload + `published msg_id=740: {"id":"esp32-adel","ts":442468,"t":28.2,"h":63.0}` |
| The same payloads arrive at the subscriber | `evidence/sub-capture.txt` | `mosquitto_sub -v -t "home/#"` output |
| `offline` after power is pulled | `evidence/broker-capture.txt` | offline نشرها الـ will بعد نزع الطاقة |


## Wiring

| From | To | Component |
|---|---|---|
| 3V3 | DHT22 VCC | — |
| GPIO`4` | DHT22 DATA | — |
| GND | DHT22 GND | — |
| 3V3 ↔ DATA | | `internal` pull-up |
| VCC ↔ GND at sensor | | `100 nf` ceramic |
| 3V3 ↔ GND at board | | `100 uf` electrolytic |

## Datasheet numbers used

start ≥ 800 µs · response 80 µs low + 80 µs high · bit = 50 µs low + 26–28 µs (0) / 70 µs (1) · 40 bits ·
values ×10 · bit 15 of the temperature word = sign · parity = low byte of the sum of bytes 0–3 · period ≥ 2 s

## Payload
{"id":"esp32-adel","ts":442468,"t":28.2,"h":63.0}
ts = milliseconds since boot (NOT a calendar time; no SNTP yet)

## Topics
home/lab/sensor01/temp   — QoS 1, not retained (an event)
home/lab/sensor01/status — QoS 1, retained (a state); will = "offline"

## Diagnosis record (D3 proof)

At least one real failure you met:

- Symptom: `the board send the payload, but the broker is not recieving`
- Class: `broker laptop firewall settings`
- Fix: `change the network to <private> from network settings` → result: `directly worked`

## Reproduce

```
idf.py add-dependency "espressif/mqtt^1.0.0"
idf.py menuconfig        # Week 7 Sensor Node: WiFi, broker URI, device id, DHT GPIO
idf.py build
idf.py -p <COMx> flash monitor
mosquitto_sub -h <broker-ip> -v -t "home/#"
```
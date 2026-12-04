# Week 6: ESP32 WiFi station

Joins my 2.4 GHz network, prints its IP, and reconnects by itself after the
router loses power, with no reboot.

## Build / flash / monitor

Run in PowerShell from `week6/wifi_station`. Board is on **COM7**.

```powershell
# 1. Activate ESP-IDF (every new terminal)
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
& 'C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1'

# 2. One-time setup (set-target BEFORE menuconfig: it regenerates sdkconfig)
idf.py set-target esp32
idf.py menuconfig        # WiFi Station Configuration -> SSID + password

# 3. Build, flash, monitor
idf.py build
idf.py -p COM7 flash monitor     # exit the monitor with Ctrl+]
```

`sdkconfig` holds my password in plain text, so it is git-ignored. The repo
has `sdkconfig.defaults` with placeholder values only.

## Event table

| Stage | Event | What my code does |
|---|---|---|
| Driver is up | `WIFI_EVENT_STA_START` | Calls `esp_wifi_connect()` |
| Linked to the router | `WIFI_EVENT_STA_CONNECTED` | Logs it. There is no IP yet, so this does not mean online |
| DHCP finished | `IP_EVENT_STA_GOT_IP` | Prints the IP and resets the retry delay to 1 s |
| Link lost or attempt failed | `WIFI_EVENT_STA_DISCONNECTED` | Logs the `reason`, waits, then calls `esp_wifi_connect()` again |

## Reconnection policy

- **Retries forever.** There is no give-up branch, so no outage ends with the board stuck offline.
- **Exponential backoff:** 1 s, 2 s, 4 s, 8 s, then capped at 16 s. This recovers quickly from short drops and stays quiet during long outages.
- **Reset on success:** `GOT_IP` sets the delay back to 1 s.
- **No `ESP_ERROR_CHECK` on the connect call.** It would reboot the board on every failure. I check the return value, log it with `esp_err_to_name`, and carry on.
- **Why it never gives up:** the WiFi driver keeps running through a disconnect, and `esp_wifi_connect()` is just a new request to try again. Nothing requires a reboot.

## Reason codes the log actually shows

| reason | Constant | What produced it |
|---|---|---|
| [1] | `WIFI_REASON_UNSPECIFIED` | the first event when I pulled the router's power — the link died, no more specific cause |
| [2] | `WIFI_REASON_AUTH_EXPIRE` | appears immediately before the successful reconnect (line 2 of the log) |
| [201] | `WIFI_REASON_NO_AP_FOUND` | the rest of the 3.4-minute outage, and when I pointed the board at my router's 5 GHz SSID (the ESP32 radio is 2.4 GHz only) |

A wrong-password run is **not** in this saved log, so no constant is claimed for it — the correct one to expect is 202 `AUTH_FAIL` or 204 `HANDSHAKE_TIMEOUT`, but check it against your own run rather than trusting this line.


## Evidence

- `evidence/serial-log.txt`: unedited monitor output of the accepted run
- `evidence/board-monitor.jpg`: board, USB cable and log in one frame
- Result: router off for 3.4 minutes (682721 → 889061 ms), board returned with the same IP re-leased (10.208.230.94), same boot, no `rst:` line

## Known limitation (found in review)

The retry delay runs as `vTaskDelay()` **inside the event handler**. That handler executes on the default system event task, so during a 16 s backoff every other event waits behind it. It works for a single-purpose device, but the correct pattern is to return immediately and schedule `esp_wifi_connect()` from an `esp_timer` or a dedicated task fed by a notification. Left as a deliberate deferred item, not a silent one.
# Vega IoT Secure Node (ESP32 mTLS + Signed OTA + Observability)

[![CI](https://github.com/Majda-gue/vega-iot-secure-node/actions/workflows/ci.yml/badge.svg)](https://github.com/Majda-gue/vega-iot-secure-node/actions/workflows/ci.yml)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.4.5-blue)
![Security](https://img.shields.io/badge/mTLS-Signed%20OTA-success)
![License](https://img.shields.io/badge/License-MIT-lightgrey)

Industrial-grade secure IoT node PoC by **Vega Engineering** demonstrating end-to-end embedded security: mutual TLS telemetry, scoped MQTT ACLs, remote actuation, ECDSA-signed HTTPS OTA updates with automatic rollback, and Deep Sleep power management.

## Architecture

`ESP32 (ESP-WROOM-32, ESP-IDF v5.4.5)` -> **mTLS TLSv1.2 `:8883`** -> `Mosquitto 2 (ACL)` -> **TLSv1.3 `:8883`** -> `Telegraf 1.32` -> `InfluxDB 2.7` -> `Grafana 11`  
`ESP32` <- **HTTPS `:8443` (private CA, signed ECDSA `.bin`)** <- `Nginx OTA Server`

## Verified PoC Results

- **Node mTLS:** `TLSv1.2` (`ECDHE-RSA-AES256-GCM-SHA384`), identity `vega-node-01`
- **Telegraf mTLS:** `TLSv1.3` (`TLS_AES_256_GCM_SHA384`), identity `vega-telegraf`
- **Live telemetry:** DHT11 `23-24 C`, `44-46 % RH` | HC-SR04 `11.0-174 cm` | Deep Sleep `30 s` (~39 s cycle)
- **Remote command:** retained MQTT mTLS JSON (`servo_angle`, `led`, `buzzer_ms`)
- **Signed OTA:** **`1.0.0 (boot=83) -> 1.1.0 (boot=1)` in 21 s**, zero USB cable (`HTTP 200`, `983,028 bytes`, **38% free**)

## Cyber Resilience Act (EU 2024/2847) Alignment

| Requirement | PoC Implementation | Production Hardening |
|---|---|---|
| Unique device identity | Per-device X.509 certificate | Hardware secure element / DS peripheral |
| Encrypted transport | Mandatory mTLS, no anonymous | Short-lived certs & automated rotation |
| Least privilege | Topic-scoped Mosquitto ACL | Dedicated `vega-admin` cert for `cmd`/`ota` |
| Authenticated updates | Signed ECDSA OTA (`espsecure.py` v1) | Hardware Secure Boot V2 eFuses + Flash Encryption |
| Safe rollback | `ota_0`/`ota_1` + `BOOTLOADER_APP_ROLLBACK_ENABLE` | Signed anti-rollback counter |
| Secret hygiene | `.gitignore` excludes keys, certs, `.env`, `.bin` | Vault & ephemeral CI keys |

## Hardware Pinout (ESP32 38-pin DevKit)

| Component | ESP32 Pin | Notes |
|---|---|---|
| DHT11 (3-pin PCB) | `3V3` / `G4` / `GND` | 1.5 s stabilization + open-drain/pull-up + retry |
| HC-SR04 | `V5` / `G5` (`Trig`) / `GND` | 5 V required |
| HC-SR04 `Echo` | `G18` via divider | **Never wire 5 V directly!** `1 kOhm + 2 kOhm` -> `3.33 V` (or `1 MOhm + 2x1 MOhm` with `GPIO_PULLDOWN_DISABLE`) |
| Servo (SG90) | `V5` / `G13` / `GND` | Use external 5 V supply for extended demos |
| LED / Buzzer | `G25` (`220 Ohm`) / `G26` | Local alarm `< 15 cm` & remote MQTT cmd |

## Quick Start

1. **PKI (Git Bash):** `bash scripts/gen_certs.sh`
2. **Backend:** `cp docker/.env.example docker/.env` (set strong credentials) then `cd docker && docker compose up -d`  
   *Windows 11 Mobile Hotspot tip:* forward `192.168.137.1:{8883,8443} -> 127.0.0.1:{8883,8443}` via `netsh interface portproxy`; run `Restart-Service iphlpsvc` (Admin) if the hotspot restarts.
3. **Firmware:** copy `firmware/main/config_secrets.h.example` to `config_secrets.h`, generate signing key (`espsecure.py generate_signing_key --version 1 firmware/secure_boot_signing_key.pem`), then `idf.py set-target esp32 && idf.py build && idf.py -p COM3 -b 115200 flash monitor`.
4. **Remote cmd:** publish retained JSON `{"servo_angle":90,"buzzer_ms":300}` to `vega/vega-node-01/cmd` (clear with `-r -n`).
5. **Signed OTA:** bump `FW_VERSION` to `"1.1.0"`, run `idf.py build`, copy `.bin` to `docker/ota_server/vega_iot_v1.1.0.bin`, publish `{"version":"1.1.0","url":"https://192.168.137.1:8443/vega_iot_v1.1.0.bin"}` to `vega/vega-node-01/ota` (clear with `-r -n`).

## Author

**Majda Guennaoui** ? Embedded Systems Engineer & Founder of **Vega Engineering**  
GitHub: [@Majda-gue](https://github.com/Majda-gue)

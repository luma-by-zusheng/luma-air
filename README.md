<div align="center">

# Luma Air

**Three physical keys. Your lights and smart-home scenes, right at hand.**

[Official Website](https://luma.zusheng.cc/air/) · [Web Serial Flasher](https://luma.zusheng.cc/air/flash/) · [Releases](https://github.com/luma-by-zusheng/luma-air/releases) · [Changelog](./CHANGELOG.md) · [Creator — zusheng.cc](https://zusheng.cc)

**English** | [简体中文](./README.zh-CN.md)

<br>

![Luma Air Finishes](./assets/hero-finishes.webp)

</div>

---

## Overview

**Luma Air** is a fully open-source, three-key ESP32-C3 wireless smart-home scene controller and switchable BLE gateway — designed and curated by **[Zusheng](https://zusheng.cc)**.

Everything needed to fabricate, 3D print, flash, and customize your own unit lives in this Monorepo: **2-layer PCB source & manufacturing package**, **integrated single-U 3D printable enclosure**, and **unified ESP-IDF 5.5 firmware**.

## Key Features

- **Integrated Three-Key Industrial Design** (`111.6 × 37.6 × 14.55 mm`): Single-piece flexure front shell with flush inlaid icons, frosted dual-color diffuser window, and a recessed removable back fastened by 4× `M2.5×15` screws.
- **2-Layer Single-Side SMT Hardware**: `ESP32-C3-WROOM-02-N4` (4 MB Flash / 400 KB SRAM), native USB-C (charging + USB Serial/JTAG flashing), `TP4056` with load-sharing power path, `900 mAh` LiPo (`402764`), and independent dual-color status LEDs (Red + Yellow-Green).
- **Multi-Ecosystem Control — One Unified Firmware**:
  - **Mijia Cloud Direct**: Built-in browser QR sign-in to trigger Mijia manual scenes, lights, and switches directly.
  - **Home Assistant**: Local Wi-Fi REST API and MQTT / MQTTS (TLS 8883) with Home Assistant Discovery (key events, battery percentage, voltage, charger state).
  - **Offline Local LAN**: Direct `miIO / MIoT` local control with millisecond response even without internet access.
  - **Ultra-Low-Power BLE Mode**: BTHome / Luma BLE broadcasting plus optional BLE telemetry while in Wi-Fi mode.
- **One Board, Two Roles (Remote ⇄ BLE Gateway)**: Plug any Luma Air into USB-C and flip it into a dedicated **Luma BLE Gateway** right from the browser — relaying surrounding battery-powered Air remotes and MiBeacon temperature/humidity sensors to Home Assistant, and switching back to Remote mode anytime with your original credentials preserved in NVS.
- **No App Required**: Built-in local Web manager, A/B partition Wi-Fi OTA with automatic rollback, and zero-install [Chrome Web Serial flashing](https://luma.zusheng.cc/air/flash/).

![Luma Air Exploded Architecture](./assets/exploded.webp)

---

## Repository Structure

```text
luma-air/
├── firmware/       # Self-contained ESP-IDF 5.5 unified firmware (Remote + Switchable BLE Gateway)
├── hardware/       # EasyEDA Pro PCB source, 3-sheet schematics, Gerber, JLCPCB BOM/CPL, PCBA STEP
├── enclosure/      # Ready-to-print Bambu/Orca 3MF + standalone STL meshes & assembly guide
├── docs/           # Flashing, setup & dual-role switching, physical combos & LED semantics
├── assets/         # Product photography renders
├── CHANGELOG.md    # Release history (English & CHANGELOG.zh-CN.md)
└── LICENSE         # Personal DIY non-commercial dual license
```

---

## Quick Start (DIY Build)

1. **Fabricate the PCB**: Open [`hardware/`](./hardware/README.md) and upload `manufacturing/` (Gerber + `BOM_JLC` + `CPL_JLC`) for single-side economic SMT, or edit `source/Luma_Air_Rev1.eprj2` in EasyEDA Pro.
2. **Print the Enclosure**: Open [`enclosure/`](./enclosure/README.md) and choose between two pre-plated 3MF profiles — `Luma_Air_Enclosure.3mf` (Standard PLA Metal/Matte with flush inlaid icons) or `Luma_Air_Enclosure_PETG_Translucent.3mf` (Translucent PETG edition) — or slice individual `stl/` meshes. Prepare 4× `M2.5×15` screws and a `402764` (`900 mAh`) LiPo battery with a `JST SH1.0-2P` plug.
   > **Safety Warning**: The battery header has no reverse-polarity protection. Always verify **`Pin 1 = BAT+ (Red)`** and **`Pin 2 = GND (Black)`** with a multimeter before plugging in the battery.
3. **Flash Firmware**: Connect via USB-C and use the [Chrome Web Serial Flasher](https://luma.zusheng.cc/air/flash/), download prebuilt binaries from [Releases](https://github.com/luma-by-zusheng/luma-air/releases), or build [`firmware/`](./firmware/README.md) from source with ESP-IDF 5.5 (see [`docs/flashing.md`](./docs/flashing.md)).
4. **Configure & Enjoy**: Follow [`docs/setup-and-modes.md`](./docs/setup-and-modes.md) and [`docs/buttons-and-leds.md`](./docs/buttons-and-leds.md) to join Wi-Fi, link your smart home, or switch into BLE Gateway mode.

---

## Pure Agent-Crafted Engineering

This project is an end-to-end **100% AI Agent-crafted** open-source hardware & software work curated by **[Zusheng](https://zusheng.cc)**:

| Discipline | Agent |
|---|---|
| **PCB & Industrial Enclosure Design** | **GPT-6-Astra** |
| **Unified Firmware & Official Website** | **Gemini 4 Neon** |

Explore more projects, engineering notes, and interactive experiments at **[zusheng.cc](https://zusheng.cc)** and **[luma.zusheng.cc/air](https://luma.zusheng.cc/air/)**.

---

## License (Personal DIY Free · Commercial Resale Prohibited)

Luma Air is open for personal DIY builds, learning, and non-commercial community sharing. Commercial manufacturing, kit sales, or reselling pre-flashed units without prior written permission is prohibited:

- **Firmware & Software (`firmware/`)**: **PolyForm Noncommercial License 1.0.0** ([`LICENSE-FIRMWARE`](./LICENSE-FIRMWARE))
- **Hardware, PCB, 3D Enclosure & Docs (`hardware/`, `enclosure/`, `docs/`)**: **CC BY-NC-SA 4.0** ([`LICENSE-HARDWARE`](./LICENSE-HARDWARE))

See [`LICENSE`](./LICENSE) for full details.

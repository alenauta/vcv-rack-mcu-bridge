# VCV Rack MCU Bridge

A 16 HP **VCV Rack 2** plugin (`MCU Bridge` by `.:nauta:.`) that bidirectionally bridges VCV Rack module parameters (names, independent formatted values + units, and normalized positions) to **Mackie Control Universal (MCU)** surfaces and custom DIY hardware controllers such as [Nauta MCU](https://github.com/alenauta/nauta-mcu).

## Features

- **Bidirectional MCU transport** (`src/McuProtocol.*`) behind a protocol-agnostic `SurfaceProtocol` interface (`src/SurfaceProtocol.hpp`) so OSC or custom transports can be added cleanly later.
- **Nauta MCU extensions (backwards-compatible with standard MCU):**
  - Independent full parameter names, values, and units (`SysEx 0x73`) so long names or values never clip units on hardware OLEDs.
  - Optional Display-1 device-name banner toast on module switch (`SysEx 0x74`).
  - Per-strip type/color hints (`SysEx 0x72`) and full press + release forwarding for momentary buttons (with 40 ms minimum pulse protection) and smooth integer stepping for wide snapped knobs.
- **16 HP high-contrast Light & Dark panel:**
  - Switchable **Follow Rack / Dark / Light** panel themes (`McuBridge.svg` and `McuBridgeLight.svg`).
  - Clickable **`● MIDI`** status pill in the header.
  - **Device bar:** `<`, associated-device dropdown (with **Add Multiple Devices**, **Add Module from Patch -> All Modules**, **Reorder Devices**, **Sort by Rack Position**, and **Focus Active Module in Rack**), `>`, `+` single-pick / **`Shift` + `+`** multi-add picker, and `×` remove.
  - **Page bar:** `<`, `Page X / Y (Np)`, `>`.
  - **Live parameter list:** Vertical bottom-up value meter bar on the left of every row (highlighted bright cyan for the 8 parameters on the active hardware page), `●`/`○` visibility toggle, `1.1` page.strip badge, `▲`/`▼` reorder buttons, and one-click red `×` removal on spacer rows.
  - **Left-click any parameter or spacer row** to live-edit its custom name, override button behavior (`Auto` / `Momentary` / `Toggle`), or insert/label/remove spacers.
- **Target module feedback options:**
  - Toggle VCV Rack's blue parameter indicator squares on/off on target modules.
  - Toggle the non-interactive cyan corner-bracket highlight (with brief switch pulse) around the controlled module.
  - Smooth viewport focus on switch (`Off`, `If off-screen`, `Always center`).
- **Native VCV Rack presets + automatic per-module persistence:**
  - Uses VCV Rack's built-in **Preset** submenu (`Save template`, `Save as...`, `Open...`, `Copy`, `Paste`, `Initialize`) with cross-patch profile matching by `pluginSlug`/`modelSlug`.
  - Automatically saves and reloads per-module layouts under `<Rack user dir>/McuBridge/profiles/<pluginSlug>/<modelSlug>.json`.
- **Browser WebMIDI simulator:** Includes `tools/mcu_simulator.html` to test without physical hardware.

## Building & Testing

```bash
# Run host unit tests (no Rack GUI required)
make RACK_DIR=../Rack-SDK test

# Build plugin binary (plugin.so on Linux, plugin.dylib on macOS)
make RACK_DIR=../Rack-SDK

# Package .vcvplugin archive
make RACK_DIR=../Rack-SDK dist

# Install into local VCV Rack 2 user plugins folder
make RACK_DIR=../Rack-SDK install
```

See [MANUAL.md](MANUAL.md) for full user documentation and [PROTOCOL.md](PROTOCOL.md) for the complete MCU MIDI and SysEx specification.

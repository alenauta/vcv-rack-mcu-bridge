# Nauta MCU Bridge Manual

**MCU Bridge** is a 16 HP utility and external-controller module for **VCV Rack 2** that provides bidirectional **Mackie Control Universal (MCU)** integration between any modules in your patch and hardware (or software) MCU control surfaces.

It exposes every controllable parameter of your associated modules with live parameter names, formatted display values and units, motorized 14-bit fader feedback, V-Pot encoder control, and automatic per-module layout persistence.

---

## Quick Start

1. Add **.:nauta:. -> MCU Bridge** to your rack.
2. Click the **`● MIDI`** pill in the top-right header (or right-click the panel -> **MIDI Connection**) and select your hardware controller for both **MIDI Input** and **MIDI Output** (MCU uses all channels automatically).
3. Associate modules with MCU Bridge in any of three ways:
   - **Auto-detect adjacent modules** (enabled by default): Place modules directly beside MCU Bridge and they are discovered automatically.
   - **Single-pick (`+`)**: Click **`+`** on the device bar, then click any module in your patch to add and select it.
   - **Multi-Add (`Shift` + `+`)**: Hold **Shift** and click **`+`** (or choose **Add Multiple Devices** from the right-click menu or device dropdown), then click as many modules in your patch as you like. Press **`Esc`**, **`Enter`**, right-click, or click **MCU Bridge** when finished.
   - **Bulk add from menu**: Click the device name button -> **Add Module from Patch -> All Modules**.

---

## Panel Controls

### Header Bar
- **`● MIDI` status pill**: Shows MIDI connection status (gray = disconnected, amber = one port connected, green = both IN and OUT connected). Click to select MIDI Input/Output ports or trigger **Force Full Hardware Sync**.

### Device Bar
- **`<` / `>`**: Switch to the previous or next associated module.
- **Device name button** (e.g. `VCF (1/3)`): Opens the device menu:
  - Jump directly to any associated module (`[Adj]` marks auto-detected adjacent modules).
  - **Move Active Device Up / Down**, **Reorder Devices**, or **Sort by Rack Position**.
  - **Add Multiple Devices... (`Shift++`)** or **Add Module from Patch** (single module or **All Modules**).
  - **Focus Active Module in Rack** and **Remove All Devices**.
- **`+` button**:
  - Click once (`?`) to pick a single module in the rack.
  - **`Shift` + click** (`++`) to enter **Multi-Add Mode**. While active, already-associated modules are outlined in green with `#1`, `#2`, ... badges and hovered modules highlight in amber. Mouse-wheel scroll/zoom and middle-click rack panning continue to work while picking.
- **`×` button**: Removes the currently active module from MCU Bridge (does not delete the module from Rack).

### Page Bar
- **`<` / `>`**: Page through visible parameters in banks of 8 strips.
- **Status readout**: Displays `Page X / Y (Np)` for the active module, or active pick-mode instructions (`CLICK MODULE TO ADD` / `MULTI-ADD (N)  Esc/RMB`).

### Scrollable Parameter List
Every parameter exposed by the active module appears here by default:
- **Left edge vertical meter**: Shows the live normalized value of each parameter (highlighted bright cyan for the 8 parameters on the currently active hardware page).
- **`●` / `○` toggle**: Show or hide a parameter from the hardware surface. Hidden parameters display `--` as their strip badge and are skipped during paging.
- **`P.S` badge** (e.g. `1.1`..`1.8`, `2.1`): Shows the exact hardware page and strip (1 to 8) assigned to each visible parameter.
- **`▲` / `▼` buttons**: Reorder parameters (and spacers) up or down.
- **Click any parameter row**: Opens the inline row editor:
  - **Edit Parameter Name**: Type a custom label (live-updates as you type; `Enter` confirms, `Esc` reverts, or click **Reset Name to Default**).
  - **Button Behavior**: Choose **Auto (detect from module)**, **Momentary (hold / pulse)**, or **Toggle (latch / cycle)**. Auto mode inspects Rack's switch widget so momentary buttons (Trigger, Reset, Tap Tempo) hold while pressed and emit at least a 40 ms pulse on fast taps.
  - **Insert Spacer Above**: Adds a blank alignment slot so parameter groups line up cleanly on 8-strip hardware banks.
- **Spacer rows**: Click the red **`×`** button on the left to remove a spacer, or click the row body to give the spacer an optional section label.

---

## Right-Click Context Menu

- **MIDI Connection**: Select MIDI Input, MIDI Output, or **Force Full Hardware Sync**.
- **Active Module Layout**:
  - **Show All Parameters** / **Hide All Parameters**
  - **Append Spacer** / **Remove All Spacers**
  - **Reset Layout to Default**
  - **Auto-save module layouts** (on by default): Automatically saves your custom parameter order, visibility, spacers, labels, and button modes per module model.
- **Display & Behavior**:
  - **Panel Theme**: `Follow Rack`, `Dark`, or `Light`.
  - **Show parameter indicators on target**: Toggles VCV Rack's blue mapping indicators on the controlled module's knobs.
  - **Highlight controlled module**: Draws subtle cyan corner brackets (with a brief switch pulse) around the currently controlled module in the rack.
  - **Focus module on switch**: `Off`, `If off-screen`, or `Always center` smooth rack panning when switching devices.
  - **Auto-detect adjacent modules**: Toggle automatic discovery of modules placed adjacent to MCU Bridge.
  - **Add Multiple Devices (`Shift++`)**: Toggle multi-add rack picking mode.
- **MCU Protocol**:
  - **MCU Model ID**: `MCU Pro (0x14)`, `Logic Control (0x10)`, `MCU XT (0x15)`, or `Logic Control XT (0x11)`.
  - **Send Strip Colors (SysEx 0x72)**: Toggle Behringer X-Touch / DIY color SysEx hints (cyan = continuous, green = latching switch, magenta/red = momentary button).
  - **V-Pot LED Ring Mode**: `Single Dot`, `Boost / Cut`, `Wrap (Fill)`, or `Spread`.

---

## Saving & Automatic Profile Loading

- **Global per-module profiles**: When **Auto-save module layouts** is enabled, every layout edit is saved automatically to:
  `<Rack user dir>/McuBridge/profiles/<pluginSlug>/<modelSlug>.json`
  Whenever you associate that module model again in any future patch, your custom layout loads automatically. Newly added module parameters are appended automatically without disturbing your saved layout.
- **VCV Rack Presets & Patch Saving**: Patch state (associated devices, active page, MIDI ports, and patch-local overrides) is stored with your `.vcv` patch. Loading a saved **VCV Preset** into another patch preserves your live module associations and applies matching saved layouts by module model.

---

## Hardware Controls (MCU Mapping Summary)

| Hardware Control | MIDI Message | Action |
| --- | --- | --- |
| Motorized Faders 1 to 8 | Pitch Bend Ch 1 to 8 (`E0`..`E7`) | 14-bit bidirectional parameter value |
| Fader Touch 1 to 8 | Note `0x68`..`0x6F` | Suppresses outbound motor feedback while touched |
| V-Pot Encoders 1 to 8 | CC `0x10`..`0x17` (relative) | Adjust parameter (hold Shift for fine step) |
| V-Pot Push 1 to 8 | Note `0x20`..`0x27` | Momentary press/release, cycle switch, or reset continuous param |
| Mute 1 to 8 | Note `0x10`..`0x17` | Momentary press/release or toggle min/max |
| Bank `<` / `>` | Note `0x2E` / `0x2F` | Page parameters by 8 |
| Channel `<` / `>` | Note `0x30` / `0x31` | Scroll parameters by 1 (Shift + Channel switches devices) |
| Track / Send | Note `0x28` / `0x29` | Previous / Next associated VCV module |
| Shift | Note `0x46` | Fine encoder resolution and Shift shortcuts |
| Global View | Note `0x33` | Force full hardware resync |

For full SysEx details (including standard 2x56 LCD `0x12`, X-Touch color `0x72`, and Nauta MCU extended metadata `0x73`/`0x74`), see [PROTOCOL.md](PROTOCOL.md).

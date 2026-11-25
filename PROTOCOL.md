# MCU Bridge MIDI Protocol Specification (for DIY RP2040 / ESP32 Firmware & Standard MCU Surfaces)

MCU Bridge speaks standard **Mackie Control Universal (MCU)** over USB-MIDI, plus the optional Behringer X-Touch LCD color SysEx extension.

All SysEx messages use the Mackie manufacturer header `F0 00 00 66 <ID>`, where `<ID>` defaults to `0x14` (MCU Pro) and can be switched in the module right-click menu (`0x10`, `0x11`, `0x14`, `0x15`).

---

## 1. Host (VCV Rack) -> Hardware Controller

### 2x56 Scribble Strip LCD (SysEx `0x12`)
```text
F0 00 00 66 <ID> 12 <offset> <ascii_0> ... <ascii_N> F7
```
- `<offset>` is `0x00..0x37` (0..55) for **Row 1 (Parameter / Device Name)** and `0x38..0x6F` (56..111) for **Row 2 (Live Formatted Value + Unit)**.
- Each of the 8 strips occupies 7 characters:
  - Strip `i` (`0..7`) top row: offsets `i * 7` .. `i * 7 + 6`
  - Strip `i` (`0..7`) bottom row: offsets `56 + i * 7` .. `56 + i * 7 + 6`
- All text is sanitized to 7-bit printable ASCII (`0x20..0x7E`).
- On full sync, Row 1 and Row 2 are sent as two 56-byte packets; during live updates only changed spans are sent.

### Per-Strip Color Hint (Optional X-Touch SysEx `0x72`)
```text
F0 00 00 66 <ID> 72 <c0> <c1> <c2> <c3> <c4> <c5> <c6> <c7> F7
```
Each byte `ci` is `0..7`:
- `0` = Off (unassigned or blank spacer)
- `1` = Red (momentary button currently held/pressed)
- `2` = Green (latching discrete switch / toggle parameter)
- `3` = Yellow (active device in Device Select mode)
- `4` = Blue (inactive device in Device Select mode)
- `5` = Magenta (momentary button idle)
- `6` = Cyan (continuous parameter)
- `7` = White

### Nauta MCU Extended Independent Strip Metadata (SysEx `0x73`)
```text
F0 00 00 66 <ID> 73 <strip> <name ASCII> 1F <value ASCII> 1F <unit ASCII> F7
```
- Optional extension emitted alongside standard `0x12` 7-char LCD packets (ignored by standard MCU surfaces).
- `<strip>` is `0x00..0x07`; fields are separated by ASCII Unit Separator (`0x1F`) and sanitized to 7-bit printable ASCII (`0x20..0x7E`):
  - `name` (up to 19 chars): full parameter label, custom label, or spacer divider label.
  - `value` (up to 14 chars): pure numeric value or discrete state label (unit already split out).
  - `unit` (up to 8 chars): independent unit of measure (`Hz`, `kHz`, `%`, `dB`, `BPM`, `ms`, `V`, etc.).
- Named spacers send a non-empty `name` with empty `value`, empty `unit`, and color `0` (`Off`).

### Nauta MCU Temporary Banner Toast (SysEx `0x74`)
```text
F0 00 00 66 <ID> 74 <duration_100ms> <title ASCII> 1F <subtitle ASCII> F7
```
- Displays a brief framed banner on Display 1 (e.g. module name + `DEVICE 2/3` when switching devices), auto-dismissed after `<duration_100ms> * 100 ms` (clamped `200..5000 ms`) or immediately when any encoder is turned.

### Motorized Faders (14-bit Pitch Bend)
```text
E<strip> <lsb> <msb>
```
- Strip `0..7` uses MIDI channels `0..7` (`0xE0..0xE7`).
- 14-bit value = `(msb << 7) | lsb` (`0..16383`, mapped linearly to normalized parameter `0.0..1.0`).
- Suppressed while the strip's Fader Touch note is held or for 150 ms after an inbound fader move.

### V-Pot LED Rings (CC `0x30..0x37`)
```text
B0 <0x30 + strip> <ringByte>
```
- `0x00` = all LEDs off (unassigned strip)
- Otherwise:
  - Bits `0..3`: LED position `1..11`
  - Bits `4..5`: Ring mode (`0` Single Dot, `1` Boost/Cut, `2` Wrap/Fill, `3` Spread)
  - Bit `6` (`0x40`): Center LED (lit when a discrete parameter is non-minimum)

### Button LEDs (Note On Ch 1, `0x7F` = ON, `0x00` = OFF)
| Note (Hex) | Meaning |
| --- | --- |
| `0x10..0x17` | Strip 1..8 Mute LED (discrete parameter active indicator) |
| `0x18..0x1F` | Strip 1..8 Select LED (selected strip, or active device in Device Select mode) |
| `0x28` | Track LED (lit when > 1 associated device) |
| `0x29` | Send LED (lit when > 1 associated device) |
| `0x2B` | Plug-in LED (lit when Device Select mode is active) |
| `0x2E` | Bank Left LED (lit when earlier page exists) |
| `0x2F` | Bank Right LED (lit when next page exists) |

### 2-Digit Assignment Display (CC `0x4B` Left, CC `0x4A` Right)
```text
B0 4B <leftChar>
B0 4A <rightChar>
```
- Shows `P1`..`P9` (or `10`..`99`) for the active parameter page, `D1`..`D9` in Device Select mode, or `--` when no device is associated.
- MCU 7-segment codes: `'0'..'9'` -> `0x30..0x39`, `'A'..'Z'` -> `0x01..0x1A`, `'-'` -> `0x2D`, blank -> `0x20`.

---

## 2. Hardware Controller -> Host (VCV Rack)

| MIDI Message | Action |
| --- | --- |
| `E<0..7> <lsb> <msb>` | Set strip `0..7` parameter to absolute 14-bit normalized value (`0..16383`) |
| `B0 <0x10..0x17> <val>` | Relative V-Pot encoder (`0x01..0x3F` = CW `+steps`, `0x41..0x7F` = CCW `-steps`). Hold Shift (`0x46`) for fine control. |
| `90 <0x20..0x27> 7F/00` | V-Pot press/release: momentary hold/pulse on momentary buttons, cycles latching switches, resets continuous params to default, or selects device in Device Select mode |
| `90 <0x18..0x1F> 7F` | Strip Select: selects strip in Parameter mode, or activates device `page*8 + strip` in Device Select mode |
| `90 <0x10..0x17> 7F/00` | Strip Mute press/release: momentary hold/pulse on momentary buttons (with >=40 ms min pulse for fast taps), toggles latching/continuous params min/max |
| `90 <0x68..0x6F> 7F/00` | Fader Touch pressed / released (prevents motorized fader feedback fight) |
| `90 2E 7F` / `90 2F 7F` | Bank Left / Bank Right (page by 8 strips) |
| `90 30 7F` / `90 31 7F` | Channel Left / Right (scroll by 1 strip; with Shift held, switches Prev/Next device) |
| `90 28 7F` / `90 29 7F` | Track / Send: switch Previous / Next associated VCV module |
| `90 2B 7F` | Plug-in: toggle **Device Select Mode** (all 8 strips show associated modules) |
| `90 33 7F` | Global View: force full LCD / fader / LED resync |
| `90 46 7F/00` | Shift held / released (fine encoder step + Shift shortcuts) |
| `F0 00 00 66 <ID> 00 F7` | MCU Device Query: host replies with `F0 00 00 66 <ID> 01 "MCUBRDG" 01 02 03 04 F7` and pushes a full state sync |

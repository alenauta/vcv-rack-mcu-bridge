#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mcubridge {

static constexpr int kStripCount = 8;

/**
 * Strip backlight/accent color palette.
 * Indices 0..7 match the Behringer X-Touch MCU color SysEx extension
 * (F0 00 00 66 <id> 72 c0..c7 F7) and provide a clean color hint for
 * DIY OLED/TFT hardware controllers.
 */
enum class StripColor : uint8_t {
	Off = 0,
	Red = 1,
	Green = 2,
	Yellow = 3,
	Blue = 4,
	Magenta = 5,
	Cyan = 6,
	White = 7
};

struct StripState {
	bool assigned = false;
	std::string topText;      // 7-char MCU parameter name (or device name in Device Select mode)
	std::string bottomText;   // 7-char MCU formatted value + unit (or status in Device Select mode)
	std::string fullLabel;    // Extended independent label (up to 16 chars) for Nauta MCU SysEx 0x73
	std::string pureValue;    // Extended independent value (up to 10 chars, unit split out)
	std::string unitText;     // Extended independent unit (up to 8 chars: Hz, kHz, %, dB, BPM...)
	float normalizedValue = 0.f;  // [0.0, 1.0]
	bool isDiscrete = false;      // Switch / stepped parameter
	bool isToggledOn = false;     // Highlight / toggle LED state
	bool isSelected = false;      // Select button LED state
	StripColor color = StripColor::Off;
};

struct SurfaceState {
	StripState strips[kStripCount];
	int activeDeviceIndex = -1;  // 0-based index in associated devices list
	int totalDevices = 0;
	int pageIndex = 0;           // 0-based page/bank index
	int totalPages = 1;
	bool deviceSelectMode = false;
	bool canBankLeft = false;
	bool canBankRight = false;
	bool canPrevDevice = false;
	bool canNextDevice = false;

	// Optional one-shot hardware banner toast (increment bannerSeq to emit)
	uint64_t bannerSeq = 0;
	uint8_t bannerDurationDeciSec = 9; // e.g. 9 = 900 ms
	std::string bannerTitle;
	std::string bannerSub;
};

struct SurfaceCallbacks {
	std::function<void(int stripIndex, float normalizedValue)> onStripValueAbsolute;
	std::function<void(int stripIndex, float normalizedDelta, bool fine)> onStripValueRelative;
	std::function<void(int stripIndex, bool pressed)> onStripEncoderPress;
	std::function<void(int stripIndex)> onStripSelect;
	std::function<void(int stripIndex, bool pressed)> onStripToggle;
	std::function<void(int deltaPages)> onPageDelta;
	std::function<void(int deltaSlots)> onSlotOffsetDelta;
	std::function<void(int deltaDevices)> onDeviceDelta;
	std::function<void()> onToggleDeviceSelectMode;
	std::function<void()> onRequestFullSync;
};

using RawMidiMessage = std::vector<uint8_t>;
using MidiSendFn = std::function<void(const RawMidiMessage&)>;

/**
 * Protocol-agnostic transport interface for control surfaces.
 *
 * MCU is implemented in McuProtocol; future protocols (OSC, custom USB-HID/SysEx)
 * can implement this interface without changing parameter discovery, profiles, or UI.
 */
class SurfaceProtocol {
public:
	virtual ~SurfaceProtocol() = default;

	virtual std::string getProtocolName() const = 0;

	virtual void handleIncomingMidi(
		const RawMidiMessage& msg,
		double nowSeconds,
		const SurfaceCallbacks& callbacks,
		const MidiSendFn& sendFn) = 0;

	virtual void flushOutbound(
		const SurfaceState& state,
		double nowSeconds,
		const MidiSendFn& sendFn) = 0;

	virtual void forceFullSync() = 0;

	virtual bool isStripTouched(int stripIndex) const = 0;
};

} // namespace mcubridge

#pragma once

#include "SurfaceProtocol.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace mcubridge {

enum class VPotRingMode : uint8_t {
	SingleDot = 0,
	BoostCut = 1,
	Wrap = 2,
	Spread = 3
};

struct McuConfig {
	uint8_t modelId = 0x14;              // 0x14 = MCU Pro, 0x10 = Logic Control
	bool sendColors = true;              // Behringer X-Touch color SysEx (cmd 0x72)
	VPotRingMode ringMode = VPotRingMode::Wrap;
	float coarseEncoderStep = 1.f / 64.f;
	float fineEncoderStep = 1.f / 256.f;
	double echoSuppressSeconds = 0.15;   // Suppress outbound fader feedback right after inbound move
};

namespace mcu {
// Standard MCU Note numbers
static constexpr uint8_t kNoteRecBase = 0x00;
static constexpr uint8_t kNoteSoloBase = 0x08;
static constexpr uint8_t kNoteMuteBase = 0x10;
static constexpr uint8_t kNoteSelectBase = 0x18;
static constexpr uint8_t kNoteVPotPressBase = 0x20;

static constexpr uint8_t kNoteTrackPrevDev = 0x28;
static constexpr uint8_t kNoteSendNextDev = 0x29;
static constexpr uint8_t kNotePluginDevMode = 0x2B;

static constexpr uint8_t kNoteBankLeft = 0x2E;
static constexpr uint8_t kNoteBankRight = 0x2F;
static constexpr uint8_t kNoteChannelLeft = 0x30;
static constexpr uint8_t kNoteChannelRight = 0x31;
static constexpr uint8_t kNoteGlobalViewSync = 0x33;

static constexpr uint8_t kNoteShift = 0x46;
static constexpr uint8_t kNoteFaderTouchBase = 0x68;

// Standard MCU CC numbers
static constexpr uint8_t kCcVPotDeltaBase = 0x10;
static constexpr uint8_t kCcVPotRingBase = 0x30;
static constexpr uint8_t kCcAssignDigitRight = 0x4A;
static constexpr uint8_t kCcAssignDigitLeft = 0x4B;

// SysEx commands
static constexpr uint8_t kSysExDeviceQuery = 0x00;
static constexpr uint8_t kSysExHostReply = 0x01;
static constexpr uint8_t kSysExLcdWrite = 0x12;
static constexpr uint8_t kSysExXTouchColor = 0x72;
static constexpr uint8_t kSysExStripMeta = 0x73; // Nauta MCU extended independent name/value/unit
static constexpr uint8_t kSysExBanner = 0x74;    // Nauta MCU temporary OLED banner toast
static constexpr uint8_t kMetaFieldSep = 0x1F;

static constexpr size_t kLcdRowWidth = 56;
static constexpr size_t kLcdTotalChars = 112;
static constexpr size_t kStripWidth = 7;
} // namespace mcu

class McuProtocol : public SurfaceProtocol {
public:
	explicit McuProtocol(const McuConfig& config = McuConfig());

	std::string getProtocolName() const override {
		return "MCU";
	}

	const McuConfig& getConfig() const {
		return config_;
	}
	void setConfig(const McuConfig& config);

	void handleIncomingMidi(
		const RawMidiMessage& msg,
		double nowSeconds,
		const SurfaceCallbacks& callbacks,
		const MidiSendFn& sendFn) override;

	void flushOutbound(
		const SurfaceState& state,
		double nowSeconds,
		const MidiSendFn& sendFn) override;

	void forceFullSync() override;

	bool isStripTouched(int stripIndex) const override;

	bool isShiftHeld() const {
		return shiftHeld_;
	}

	/** Returns the latest rendered 2x56 LCD lines (for UI preview / testing). */
	std::string getLastLcdRow(int row) const;

	/** Utility conversions exposed for unit testing. */
	static uint16_t normalizedToPitchBend14(float norm);
	static float pitchBend14ToNormalized(uint16_t value14);
	static int decodeVPotDelta(uint8_t ccValue);
	static uint8_t encodeVPotRing(float norm, VPotRingMode mode, bool assigned, bool centerLed = false);
	static uint8_t encodeSevenSegmentChar(char c);

private:
	void emitLcdDiffs(const std::array<char, mcu::kLcdTotalChars>& desired, const MidiSendFn& sendFn);
	void emitLedIfChanged(uint8_t note, bool on, const MidiSendFn& sendFn);
	void emitAssignDisplay(const SurfaceState& state, const MidiSendFn& sendFn);

	McuConfig config_;

	bool fullSyncPending_ = true;
	bool shiftHeld_ = false;

	std::array<char, mcu::kLcdTotalChars> prevLcd_;
	std::array<std::string, kStripCount> prevMeta_;
	std::array<bool, kStripCount> prevMetaSent_;
	std::array<int, kStripCount> prevFaders_;
	std::array<int, kStripCount> prevRings_;
	std::array<uint8_t, kStripCount> prevColors_;
	std::array<bool, kStripCount> faderTouched_;
	std::array<double, kStripCount> lastInboundFaderTime_;

	std::array<int8_t, 128> prevNoteLeds_;  // -1 unknown, 0 off, 1 on
	int prevAssignLeft_ = -1;
	int prevAssignRight_ = -1;
	uint64_t lastBannerSeq_ = 0;
};

} // namespace mcubridge

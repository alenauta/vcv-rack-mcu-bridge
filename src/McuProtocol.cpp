#include "McuProtocol.hpp"
#include "ModuleProfile.hpp"

#include <algorithm>
#include <cmath>

namespace mcubridge {

McuProtocol::McuProtocol(const McuConfig& config) : config_(config) {
	prevLcd_.fill(' ');
	prevMeta_.fill(std::string());
	prevMetaSent_.fill(false);
	prevFaders_.fill(-1);
	prevRings_.fill(-1);
	prevColors_.fill(0xFF);
	faderTouched_.fill(false);
	lastInboundFaderTime_.fill(-1000.0);
	prevNoteLeds_.fill(-1);
}

void McuProtocol::setConfig(const McuConfig& config) {
	bool needsResync = (config.modelId != config_.modelId) ||
		(config.sendColors != config_.sendColors) ||
		(config.ringMode != config_.ringMode);
	config_ = config;
	if (needsResync) {
		forceFullSync();
	}
}

void McuProtocol::forceFullSync() {
	fullSyncPending_ = true;
	prevMetaSent_.fill(false);
	prevFaders_.fill(-1);
	prevRings_.fill(-1);
	prevColors_.fill(0xFF);
	prevNoteLeds_.fill(-1);
	prevAssignLeft_ = -1;
	prevAssignRight_ = -1;
}

bool McuProtocol::isStripTouched(int stripIndex) const {
	if (stripIndex < 0 || stripIndex >= kStripCount)
		return false;
	return faderTouched_[stripIndex];
}

std::string McuProtocol::getLastLcdRow(int row) const {
	if (row < 0 || row > 1)
		return "";
	size_t offset = static_cast<size_t>(row) * mcu::kLcdRowWidth;
	return std::string(prevLcd_.data() + offset, mcu::kLcdRowWidth);
}

uint16_t McuProtocol::normalizedToPitchBend14(float norm) {
	float clamped = std::max(0.f, std::min(1.f, norm));
	int v = static_cast<int>(std::lround(clamped * 16383.f));
	if (v < 0) v = 0;
	if (v > 16383) v = 16383;
	return static_cast<uint16_t>(v);
}

float McuProtocol::pitchBend14ToNormalized(uint16_t value14) {
	if (value14 >= 16383)
		return 1.f;
	return static_cast<float>(value14) / 16383.f;
}

int McuProtocol::decodeVPotDelta(uint8_t ccValue) {
	int mag = static_cast<int>(ccValue & 0x3F);
	if (mag == 0)
		return 0;
	bool ccw = (ccValue & 0x40) != 0;
	return ccw ? -mag : mag;
}

uint8_t McuProtocol::encodeVPotRing(float norm, VPotRingMode mode, bool assigned, bool centerLed) {
	if (!assigned)
		return 0x00;
	float clamped = std::max(0.f, std::min(1.f, norm));
	uint8_t pos = static_cast<uint8_t>(1 + std::lround(clamped * 10.f)); // 1..11
	if (pos < 1) pos = 1;
	if (pos > 11) pos = 11;
	uint8_t modeBits = static_cast<uint8_t>(static_cast<uint8_t>(mode) & 0x03) << 4;
	uint8_t centerBit = centerLed ? 0x40 : 0x00;
	return static_cast<uint8_t>(centerBit | modeBits | pos);
}

uint8_t McuProtocol::encodeSevenSegmentChar(char c) {
	if (c >= '0' && c <= '9') {
		return static_cast<uint8_t>(0x30 + (c - '0'));
	}
	if (c >= 'A' && c <= 'Z') {
		return static_cast<uint8_t>(0x01 + (c - 'A'));
	}
	if (c >= 'a' && c <= 'z') {
		return static_cast<uint8_t>(0x01 + (c - 'a'));
	}
	if (c == '-') {
		return 0x2D;
	}
	return 0x20; // Blank
}

void McuProtocol::handleIncomingMidi(
	const RawMidiMessage& msg,
	double nowSeconds,
	const SurfaceCallbacks& callbacks,
	const MidiSendFn& sendFn) {
	if (msg.empty())
		return;

	// SysEx handling (e.g. MCU Device Query F0 00 00 66 <id> 00 F7)
	if (msg[0] == 0xF0) {
		if (msg.size() >= 7 &&
			msg[1] == 0x00 && msg[2] == 0x00 && msg[3] == 0x66 &&
			msg[5] == mcu::kSysExDeviceQuery) {
			uint8_t replyModelId = msg[4];
			if (sendFn) {
				// Reply with MCU Host Connection Reply (cmd 0x01) + 7-byte ASCII serial + 4-byte challenge
				RawMidiMessage reply = {
					0xF0, 0x00, 0x00, 0x66, replyModelId, mcu::kSysExHostReply,
					'M', 'C', 'U', 'B', 'R', 'D', 'G',
					0x01, 0x02, 0x03, 0x04,
					0xF7
				};
				sendFn(reply);
			}
			forceFullSync();
			if (callbacks.onRequestFullSync) {
				callbacks.onRequestFullSync();
			}
		}
		return;
	}

	uint8_t status = msg[0] & 0xF0;
	uint8_t channel = msg[0] & 0x0F;

	// Pitch Bend (0xE0..0xE7): 14-bit Motorized Faders for strips 0..7
	if (status == 0xE0 && msg.size() >= 3) {
		if (channel < kStripCount) {
			uint16_t lsb = static_cast<uint16_t>(msg[1] & 0x7F);
			uint16_t msb = static_cast<uint16_t>(msg[2] & 0x7F);
			uint16_t val14 = static_cast<uint16_t>((msb << 7) | lsb);
			lastInboundFaderTime_[channel] = nowSeconds;
			prevFaders_[channel] = static_cast<int>(val14);
			if (callbacks.onStripValueAbsolute) {
				callbacks.onStripValueAbsolute(static_cast<int>(channel), pitchBend14ToNormalized(val14));
			}
		}
		return;
	}

	// Control Change (0xB0): V-Pot relative encoders (CC 0x10..0x17)
	if (status == 0xB0 && channel == 0 && msg.size() >= 3) {
		uint8_t cc = msg[1] & 0x7F;
		uint8_t val = msg[2] & 0x7F;
		if (cc >= mcu::kCcVPotDeltaBase && cc < mcu::kCcVPotDeltaBase + kStripCount) {
			int strip = static_cast<int>(cc - mcu::kCcVPotDeltaBase);
			int steps = decodeVPotDelta(val);
			if (steps != 0 && callbacks.onStripValueRelative) {
				float stepSize = shiftHeld_ ? config_.fineEncoderStep : config_.coarseEncoderStep;
				callbacks.onStripValueRelative(strip, static_cast<float>(steps) * stepSize, shiftHeld_);
			}
		}
		return;
	}

	// Note On / Note Off (0x90 / 0x80) on channel 0: MCU buttons and fader touch
	if ((status == 0x90 || status == 0x80) && channel == 0 && msg.size() >= 3) {
		uint8_t note = msg[1] & 0x7F;
		bool pressed = (status == 0x90) && ((msg[2] & 0x7F) > 0);

		// Fader Touch (0x68..0x6F)
		if (note >= mcu::kNoteFaderTouchBase && note < mcu::kNoteFaderTouchBase + kStripCount) {
			int strip = static_cast<int>(note - mcu::kNoteFaderTouchBase);
			bool wasTouched = faderTouched_[strip];
			faderTouched_[strip] = pressed;
			if (wasTouched && !pressed) {
				// Force fader resync upon release in case Rack parameter moved or clamped
				prevFaders_[strip] = -1;
			}
			return;
		}

		// Shift modifier (0x46)
		if (note == mcu::kNoteShift) {
			shiftHeld_ = pressed;
			return;
		}

		// Strip V-Pot press and Mute forward both press and release (needed for momentary buttons)
		if (note >= mcu::kNoteVPotPressBase && note < mcu::kNoteVPotPressBase + kStripCount) {
			if (callbacks.onStripEncoderPress) {
				callbacks.onStripEncoderPress(static_cast<int>(note - mcu::kNoteVPotPressBase), pressed);
			}
			return;
		}
		if (note >= mcu::kNoteMuteBase && note < mcu::kNoteMuteBase + kStripCount) {
			if (callbacks.onStripToggle) {
				callbacks.onStripToggle(static_cast<int>(note - mcu::kNoteMuteBase), pressed);
			}
			return;
		}

		// Remaining navigation/select action buttons fire on press only
		if (!pressed)
			return;

		if (note >= mcu::kNoteSelectBase && note < mcu::kNoteSelectBase + kStripCount) {
			if (callbacks.onStripSelect) {
				callbacks.onStripSelect(static_cast<int>(note - mcu::kNoteSelectBase));
			}
		} else if (note == mcu::kNoteBankLeft) {
			if (callbacks.onPageDelta) callbacks.onPageDelta(-1);
		} else if (note == mcu::kNoteBankRight) {
			if (callbacks.onPageDelta) callbacks.onPageDelta(+1);
		} else if (note == mcu::kNoteChannelLeft) {
			if (shiftHeld_) {
				if (callbacks.onDeviceDelta) callbacks.onDeviceDelta(-1);
			} else {
				if (callbacks.onSlotOffsetDelta) callbacks.onSlotOffsetDelta(-1);
			}
		} else if (note == mcu::kNoteChannelRight) {
			if (shiftHeld_) {
				if (callbacks.onDeviceDelta) callbacks.onDeviceDelta(+1);
			} else {
				if (callbacks.onSlotOffsetDelta) callbacks.onSlotOffsetDelta(+1);
			}
		} else if (note == mcu::kNoteTrackPrevDev) {
			if (callbacks.onDeviceDelta) callbacks.onDeviceDelta(-1);
		} else if (note == mcu::kNoteSendNextDev) {
			if (callbacks.onDeviceDelta) callbacks.onDeviceDelta(+1);
		} else if (note == mcu::kNotePluginDevMode) {
			if (callbacks.onToggleDeviceSelectMode) callbacks.onToggleDeviceSelectMode();
		} else if (note == mcu::kNoteGlobalViewSync) {
			forceFullSync();
			if (callbacks.onRequestFullSync) callbacks.onRequestFullSync();
		}
	}
}

void McuProtocol::emitLcdDiffs(const std::array<char, mcu::kLcdTotalChars>& desired, const MidiSendFn& sendFn) {
	if (!sendFn) {
		prevLcd_ = desired;
		return;
	}

	if (fullSyncPending_) {
		// Send row 0 and row 1 cleanly as two 56-char SysEx packets (better compatibility with smaller MCU/DIY USB-MIDI buffers)
		for (int row = 0; row < 2; ++row) {
			size_t offset = static_cast<size_t>(row) * mcu::kLcdRowWidth;
			RawMidiMessage sysex(8 + mcu::kLcdRowWidth);
			sysex[0] = 0xF0;
			sysex[1] = 0x00;
			sysex[2] = 0x00;
			sysex[3] = 0x66;
			sysex[4] = config_.modelId;
			sysex[5] = mcu::kSysExLcdWrite;
			sysex[6] = static_cast<uint8_t>(offset);
			for (size_t i = 0; i < mcu::kLcdRowWidth; ++i) {
				sysex[7 + i] = static_cast<uint8_t>(desired[offset + i] & 0x7F);
			}
			sysex[7 + mcu::kLcdRowWidth] = 0xF7;
			sendFn(sysex);
		}
		prevLcd_ = desired;
		return;
	}

	// Incremental diff per row, coalescing small gaps (<= 6 bytes) so SysEx overhead stays minimal
	constexpr size_t kGapMerge = 6;
	for (int row = 0; row < 2; ++row) {
		size_t rowBase = static_cast<size_t>(row) * mcu::kLcdRowWidth;
		size_t rowEnd = rowBase + mcu::kLcdRowWidth;
		size_t pos = rowBase;

		while (pos < rowEnd) {
			if (desired[pos] == prevLcd_[pos]) {
				++pos;
				continue;
			}

			size_t spanStart = pos;
			size_t spanEnd = pos + 1;
			size_t scan = spanEnd;
			while (scan < rowEnd) {
				if (desired[scan] != prevLcd_[scan]) {
					spanEnd = scan + 1;
					++scan;
				} else if (scan - spanEnd < kGapMerge) {
					++scan;
				} else {
					break;
				}
			}

			size_t spanLen = spanEnd - spanStart;
			RawMidiMessage sysex(8 + spanLen);
			sysex[0] = 0xF0;
			sysex[1] = 0x00;
			sysex[2] = 0x00;
			sysex[3] = 0x66;
			sysex[4] = config_.modelId;
			sysex[5] = mcu::kSysExLcdWrite;
			sysex[6] = static_cast<uint8_t>(spanStart);
			for (size_t i = 0; i < spanLen; ++i) {
				char ch = desired[spanStart + i];
				sysex[7 + i] = static_cast<uint8_t>(ch & 0x7F);
				prevLcd_[spanStart + i] = ch;
			}
			sysex[7 + spanLen] = 0xF7;
			sendFn(sysex);

			pos = spanEnd;
		}
	}
}

void McuProtocol::emitLedIfChanged(uint8_t note, bool on, const MidiSendFn& sendFn) {
	if (note >= 128)
		return;
	int8_t desired = on ? 1 : 0;
	if (prevNoteLeds_[note] == desired)
		return;
	prevNoteLeds_[note] = desired;
	if (sendFn) {
		sendFn({0x90, note, static_cast<uint8_t>(on ? 0x7F : 0x00)});
	}
}

void McuProtocol::emitAssignDisplay(const SurfaceState& state, const MidiSendFn& sendFn) {
	char leftChar = '-';
	char rightChar = '-';

	if (state.totalDevices > 0) {
		if (state.deviceSelectMode) {
			leftChar = 'D';
			int devNum = (state.activeDeviceIndex >= 0 ? state.activeDeviceIndex + 1 : 0) % 10;
			rightChar = static_cast<char>('0' + devNum);
		} else {
			int pageNum = state.pageIndex + 1;
			if (pageNum < 10) {
				leftChar = 'P';
				rightChar = static_cast<char>('0' + pageNum);
			} else {
				int clamped = std::min(pageNum, 99);
				leftChar = static_cast<char>('0' + (clamped / 10));
				rightChar = static_cast<char>('0' + (clamped % 10));
			}
		}
	}

	uint8_t leftCode = encodeSevenSegmentChar(leftChar);
	uint8_t rightCode = encodeSevenSegmentChar(rightChar);

	if (prevAssignLeft_ != static_cast<int>(leftCode)) {
		prevAssignLeft_ = static_cast<int>(leftCode);
		if (sendFn) {
			sendFn({0xB0, mcu::kCcAssignDigitLeft, leftCode});
		}
	}
	if (prevAssignRight_ != static_cast<int>(rightCode)) {
		prevAssignRight_ = static_cast<int>(rightCode);
		if (sendFn) {
			sendFn({0xB0, mcu::kCcAssignDigitRight, rightCode});
		}
	}
}

void McuProtocol::flushOutbound(
	const SurfaceState& state,
	double nowSeconds,
	const MidiSendFn& sendFn) {

	// 1. Build 2x56 LCD buffer
	std::array<char, mcu::kLcdTotalChars> desiredLcd;
	desiredLcd.fill(' ');

	for (int i = 0; i < kStripCount; ++i) {
		const StripState& s = state.strips[i];
		std::string top = s.assigned ? padOrTrimAscii(s.topText, mcu::kStripWidth) : std::string(mcu::kStripWidth, ' ');
		std::string bot = s.assigned ? padOrTrimAscii(s.bottomText, mcu::kStripWidth) : std::string(mcu::kStripWidth, ' ');
		for (size_t c = 0; c < mcu::kStripWidth; ++c) {
			desiredLcd[static_cast<size_t>(i) * mcu::kStripWidth + c] = top[c];
			desiredLcd[mcu::kLcdRowWidth + static_cast<size_t>(i) * mcu::kStripWidth + c] = bot[c];
		}
	}

	emitLcdDiffs(desiredLcd, sendFn);

	// 2. Optional X-Touch / DIY color SysEx (F0 00 00 66 <id> 72 c0..c7 F7)
	if (config_.sendColors) {
		bool colorChanged = fullSyncPending_;
		std::array<uint8_t, kStripCount> desiredColors;
		for (int i = 0; i < kStripCount; ++i) {
			uint8_t c = state.strips[i].assigned ? static_cast<uint8_t>(state.strips[i].color) : 0;
			desiredColors[i] = c & 0x07;
			if (desiredColors[i] != prevColors_[i]) {
				colorChanged = true;
			}
		}
		if (colorChanged) {
			prevColors_ = desiredColors;
			if (sendFn) {
				RawMidiMessage sysex = {
					0xF0, 0x00, 0x00, 0x66, config_.modelId, mcu::kSysExXTouchColor,
					desiredColors[0], desiredColors[1], desiredColors[2], desiredColors[3],
					desiredColors[4], desiredColors[5], desiredColors[6], desiredColors[7],
					0xF7
				};
				sendFn(sysex);
			}
		}
	}

	// 2b. Nauta MCU extended independent strip metadata (SysEx 0x73):
	//     F0 00 00 66 <id> 73 <strip> <fullLabel> 1F <pureValue> 1F <unitText> F7
	bool anyExtMetaInState = false;
	for (int i = 0; i < kStripCount; ++i) {
		if (!state.strips[i].fullLabel.empty() || !state.strips[i].pureValue.empty() || !state.strips[i].unitText.empty()) {
			anyExtMetaInState = true;
			break;
		}
	}
	for (int i = 0; i < kStripCount; ++i) {
		const StripState& s = state.strips[i];
		std::string name = s.assigned ? toAscii7(s.fullLabel) : std::string();
		std::string val = s.assigned ? toAscii7(s.pureValue) : std::string();
		std::string unit = s.assigned ? toAscii7(s.unitText) : std::string();
		if (name.size() > 19) name.resize(19);
		if (val.size() > 14) val.resize(14);
		if (unit.size() > 8) unit.resize(8);

		std::string encoded;
		encoded.reserve(name.size() + val.size() + unit.size() + 2);
		encoded += name;
		encoded.push_back(static_cast<char>(mcu::kMetaFieldSep));
		encoded += val;
		encoded.push_back(static_cast<char>(mcu::kMetaFieldSep));
		encoded += unit;

		bool shouldSend = (anyExtMetaInState || prevMetaSent_[i]) &&
			(!prevMetaSent_[i] || fullSyncPending_ || prevMeta_[i] != encoded);
		if (shouldSend) {
			prevMeta_[i] = encoded;
			prevMetaSent_[i] = true;
			if (sendFn) {
				RawMidiMessage sysex(8 + encoded.size());
				sysex[0] = 0xF0;
				sysex[1] = 0x00;
				sysex[2] = 0x00;
				sysex[3] = 0x66;
				sysex[4] = config_.modelId;
				sysex[5] = mcu::kSysExStripMeta;
				sysex[6] = static_cast<uint8_t>(i);
				for (size_t k = 0; k < encoded.size(); ++k) {
					sysex[7 + k] = static_cast<uint8_t>(encoded[k] & 0x7F);
				}
				sysex[7 + encoded.size()] = 0xF7;
				sendFn(sysex);
			}
		}
	}

	// 3. Per-strip motorized faders, V-Pot LED rings, and Select/Mute LEDs
	for (int i = 0; i < kStripCount; ++i) {
		const StripState& s = state.strips[i];

		// Motorized fader (14-bit Pitch Bend on channel i)
		uint16_t desiredFader = s.assigned ? normalizedToPitchBend14(s.normalizedValue) : 0;
		bool suppressed = faderTouched_[i] ||
			((nowSeconds - lastInboundFaderTime_[i]) < config_.echoSuppressSeconds);
		if (!suppressed && prevFaders_[i] != static_cast<int>(desiredFader)) {
			prevFaders_[i] = static_cast<int>(desiredFader);
			if (sendFn) {
				uint8_t status = static_cast<uint8_t>(0xE0 | (i & 0x07));
				uint8_t lsb = static_cast<uint8_t>(desiredFader & 0x7F);
				uint8_t msb = static_cast<uint8_t>((desiredFader >> 7) & 0x7F);
				sendFn({status, lsb, msb});
			}
		}

		// V-Pot LED ring (CC 0x30 + i)
		uint8_t desiredRing = encodeVPotRing(s.normalizedValue, config_.ringMode, s.assigned, s.isToggledOn);
		if (prevRings_[i] != static_cast<int>(desiredRing)) {
			prevRings_[i] = static_cast<int>(desiredRing);
			if (sendFn) {
				sendFn({0xB0, static_cast<uint8_t>(mcu::kCcVPotRingBase + i), desiredRing});
			}
		}

		// Strip Select & Mute LEDs
		emitLedIfChanged(static_cast<uint8_t>(mcu::kNoteSelectBase + i), s.assigned && s.isSelected, sendFn);
		emitLedIfChanged(static_cast<uint8_t>(mcu::kNoteMuteBase + i), s.assigned && s.isToggledOn, sendFn);
	}

	// 4. Navigation / Mode LEDs and 2-digit Assignment Display
	emitLedIfChanged(mcu::kNoteBankLeft, state.canBankLeft, sendFn);
	emitLedIfChanged(mcu::kNoteBankRight, state.canBankRight, sendFn);
	emitLedIfChanged(mcu::kNoteTrackPrevDev, state.canPrevDevice, sendFn);
	emitLedIfChanged(mcu::kNoteSendNextDev, state.canNextDevice, sendFn);
	emitLedIfChanged(mcu::kNotePluginDevMode, state.deviceSelectMode, sendFn);

	emitAssignDisplay(state, sendFn);

	// 5. Optional one-shot hardware banner toast (SysEx 0x74):
	//    F0 00 00 66 <id> 74 <duration_100ms> <title> 1F <subtitle> F7
	if (state.bannerSeq != 0 && state.bannerSeq != lastBannerSeq_) {
		lastBannerSeq_ = state.bannerSeq;
		if (sendFn && !state.bannerTitle.empty()) {
			std::string title = toAscii7(state.bannerTitle);
			std::string sub = toAscii7(state.bannerSub);
			if (title.size() > 15) title.resize(15);
			if (sub.size() > 15) sub.resize(15);
			uint8_t dur = state.bannerDurationDeciSec;
			if (dur < 2) dur = 2;
			if (dur > 50) dur = 50;

			std::string payload = title;
			payload.push_back(static_cast<char>(mcu::kMetaFieldSep));
			payload += sub;

			RawMidiMessage sysex(8 + payload.size());
			sysex[0] = 0xF0;
			sysex[1] = 0x00;
			sysex[2] = 0x00;
			sysex[3] = 0x66;
			sysex[4] = config_.modelId;
			sysex[5] = mcu::kSysExBanner;
			sysex[6] = dur;
			for (size_t k = 0; k < payload.size(); ++k) {
				sysex[7 + k] = static_cast<uint8_t>(payload[k] & 0x7F);
			}
			sysex[7 + payload.size()] = 0xF7;
			sendFn(sysex);
		}
	}

	fullSyncPending_ = false;
}

} // namespace mcubridge

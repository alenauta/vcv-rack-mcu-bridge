#include "McuProtocol.hpp"
#include "ModuleProfile.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace mcubridge;

namespace {

int gPassed = 0;
int gFailed = 0;

#define CHECK(expr) do { \
	if (!(expr)) { \
		std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " : " #expr << "\n"; \
		++gFailed; \
	} else { \
		++gPassed; \
	} \
} while (0)

#define CHECK_EQ(a, b) do { \
	auto _va = (a); \
	auto _vb = (b); \
	if (!(_va == _vb)) { \
		std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " : " #a " (" << _va << ") != " #b " (" << _vb << ")\n"; \
		++gFailed; \
	} else { \
		++gPassed; \
	} \
} while (0)

void testAsciiAndAbbreviations() {
	// UTF-8 audio symbols -> strictly 7-bit ASCII
	CHECK_EQ(toAscii7("180\xC2\xB0"), std::string("180d"));      // 180°
	CHECK_EQ(toAscii7("10 \xC2\xB5s"), std::string("10 us"));     // 10 µs
	CHECK_EQ(toAscii7("\xE2\x88\x9E dB"), std::string("inf dB")); // ∞ dB
	CHECK_EQ(toAscii7("A\xE2\x80\x94" "B"), std::string("A-B")); // em-dash -> hyphen

	// Smart synth abbreviations fit in 7 characters
	CHECK_EQ(abbreviateLabel("Cutoff", 7), std::string("Cutoff"));
	CHECK_EQ(abbreviateLabel("Resonance", 7), std::string("Res"));
	CHECK_EQ(abbreviateLabel("Frequency CV", 7), std::string("Freq CV"));
	CHECK_EQ(abbreviateLabel("Oscillator 2", 7), std::string("Osc 2"));
	CHECK(abbreviateLabel("Envelope Attenuverter 1", 7).size() <= 7);

	// Value + unit formatting preserves unit when trimming excess decimals
	CHECK_EQ(formatStripValue("1.24", " kHz", 7), std::string("1.24kHz"));
	CHECK_EQ(formatStripValue("440.123", " Hz", 7), std::string("440.1Hz"));
	CHECK_EQ(formatStripValue("62", "%", 7), std::string("62%"));
	CHECK(formatStripValue("-12.345", " dB", 7).size() <= 7);
	CHECK_EQ(formatStripValue("-12.345", " dB", 7), std::string("-12.3dB"));

	// Independent value/unit extraction (including Surge XT style embedded units + note hints)
	std::string pv, pu;
	splitDisplayValueAndUnit("33.42 Hz (~C1)", "", &pv, &pu);
	CHECK_EQ(pv, std::string("33.42"));
	CHECK_EQ(pu, std::string("Hz"));

	splitDisplayValueAndUnit("1234.56", " kHz", &pv, &pu);
	CHECK_EQ(pv, std::string("1234.56"));
	CHECK_EQ(pu, std::string("kHz"));

	splitDisplayValueAndUnit("1/16", "", &pv, &pu);
	CHECK_EQ(pv, std::string("1/16"));
	CHECK_EQ(pu, std::string(""));
}

void testModuleProfileOperationsAndPersistence() {
	std::vector<DiscoveredParam> params = {
		{0, "Frequency", false},
		{1, "Resonance", false},
		{2, "Drive", false},
		{3, "Mode", true},
	};

	ModuleProfile prof;
	prof.pluginSlug = "Fundamental";
	prof.modelSlug = "VCF";
	prof.displayName = "VCV VCF";
	prof.resetToDefaults(params);

	CHECK_EQ(prof.slots.size(), size_t(4));
	CHECK_EQ(prof.getVisibleSlotIndices().size(), size_t(4));

	// Reorder: move Resonance (index 1) up to index 0
	CHECK(prof.moveSlot(1, -1));
	CHECK_EQ(prof.slots[0].paramId, 1);
	CHECK_EQ(prof.slots[1].paramId, 0);

	// Hide Drive (index 2)
	CHECK(prof.setSlotVisible(2, false));
	CHECK_EQ(prof.getVisibleSlotIndices().size(), size_t(3));

	// Insert spacer at index 2, name it "FILTER", set custom label on index 0, and ButtonMode on Mode (index 4)
	CHECK(prof.insertSpacer(2));
	CHECK(prof.slots[2].isSpacer);
	CHECK(prof.setCustomLabel(2, "FILTER"));
	CHECK_EQ(prof.slots[2].customLabel, std::string("FILTER"));
	CHECK(prof.setCustomLabel(0, "RESO"));
	CHECK_EQ(prof.slots[0].customLabel, std::string("RESO"));
	CHECK(prof.setButtonMode(4, ButtonMode::Momentary));
	CHECK_EQ(static_cast<int>(prof.slots[4].buttonMode), static_cast<int>(ButtonMode::Momentary));

	// Sync when module gains a new parameter (id 4) and loses param 2
	std::vector<DiscoveredParam> updatedParams = {
		{0, "Frequency", false},
		{1, "Resonance", false},
		{3, "Mode", true},
		{4, "Fine", false},
	};
	CHECK(prof.syncWithDiscoveredParams(updatedParams));
	// Expected slots: [1 (RESO), 0, spacer, 3, 4]
	CHECK_EQ(prof.slots.size(), size_t(5));
	CHECK_EQ(prof.slots[0].paramId, 1);
	CHECK_EQ(prof.slots[0].customLabel, std::string("RESO"));
	CHECK(prof.slots[2].isSpacer);
	CHECK_EQ(prof.slots[4].paramId, 4);
	CHECK(prof.slots[4].visible);

	// Save and reload via ProfileStore in /tmp
	std::string tmpDir = "/tmp/vcv_mcu_bridge_test_profiles";
	CHECK(ProfileStore::saveProfile(tmpDir, prof));

	ModuleProfile loaded;
	CHECK(ProfileStore::loadProfile(tmpDir, "Fundamental", "VCF", &loaded));
	CHECK_EQ(loaded.slots.size(), prof.slots.size());
	CHECK_EQ(loaded.slots[0].paramId, 1);
	CHECK_EQ(loaded.slots[0].customLabel, std::string("RESO"));
	CHECK(loaded.slots[2].isSpacer);
	CHECK_EQ(loaded.slots[2].customLabel, std::string("FILTER"));
	CHECK_EQ(loaded.slots[4].paramId, 4);
	CHECK_EQ(static_cast<int>(loaded.slots[3].buttonMode), static_cast<int>(ButtonMode::Momentary));

	// Remove spacer
	CHECK(loaded.removeSpacer(2));
	CHECK_EQ(loaded.slots.size(), size_t(4));
}

void testMcuOutboundDiffingAndEncodings() {
	McuConfig cfg;
	cfg.modelId = 0x14;
	cfg.sendColors = true;
	cfg.ringMode = VPotRingMode::Wrap;
	McuProtocol mcu(cfg);

	// Pitch bend round trip
	CHECK_EQ(McuProtocol::normalizedToPitchBend14(0.f), uint16_t(0));
	CHECK_EQ(McuProtocol::normalizedToPitchBend14(1.f), uint16_t(16383));
	CHECK(std::fabs(McuProtocol::pitchBend14ToNormalized(8192) - 0.5f) < 0.001f);

	// V-Pot relative delta decoding
	CHECK_EQ(McuProtocol::decodeVPotDelta(0x01), 1);
	CHECK_EQ(McuProtocol::decodeVPotDelta(0x05), 5);
	CHECK_EQ(McuProtocol::decodeVPotDelta(0x41), -1);
	CHECK_EQ(McuProtocol::decodeVPotDelta(0x44), -4);
	CHECK_EQ(McuProtocol::decodeVPotDelta(0x00), 0);

	// V-Pot LED ring encoding
	CHECK_EQ(McuProtocol::encodeVPotRing(0.f, VPotRingMode::Wrap, false), uint8_t(0x00));
	CHECK_EQ(McuProtocol::encodeVPotRing(0.f, VPotRingMode::Wrap, true), uint8_t(0x21));
	CHECK_EQ(McuProtocol::encodeVPotRing(1.f, VPotRingMode::Wrap, true), uint8_t(0x2B));

	// First full sync flush
	SurfaceState state;
	state.totalDevices = 2;
	state.activeDeviceIndex = 0;
	state.pageIndex = 0;
	state.totalPages = 2;
	state.canBankRight = true;
	state.canNextDevice = true;
	state.strips[0].assigned = true;
	state.strips[0].topText = "Cutoff";
	state.strips[0].bottomText = "1.24kHz";
	state.strips[0].normalizedValue = 0.5f;
	state.strips[0].color = StripColor::Cyan;

	std::vector<RawMidiMessage> sent;
	auto sendFn = [&sent](const RawMidiMessage& m) { sent.push_back(m); };

	mcu.flushOutbound(state, 1.0, sendFn);
	CHECK(!sent.empty());

	// Verify 2 LCD SysEx messages were sent (row 0 offset 0x00, row 1 offset 0x38) and 1 X-Touch color SysEx
	int lcdPackets = 0;
	int colorPackets = 0;
	for (const auto& m : sent) {
		if (m.size() >= 8 && m[0] == 0xF0 && m[5] == mcu::kSysExLcdWrite && m.back() == 0xF7) {
			++lcdPackets;
		}
		if (m.size() == 15 && m[0] == 0xF0 && m[5] == mcu::kSysExXTouchColor && m.back() == 0xF7) {
			++colorPackets;
			CHECK_EQ(m[6], uint8_t(StripColor::Cyan));
			CHECK_EQ(m[7], uint8_t(StripColor::Off));
		}
	}
	CHECK_EQ(lcdPackets, 2);
	CHECK_EQ(colorPackets, 1);
	CHECK_EQ(mcu.getLastLcdRow(0).substr(0, 7), std::string("Cutoff "));
	CHECK_EQ(mcu.getLastLcdRow(1).substr(0, 7), std::string("1.24kHz"));

	// Second flush with identical state should transmit 0 MIDI messages!
	sent.clear();
	mcu.flushOutbound(state, 1.05, sendFn);
	CHECK_EQ(sent.size(), size_t(0));

	// Changing only strip 0 bottom value should emit only a tiny incremental SysEx diff
	state.strips[0].bottomText = "2.50kHz";
	mcu.flushOutbound(state, 1.10, sendFn);
	CHECK_EQ(sent.size(), size_t(1));
	CHECK_EQ(sent[0][0], uint8_t(0xF0));
	CHECK_EQ(sent[0][5], mcu::kSysExLcdWrite);
	CHECK_EQ(sent[0][6], uint8_t(56)); // row 1, offset 0
	CHECK(sent[0].size() < 20);        // Incremental diff, NOT full 56-char row!

	// Extended independent strip metadata (SysEx 0x73) is emitted and diff-cached cleanly
	sent.clear();
	state.strips[0].fullLabel = "Pitch (v/oct)";
	state.strips[0].pureValue = "33.42";
	state.strips[0].unitText = "Hz";
	mcu.flushOutbound(state, 1.15, sendFn);
	int metaPackets = 0;
	for (const auto& m : sent) {
		if (m.size() >= 9 && m[0] == 0xF0 && m[5] == mcu::kSysExStripMeta && m.back() == 0xF7) {
			++metaPackets;
		}
	}
	CHECK_EQ(metaPackets, 8); // Initial sync emits 0x73 for all 8 strips (including empty clearing)

	// Re-flushing identical metadata emits 0 packets
	sent.clear();
	mcu.flushOutbound(state, 1.20, sendFn);
	CHECK_EQ(sent.size(), size_t(0));

	// One-shot device banner toast (SysEx 0x74) emits once per bannerSeq increment
	state.bannerSeq = 1;
	state.bannerDurationDeciSec = 9;
	state.bannerTitle = "Twist VCO";
	state.bannerSub = "DEVICE 1/2";
	mcu.flushOutbound(state, 1.25, sendFn);
	CHECK_EQ(sent.size(), size_t(1));
	CHECK_EQ(sent[0][0], uint8_t(0xF0));
	CHECK_EQ(sent[0][5], mcu::kSysExBanner);
	CHECK_EQ(sent[0][6], uint8_t(9));
	CHECK_EQ(sent[0].back(), uint8_t(0xF7));
	sent.clear();
	mcu.flushOutbound(state, 1.30, sendFn);
	CHECK_EQ(sent.size(), size_t(0));
}

void testMcuInboundAndEchoSuppression() {
	McuProtocol mcu;
	std::vector<RawMidiMessage> sent;
	auto sendFn = [&sent](const RawMidiMessage& m) { sent.push_back(m); };

	int lastAbsStrip = -1;
	float lastAbsVal = -1.f;
	int lastRelStrip = -1;
	float lastRelDelta = 0.f;
	bool lastRelFine = false;
	int pageDelta = 0;
	int devDelta = 0;
	bool toggledDevMode = false;
	int selectedStrip = -1;
	std::vector<std::pair<int, bool>> muteEvents;
	std::vector<std::pair<int, bool>> vpotPressEvents;

	SurfaceCallbacks cb;
	cb.onStripValueAbsolute = [&](int s, float v) { lastAbsStrip = s; lastAbsVal = v; };
	cb.onStripValueRelative = [&](int s, float d, bool f) { lastRelStrip = s; lastRelDelta = d; lastRelFine = f; };
	cb.onStripEncoderPress = [&](int s, bool p) { vpotPressEvents.push_back({s, p}); };
	cb.onStripToggle = [&](int s, bool p) { muteEvents.push_back({s, p}); };
	cb.onPageDelta = [&](int dp) { pageDelta += dp; };
	cb.onDeviceDelta = [&](int dd) { devDelta += dd; };
	cb.onToggleDeviceSelectMode = [&]() { toggledDevMode = !toggledDevMode; };
	cb.onStripSelect = [&](int s) { selectedStrip = s; };

	// Fader touch on strip 2 -> suppresses outbound fader feedback while held
	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteFaderTouchBase + 2), 0x7F}, 10.0, cb, sendFn);
	CHECK(mcu.isStripTouched(2));

	// Pitch bend on strip 2 (channel 2): max 14-bit value 0x7F, 0x7F -> 1.0
	mcu.handleIncomingMidi({0xE2, 0x7F, 0x7F}, 10.01, cb, sendFn);
	CHECK_EQ(lastAbsStrip, 2);
	CHECK(std::fabs(lastAbsVal - 1.0f) < 1e-5f);

	// Outbound flush while strip 2 is touched MUST NOT echo Pitch Bend on channel 2
	SurfaceState st;
	st.strips[2].assigned = true;
	st.strips[2].topText = "Drive";
	st.strips[2].bottomText = "100%";
	st.strips[2].normalizedValue = 0.8f; // even if different!
	sent.clear();
	mcu.flushOutbound(st, 10.02, sendFn);
	bool echoedFader2 = false;
	for (const auto& m : sent) {
		if (m.size() == 3 && m[0] == 0xE2) echoedFader2 = true;
	}
	CHECK(!echoedFader2);

	// Release fader touch -> after echo window, flush sends fader 2 position
	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteFaderTouchBase + 2), 0x00}, 10.05, cb, sendFn);
	CHECK(!mcu.isStripTouched(2));
	sent.clear();
	mcu.flushOutbound(st, 10.30, sendFn);
	for (const auto& m : sent) {
		if (m.size() == 3 && m[0] == 0xE2) echoedFader2 = true;
	}
	CHECK(echoedFader2);

	// V-Pot encoder coarse +2, then Shift + V-Pot fine -1
	mcu.handleIncomingMidi({0xB0, static_cast<uint8_t>(mcu::kCcVPotDeltaBase + 0), 0x02}, 11.0, cb, sendFn);
	CHECK_EQ(lastRelStrip, 0);
	CHECK(!lastRelFine);
	CHECK(lastRelDelta > 0.f);

	mcu.handleIncomingMidi({0x90, mcu::kNoteShift, 0x7F}, 11.01, cb, sendFn);
	mcu.handleIncomingMidi({0xB0, static_cast<uint8_t>(mcu::kCcVPotDeltaBase + 0), 0x41}, 11.02, cb, sendFn);
	CHECK(lastRelFine);
	CHECK(lastRelDelta < 0.f);
	mcu.handleIncomingMidi({0x90, mcu::kNoteShift, 0x00}, 11.03, cb, sendFn);

	// Navigation buttons
	mcu.handleIncomingMidi({0x90, mcu::kNoteBankRight, 0x7F}, 11.1, cb, sendFn);
	CHECK_EQ(pageDelta, 1);
	mcu.handleIncomingMidi({0x90, mcu::kNoteSendNextDev, 0x7F}, 11.2, cb, sendFn);
	CHECK_EQ(devDelta, 1);
	mcu.handleIncomingMidi({0x90, mcu::kNotePluginDevMode, 0x7F}, 11.3, cb, sendFn);
	CHECK(toggledDevMode);
	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteSelectBase + 3), 0x7F}, 11.4, cb, sendFn);
	CHECK_EQ(selectedStrip, 3);

	// Momentary press + release forwarding for Mute (0x10+i) and V-Pot press (0x20+i)
	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteMuteBase + 1), 0x7F}, 11.5, cb, sendFn);
	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteMuteBase + 1), 0x00}, 11.6, cb, sendFn);
	CHECK_EQ(muteEvents.size(), size_t(2));
	CHECK_EQ(muteEvents[0].first, 1);
	CHECK(muteEvents[0].second);
	CHECK_EQ(muteEvents[1].first, 1);
	CHECK(!muteEvents[1].second);

	mcu.handleIncomingMidi({0x90, static_cast<uint8_t>(mcu::kNoteVPotPressBase + 4), 0x7F}, 11.7, cb, sendFn);
	mcu.handleIncomingMidi({0x80, static_cast<uint8_t>(mcu::kNoteVPotPressBase + 4), 0x00}, 11.8, cb, sendFn);
	CHECK_EQ(vpotPressEvents.size(), size_t(2));
	CHECK_EQ(vpotPressEvents[0].first, 4);
	CHECK(vpotPressEvents[0].second);
	CHECK_EQ(vpotPressEvents[1].first, 4);
	CHECK(!vpotPressEvents[1].second);

	// MCU Device Query handshake responds with Host Reply (cmd 0x01)
	sent.clear();
	mcu.handleIncomingMidi({0xF0, 0x00, 0x00, 0x66, 0x14, 0x00, 0xF7}, 12.0, cb, sendFn);
	CHECK_EQ(sent.size(), size_t(1));
	CHECK_EQ(sent[0][0], uint8_t(0xF0));
	CHECK_EQ(sent[0][5], mcu::kSysExHostReply);
	CHECK_EQ(sent[0].back(), uint8_t(0xF7));
}

} // namespace

int main() {
	testAsciiAndAbbreviations();
	testModuleProfileOperationsAndPersistence();
	testMcuOutboundDiffingAndEncodings();
	testMcuInboundAndEchoSuppression();

	std::cout << "MCU Bridge unit tests: " << gPassed << " passed, " << gFailed << " failed.\n";
	return gFailed == 0 ? 0 : 1;
}

#pragma once

#include <jansson.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mcubridge {

struct DiscoveredParam {
	int paramId = -1;
	std::string name;
	bool isDiscrete = false;

	DiscoveredParam() = default;
	DiscoveredParam(int id, const std::string& n, bool disc)
		: paramId(id), name(n), isDiscrete(disc) {}
};

enum class ButtonMode : uint8_t {
	Auto = 0,       // Inspect Rack Switch::momentary (or configButton signature)
	Momentary = 1,  // Hold high on press, return to min on release
	Toggle = 2      // Latch / cycle on press
};

struct ParamSlot {
	int paramId = -1;          // -1 when isSpacer is true
	bool visible = true;
	std::string customLabel;   // Empty means auto-abbreviate live ParamQuantity::getLabel()
	bool isSpacer = false;
	ButtonMode buttonMode = ButtonMode::Auto;
};

/**
 * Converts UTF-8 text into strictly 7-bit printable ASCII (0x20..0x7E) safe for MCU SysEx.
 * Common audio/synth symbols (micro, ohm, degree, infinity, plus-minus, dashes) are transliterated.
 */
std::string toAscii7(const std::string& utf8);

/**
 * Smartly abbreviates a parameter or module label to fit within `maxLen` characters
 * (default 7 for MCU scribble strips).
 */
std::string abbreviateLabel(const std::string& raw, size_t maxLen = 7);

/**
 * Splits a parameter display value and raw unit into independent clean 7-bit ASCII strings:
 * - If `rawUnit` is non-empty, uses it directly as the unit (trimmed).
 * - If `rawUnit` is empty, detects an embedded trailing unit in `displayValue`
 *   (e.g. "33.42 Hz (~C1)" -> value "33.42", unit "Hz"; "62.5%" -> "62.5", "%").
 * - Leaves non-numeric switch labels ("LP24", "Sine") and ratios ("1/16", "2:1") intact.
 */
void splitDisplayValueAndUnit(
	const std::string& displayValue,
	const std::string& rawUnit,
	std::string* outValue,
	std::string* outUnit);

/**
 * Formats a parameter display value and unit into at most `maxLen` 7-bit ASCII characters,
 * preserving the unit when possible by compacting spaces and trimming excess decimals.
 */
std::string formatStripValue(const std::string& displayValue, const std::string& unit, size_t maxLen = 7);

/**
 * Pads with trailing spaces or truncates to exact width in 7-bit ASCII.
 */
std::string padOrTrimAscii(const std::string& text, size_t width = 7);

struct ModuleProfile {
	std::string pluginSlug;
	std::string modelSlug;
	std::string displayName;
	std::vector<ParamSlot> slots;

	/**
	 * Reconciles this profile against the live list of parameters exposed by a module:
	 * - Preserves existing slot order, visibility, custom labels, and spacers.
	 * - Removes any paramIds no longer exposed by the module.
	 * - Appends any newly discovered paramIds (visible by default).
	 * Returns true if `slots` changed.
	 */
	bool syncWithDiscoveredParams(const std::vector<DiscoveredParam>& params);

	/** Returns indices into `slots` for all visible slots (including visible spacers). */
	std::vector<size_t> getVisibleSlotIndices() const;

	bool moveSlot(size_t index, int delta);
	bool setSlotVisible(size_t index, bool visible);
	bool insertSpacer(size_t index);
	bool removeSpacer(size_t index);
	bool setCustomLabel(size_t index, const std::string& label);
	bool setButtonMode(size_t index, ButtonMode mode);
	void resetToDefaults(const std::vector<DiscoveredParam>& params);

	json_t* toJson() const;
	bool fromJson(json_t* rootJ);
};

namespace ProfileStore {

std::string sanitizeSlug(const std::string& slug);
std::string getProfilePath(const std::string& baseDir, const std::string& pluginSlug, const std::string& modelSlug);
bool saveProfile(const std::string& baseDir, const ModuleProfile& profile);
bool loadProfile(const std::string& baseDir, const std::string& pluginSlug, const std::string& modelSlug, ModuleProfile* outProfile);

} // namespace ProfileStore

} // namespace mcubridge

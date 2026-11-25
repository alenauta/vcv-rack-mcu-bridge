#include "ModuleProfile.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace mcubridge {

namespace {

bool createDirsRecursive(const std::string& dirPath) {
	if (dirPath.empty())
		return false;

	std::string current;
	size_t start = 0;
	if (dirPath[0] == '/') {
		current = "/";
		start = 1;
	}

	while (start <= dirPath.size()) {
		size_t slash = dirPath.find_first_of("/\\", start);
		std::string part = (slash == std::string::npos)
			? dirPath.substr(start)
			: dirPath.substr(start, slash - start);
		if (!part.empty()) {
			if (!current.empty() && current.back() != '/' && current.back() != '\\') {
				current.push_back('/');
			}
			current += part;
#ifdef _WIN32
			_mkdir(current.c_str());
#else
			mkdir(current.c_str(), 0755);
#endif
		}
		if (slash == std::string::npos)
			break;
		start = slash + 1;
	}
	return true;
}

std::string parentDir(const std::string& filePath) {
	size_t pos = filePath.find_last_of("/\\");
	if (pos == std::string::npos)
		return "";
	return filePath.substr(0, pos);
}

std::string trimAndCollapseSpaces(const std::string& s) {
	std::string out;
	out.reserve(s.size());
	bool prevSpace = true;
	for (char c : s) {
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			if (!prevSpace) {
				out.push_back(' ');
				prevSpace = true;
			}
		} else {
			out.push_back(c);
			prevSpace = false;
		}
	}
	if (!out.empty() && out.back() == ' ') {
		out.pop_back();
	}
	return out;
}

std::string toLowerCopy(const std::string& s) {
	std::string out = s;
	for (char& c : out) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return out;
}

bool isVowel(char c) {
	char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return l == 'a' || l == 'e' || l == 'i' || l == 'o' || l == 'u';
}

std::string applySynthAbbrev(const std::string& word) {
	static const std::map<std::string, std::string> kTable = {
		{"frequency", "Freq"},
		{"resonance", "Res"},
		{"attenuverter", "Attn"},
		{"attenuator", "Attn"},
		{"modulation", "Mod"},
		{"oscillator", "Osc"},
		{"envelope", "Env"},
		{"amplitude", "Amp"},
		{"feedback", "Fdbk"},
		{"volume", "Vol"},
		{"level", "Lvl"},
		{"cutoff", "Cut"},
		{"attack", "Atk"},
		{"decay", "Dec"},
		{"sustain", "Sus"},
		{"release", "Rel"},
		{"detune", "Det"},
		{"waveform", "Wave"},
		{"width", "Wdth"},
		{"pulse", "Pls"},
		{"pitch", "Ptch"},
		{"filter", "Flt"},
		{"output", "Out"},
		{"input", "In"},
		{"balance", "Bal"},
		{"spread", "Sprd"},
		{"chorus", "Chor"},
		{"reverb", "Rev"},
		{"delay", "Dly"},
		{"threshold", "Thrs"},
		{"ratio", "Rat"},
		{"amount", "Amt"},
		{"depth", "Dpth"},
		{"speed", "Spd"},
		{"phase", "Phs"},
		{"shape", "Shp"},
		{"drive", "Drv"},
		{"coarse", "Crs"},
		{"octave", "Oct"},
		{"channel", "Ch"},
		{"trigger", "Trig"},
		{"velocity", "Vel"},
		{"quantize", "Qnt"},
		{"panning", "Pan"},
		{"stereo", "St"},
		{"bypass", "Byp"},
		{"invert", "Inv"},
		{"offset", "Offs"},
		{"smooth", "Smth"},
		{"symmetry", "Sym"},
		{"harmonics", "Harm"},
		{"timbre", "Tmbr"},
		{"morph", "Mrph"},
		{"texture", "Txtr"},
		{"density", "Dens"},
		{"position", "Pos"},
		{"diffusion", "Diff"},
		{"damping", "Damp"},
		{"brightness", "Brt"},
		{"character", "Char"},
		{"saturation", "Sat"},
		{"distortion", "Dist"}
	};

	std::string lower = toLowerCopy(word);
	auto it = kTable.find(lower);
	if (it != kTable.end()) {
		return it->second;
	}
	return word;
}

std::vector<std::string> splitWords(const std::string& s) {
	std::vector<std::string> words;
	std::string cur;
	for (char c : s) {
		if (c == ' ' || c == '_' || c == '-' || c == '/') {
			if (!cur.empty()) {
				words.push_back(cur);
				cur.clear();
			}
		} else {
			cur.push_back(c);
		}
	}
	if (!cur.empty()) {
		words.push_back(cur);
	}
	return words;
}

std::string joinWords(const std::vector<std::string>& words, const std::string& sep) {
	std::string out;
	for (size_t i = 0; i < words.size(); ++i) {
		if (i > 0)
			out += sep;
		out += words[i];
	}
	return out;
}

} // namespace

std::string toAscii7(const std::string& utf8) {
	std::string out;
	out.reserve(utf8.size());

	for (size_t i = 0; i < utf8.size();) {
		unsigned char c = static_cast<unsigned char>(utf8[i]);
		if (c >= 0x20 && c <= 0x7E) {
			out.push_back(static_cast<char>(c));
			++i;
			continue;
		}
		if (c < 0x20) {
			if (c == '\t' || c == '\n' || c == '\r')
				out.push_back(' ');
			++i;
			continue;
		}

		// Handle common 2-byte and 3-byte UTF-8 audio symbols
		if (c == 0xC2 && i + 1 < utf8.size()) {
			unsigned char c1 = static_cast<unsigned char>(utf8[i + 1]);
			if (c1 == 0xB0) { out += "d"; i += 2; continue; }      // degree °
			if (c1 == 0xB1) { out += "+-"; i += 2; continue; }     // plus-minus ±
			if (c1 == 0xB5) { out += "u"; i += 2; continue; }      // micro µ
			if (c1 == 0xA0) { out += " "; i += 2; continue; }      // NBSP
		}
		if (c == 0xC3 && i + 1 < utf8.size()) {
			unsigned char c1 = static_cast<unsigned char>(utf8[i + 1]);
			if (c1 == 0x97) { out += "x"; i += 2; continue; }      // ×
			if (c1 == 0xB7) { out += "/"; i += 2; continue; }      // ÷
		}
		if (c == 0xCE && i + 1 < utf8.size()) {
			unsigned char c1 = static_cast<unsigned char>(utf8[i + 1]);
			if (c1 == 0xA9) { out += "R"; i += 2; continue; }      // Ω
			if (c1 == 0xBC) { out += "u"; i += 2; continue; }      // μ
		}
		if (c == 0xE2 && i + 2 < utf8.size()) {
			unsigned char c1 = static_cast<unsigned char>(utf8[i + 1]);
			unsigned char c2 = static_cast<unsigned char>(utf8[i + 2]);
			if (c1 == 0x88 && c2 == 0x9E) { out += "inf"; i += 3; continue; } // ∞
			if (c1 == 0x88 && c2 == 0x92) { out += "-"; i += 3; continue; }   // minus −
			if (c1 == 0x80 && (c2 == 0x93 || c2 == 0x94)) { out += "-"; i += 3; continue; } // – —
			if (c1 == 0x80 && (c2 == 0x98 || c2 == 0x99)) { out += "'"; i += 3; continue; } // ‘ ’
			if (c1 == 0x80 && (c2 == 0x9C || c2 == 0x9D)) { out += "\""; i += 3; continue; } // “ ”
		}

		// Skip remaining bytes of unknown UTF-8 sequence
		size_t seqLen = 1;
		if ((c & 0xE0) == 0xC0) seqLen = 2;
		else if ((c & 0xF0) == 0xE0) seqLen = 3;
		else if ((c & 0xF8) == 0xF0) seqLen = 4;
		i += std::min(seqLen, utf8.size() - i);
	}
	return out;
}

std::string abbreviateLabel(const std::string& raw, size_t maxLen) {
	if (maxLen == 0)
		return "";

	std::string clean = trimAndCollapseSpaces(toAscii7(raw));
	if (clean.size() <= maxLen)
		return clean;

	std::vector<std::string> words = splitWords(clean);
	if (words.empty())
		return clean.substr(0, maxLen);

	// Step 1: Apply standard synth vocabulary abbreviations
	for (std::string& w : words) {
		w = applySynthAbbrev(w);
	}
	std::string candidate = joinWords(words, " ");
	if (candidate.size() <= maxLen)
		return candidate;

	// Step 2: Try joining without spaces (capitalizing word starts if lowercase)
	std::vector<std::string> compactWords = words;
	for (size_t i = 1; i < compactWords.size(); ++i) {
		if (!compactWords[i].empty()) {
			compactWords[i][0] = static_cast<char>(std::toupper(static_cast<unsigned char>(compactWords[i][0])));
		}
	}
	candidate = joinWords(compactWords, "");
	if (candidate.size() <= maxLen)
		return candidate;

	// Step 3: Strip internal vowels from words > 2 chars (keep first char and digits)
	for (std::string& w : compactWords) {
		if (w.size() <= 2)
			continue;
		std::string stripped;
		stripped.push_back(w[0]);
		for (size_t i = 1; i < w.size(); ++i) {
			if (!isVowel(w[i])) {
				stripped.push_back(w[i]);
			}
		}
		if (!stripped.empty())
			w = stripped;
	}
	candidate = joinWords(compactWords, "");
	if (candidate.size() <= maxLen)
		return candidate;

	// Step 4: Preserve short trailing numeric/tag suffix (e.g. "1", "CV", "L", "R") when truncating
	if (compactWords.size() >= 2 && compactWords.back().size() <= 2 && maxLen >= 4) {
		const std::string& tail = compactWords.back();
		std::string head;
		for (size_t i = 0; i + 1 < compactWords.size(); ++i) {
			head += compactWords[i];
		}
		size_t headBudget = maxLen - tail.size();
		if (head.size() > headBudget) {
			head = head.substr(0, headBudget);
		}
		return head + tail;
	}

	return candidate.substr(0, maxLen);
}

void splitDisplayValueAndUnit(
	const std::string& displayValue,
	const std::string& rawUnit,
	std::string* outValue,
	std::string* outUnit) {
	std::string val = trimAndCollapseSpaces(toAscii7(displayValue));
	std::string unit = trimAndCollapseSpaces(toAscii7(rawUnit));

	if (!unit.empty()) {
		// Strip trailing parenthetical note from numeric displayValue if present (e.g. "33.42 (~C1)")
		size_t paren = val.find(" (");
		if (paren != std::string::npos && paren > 0) {
			val = trimAndCollapseSpaces(val.substr(0, paren));
		}
		if (outValue) *outValue = val;
		if (outUnit) *outUnit = unit;
		return;
	}

	// Empty rawUnit: check whether displayValue has an embedded numeric prefix + unit (e.g. "33.42 Hz (~C1)")
	size_t p = 0;
	if (p < val.size() && (val[p] == '+' || val[p] == '-')) {
		++p;
	}

	bool hasNumeric = false;
	if (p + 3 <= val.size() &&
		std::tolower(static_cast<unsigned char>(val[p])) == 'i' &&
		std::tolower(static_cast<unsigned char>(val[p + 1])) == 'n' &&
		std::tolower(static_cast<unsigned char>(val[p + 2])) == 'f') {
		p += 3;
		hasNumeric = true;
	} else {
		bool sawDigit = false;
		while (p < val.size() && std::isdigit(static_cast<unsigned char>(val[p]))) {
			sawDigit = true;
			++p;
		}
		if (p < val.size() && val[p] == '.') {
			++p;
			while (p < val.size() && std::isdigit(static_cast<unsigned char>(val[p]))) {
				sawDigit = true;
				++p;
			}
		}
		// Keep scientific notation exponent attached to numeric prefix (e.g. 1.2e-3)
		if (sawDigit && p < val.size() && (val[p] == 'e' || val[p] == 'E')) {
			size_t ep = p + 1;
			if (ep < val.size() && (val[ep] == '+' || val[ep] == '-'))
				++ep;
			size_t dStart = ep;
			while (ep < val.size() && std::isdigit(static_cast<unsigned char>(val[ep])))
				++ep;
			if (ep > dStart) {
				p = ep;
			}
		}
		hasNumeric = sawDigit;
	}

	if (!hasNumeric || p >= val.size()) {
		if (outValue) *outValue = val;
		if (outUnit) outUnit->clear();
		return;
	}

	size_t uStart = p;
	while (uStart < val.size() && val[uStart] == ' ')
		++uStart;

	if (uStart >= val.size()) {
		if (outValue) *outValue = val.substr(0, p);
		if (outUnit) outUnit->clear();
		return;
	}

	char u0 = val[uStart];
	bool validUnitStart = (u0 == '%') || std::isalpha(static_cast<unsigned char>(u0));
	if (!validUnitStart) {
		// Fractions/ratios like "1/16" or "2:1" stay intact with no unit
		if (outValue) *outValue = val;
		if (outUnit) outUnit->clear();
		return;
	}

	// Extract first unit token (stop before parenthetical hint like " (~C1)")
	size_t uEnd = val.find(" (", uStart);
	std::string extractedUnit = (uEnd == std::string::npos)
		? trimAndCollapseSpaces(val.substr(uStart))
		: trimAndCollapseSpaces(val.substr(uStart, uEnd - uStart));

	if (outValue) *outValue = trimAndCollapseSpaces(val.substr(0, p));
	if (outUnit) *outUnit = extractedUnit;
}

std::string formatStripValue(const std::string& displayValue, const std::string& unit, size_t maxLen) {
	if (maxLen == 0)
		return "";

	std::string val;
	std::string u;
	splitDisplayValueAndUnit(displayValue, unit, &val, &u);

	std::string combined = val;
	if (!u.empty()) {
		bool unitStartsWithSymbol = (u[0] == '%' || u[0] == 'd' || u[0] == 's' || u[0] == 'V');
		if (!unitStartsWithSymbol && !val.empty() && val.size() + 1 + u.size() <= maxLen) {
			combined = val + " " + u;
		} else {
			combined = val + u;
		}
	}

	if (combined.size() <= maxLen)
		return combined;

	// Prioritize preserving the full unit by trimming excess decimals from the numeric value
	if (!u.empty() && u.size() < maxLen) {
		size_t budget = maxLen - u.size();
		size_t dotPos = val.find('.');
		if (dotPos != std::string::npos && dotPos <= budget) {
			std::string trimmedVal = val.substr(0, budget);
			while (!trimmedVal.empty() && trimmedVal.back() == '.') {
				trimmedVal.pop_back();
			}
			std::string attempt = trimmedVal + u;
			if (attempt.size() <= maxLen)
				return attempt;
		}
	}

	// If no unit (e.g. a switch label like "Lowpass"), use smart label abbreviation
	if (u.empty()) {
		return abbreviateLabel(val, maxLen);
	}

	return combined.substr(0, maxLen);
}

std::string padOrTrimAscii(const std::string& text, size_t width) {
	std::string clean = toAscii7(text);
	if (clean.size() > width) {
		return clean.substr(0, width);
	}
	if (clean.size() < width) {
		clean.append(width - clean.size(), ' ');
	}
	return clean;
}

bool ModuleProfile::syncWithDiscoveredParams(const std::vector<DiscoveredParam>& params) {
	std::set<int> validIds;
	for (const DiscoveredParam& p : params) {
		validIds.insert(p.paramId);
	}

	bool changed = false;

	// Remove non-spacer slots whose paramId is no longer exposed
	std::vector<ParamSlot> kept;
	kept.reserve(slots.size() + params.size());
	std::set<int> seenIds;

	for (const ParamSlot& slot : slots) {
		if (slot.isSpacer) {
			kept.push_back(slot);
			continue;
		}
		if (validIds.count(slot.paramId) && !seenIds.count(slot.paramId)) {
			kept.push_back(slot);
			seenIds.insert(slot.paramId);
		} else {
			changed = true;
		}
	}

	// Append any newly discovered params in module-exposed order
	for (const DiscoveredParam& p : params) {
		if (!seenIds.count(p.paramId)) {
			ParamSlot slot;
			slot.paramId = p.paramId;
			slot.visible = true;
			slot.isSpacer = false;
			kept.push_back(slot);
			seenIds.insert(p.paramId);
			changed = true;
		}
	}

	if (changed) {
		slots = std::move(kept);
	}
	return changed;
}

std::vector<size_t> ModuleProfile::getVisibleSlotIndices() const {
	std::vector<size_t> indices;
	indices.reserve(slots.size());
	for (size_t i = 0; i < slots.size(); ++i) {
		if (slots[i].visible) {
			indices.push_back(i);
		}
	}
	return indices;
}

bool ModuleProfile::moveSlot(size_t index, int delta) {
	if (index >= slots.size() || delta == 0)
		return false;
	int target = static_cast<int>(index) + delta;
	if (target < 0 || target >= static_cast<int>(slots.size()))
		return false;
	std::swap(slots[index], slots[static_cast<size_t>(target)]);
	return true;
}

bool ModuleProfile::setSlotVisible(size_t index, bool visible) {
	if (index >= slots.size())
		return false;
	if (slots[index].visible == visible)
		return false;
	slots[index].visible = visible;
	return true;
}

bool ModuleProfile::insertSpacer(size_t index) {
	if (index > slots.size())
		index = slots.size();
	ParamSlot spacer;
	spacer.paramId = -1;
	spacer.visible = true;
	spacer.isSpacer = true;
	slots.insert(slots.begin() + static_cast<std::ptrdiff_t>(index), spacer);
	return true;
}

bool ModuleProfile::removeSpacer(size_t index) {
	if (index >= slots.size() || !slots[index].isSpacer)
		return false;
	slots.erase(slots.begin() + static_cast<std::ptrdiff_t>(index));
	return true;
}

bool ModuleProfile::setCustomLabel(size_t index, const std::string& label) {
	if (index >= slots.size())
		return false;
	std::string clean = trimAndCollapseSpaces(toAscii7(label));
	if (slots[index].customLabel == clean)
		return false;
	slots[index].customLabel = clean;
	return true;
}

bool ModuleProfile::setButtonMode(size_t index, ButtonMode mode) {
	if (index >= slots.size())
		return false;
	if (slots[index].buttonMode == mode)
		return false;
	slots[index].buttonMode = mode;
	return true;
}

void ModuleProfile::resetToDefaults(const std::vector<DiscoveredParam>& params) {
	slots.clear();
	slots.reserve(params.size());
	for (const DiscoveredParam& p : params) {
		ParamSlot slot;
		slot.paramId = p.paramId;
		slot.visible = true;
		slot.isSpacer = false;
		slots.push_back(slot);
	}
}

json_t* ModuleProfile::toJson() const {
	json_t* rootJ = json_object();
	json_object_set_new(rootJ, "schemaVersion", json_integer(1));
	json_object_set_new(rootJ, "pluginSlug", json_string(pluginSlug.c_str()));
	json_object_set_new(rootJ, "modelSlug", json_string(modelSlug.c_str()));
	if (!displayName.empty()) {
		json_object_set_new(rootJ, "displayName", json_string(displayName.c_str()));
	}

	json_t* slotsJ = json_array();
	for (const ParamSlot& slot : slots) {
		json_t* slotJ = json_object();
		json_object_set_new(slotJ, "paramId", json_integer(slot.paramId));
		json_object_set_new(slotJ, "visible", json_boolean(slot.visible));
		json_object_set_new(slotJ, "isSpacer", json_boolean(slot.isSpacer));
		if (!slot.customLabel.empty()) {
			json_object_set_new(slotJ, "customLabel", json_string(slot.customLabel.c_str()));
		}
		if (slot.buttonMode == ButtonMode::Momentary) {
			json_object_set_new(slotJ, "buttonMode", json_string("momentary"));
		} else if (slot.buttonMode == ButtonMode::Toggle) {
			json_object_set_new(slotJ, "buttonMode", json_string("toggle"));
		}
		json_array_append_new(slotsJ, slotJ);
	}
	json_object_set_new(rootJ, "slots", slotsJ);
	return rootJ;
}

bool ModuleProfile::fromJson(json_t* rootJ) {
	if (!rootJ || !json_is_object(rootJ))
		return false;

	json_t* pluginJ = json_object_get(rootJ, "pluginSlug");
	if (pluginJ && json_is_string(pluginJ))
		pluginSlug = json_string_value(pluginJ);

	json_t* modelJ = json_object_get(rootJ, "modelSlug");
	if (modelJ && json_is_string(modelJ))
		modelSlug = json_string_value(modelJ);

	json_t* nameJ = json_object_get(rootJ, "displayName");
	if (nameJ && json_is_string(nameJ))
		displayName = json_string_value(nameJ);

	json_t* slotsJ = json_object_get(rootJ, "slots");
	if (!slotsJ || !json_is_array(slotsJ))
		return false;

	std::vector<ParamSlot> parsed;
	size_t count = json_array_size(slotsJ);
	parsed.reserve(count);

	for (size_t i = 0; i < count; ++i) {
		json_t* slotJ = json_array_get(slotsJ, i);
		if (!slotJ || !json_is_object(slotJ))
			continue;

		ParamSlot slot;
		json_t* paramIdJ = json_object_get(slotJ, "paramId");
		if (paramIdJ && json_is_integer(paramIdJ))
			slot.paramId = static_cast<int>(json_integer_value(paramIdJ));

		json_t* visibleJ = json_object_get(slotJ, "visible");
		if (visibleJ && json_is_boolean(visibleJ))
			slot.visible = json_boolean_value(visibleJ);

		json_t* spacerJ = json_object_get(slotJ, "isSpacer");
		if (spacerJ && json_is_boolean(spacerJ))
			slot.isSpacer = json_boolean_value(spacerJ);

		json_t* labelJ = json_object_get(slotJ, "customLabel");
		if (labelJ && json_is_string(labelJ))
			slot.customLabel = toAscii7(json_string_value(labelJ));

		json_t* btnModeJ = json_object_get(slotJ, "buttonMode");
		if (btnModeJ && json_is_string(btnModeJ)) {
			std::string m = toLowerCopy(json_string_value(btnModeJ));
			if (m == "momentary")
				slot.buttonMode = ButtonMode::Momentary;
			else if (m == "toggle")
				slot.buttonMode = ButtonMode::Toggle;
			else
				slot.buttonMode = ButtonMode::Auto;
		}

		if (slot.isSpacer) {
			slot.paramId = -1;
		}
		parsed.push_back(slot);
	}

	slots = std::move(parsed);
	return true;
}

namespace ProfileStore {

std::string sanitizeSlug(const std::string& slug) {
	std::string out;
	out.reserve(slug.size());
	for (char c : slug) {
		unsigned char uc = static_cast<unsigned char>(c);
		if (std::isalnum(uc) || c == '-' || c == '_' || c == '.') {
			out.push_back(c);
		} else {
			out.push_back('_');
		}
	}
	if (out.empty() || out == "." || out == "..") {
		return "_unknown";
	}
	return out;
}

std::string getProfilePath(const std::string& baseDir, const std::string& pluginSlug, const std::string& modelSlug) {
	std::string dir = baseDir;
	if (!dir.empty() && dir.back() != '/' && dir.back() != '\\') {
		dir.push_back('/');
	}
	return dir + "profiles/" + sanitizeSlug(pluginSlug) + "/" + sanitizeSlug(modelSlug) + ".json";
}

bool saveProfile(const std::string& baseDir, const ModuleProfile& profile) {
	if (baseDir.empty() || profile.pluginSlug.empty() || profile.modelSlug.empty())
		return false;

	std::string path = getProfilePath(baseDir, profile.pluginSlug, profile.modelSlug);
	std::string dir = parentDir(path);
	if (!createDirsRecursive(dir))
		return false;

	json_t* rootJ = profile.toJson();
	if (!rootJ)
		return false;

	std::string tmpPath = path + ".tmp";
	int rc = json_dump_file(rootJ, tmpPath.c_str(), JSON_INDENT(2) | JSON_REAL_PRECISION(9));
	json_decref(rootJ);
	if (rc != 0) {
		std::remove(tmpPath.c_str());
		return false;
	}

	// Replace target atomically (remove first for Windows compatibility)
#ifdef _WIN32
	std::remove(path.c_str());
#endif
	if (std::rename(tmpPath.c_str(), path.c_str()) != 0) {
		std::remove(tmpPath.c_str());
		return false;
	}
	return true;
}

bool loadProfile(const std::string& baseDir, const std::string& pluginSlug, const std::string& modelSlug, ModuleProfile* outProfile) {
	if (!outProfile || baseDir.empty() || pluginSlug.empty() || modelSlug.empty())
		return false;

	std::string path = getProfilePath(baseDir, pluginSlug, modelSlug);
	json_error_t err;
	json_t* rootJ = json_load_file(path.c_str(), 0, &err);
	if (!rootJ)
		return false;

	ModuleProfile parsed;
	bool ok = parsed.fromJson(rootJ);
	json_decref(rootJ);
	if (!ok)
		return false;

	parsed.pluginSlug = pluginSlug;
	parsed.modelSlug = modelSlug;
	*outProfile = std::move(parsed);
	return true;
}

} // namespace ProfileStore

} // namespace mcubridge

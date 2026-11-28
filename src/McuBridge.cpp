#include "plugin.hpp"
#include "McuProtocol.hpp"
#include "ModuleProfile.hpp"
#include "SurfaceProtocol.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace mcubridge;

namespace {

std::string getProfileBaseDir() {
	return asset::user("McuBridge");
}

std::string getModuleDisplayName(engine::Module* m) {
	if (!m)
		return "(None)";
	if (m->model) {
		std::string full = m->model->getFullName();
		if (!full.empty())
			return full;
		if (!m->model->name.empty())
			return m->model->name;
		if (!m->model->slug.empty())
			return m->model->slug;
	}
	return "Module #" + std::to_string(m->id);
}

std::string getModulePluginSlug(engine::Module* m) {
	if (m && m->model && m->model->plugin && !m->model->plugin->slug.empty()) {
		return m->model->plugin->slug;
	}
	return "UnknownPlugin";
}

std::string getModuleModelSlug(engine::Module* m) {
	if (m && m->model && !m->model->slug.empty()) {
		return m->model->slug;
	}
	return "UnknownModel";
}

bool isDiscreteParam(engine::ParamQuantity* pq) {
	if (!pq)
		return false;
	if (dynamic_cast<engine::SwitchQuantity*>(pq) != nullptr)
		return true;
	// Only treat narrow snapped params (<= 16 discrete steps) as switches;
	// wide stepped knobs like BPM (30..300) remain continuous controls.
	return pq->snapEnabled && pq->isBounded() && pq->getRange() <= 16.f;
}

bool isMomentaryParam(int64_t moduleId, int paramId, engine::ParamQuantity* pq, ButtonMode overrideMode) {
	if (overrideMode == ButtonMode::Momentary)
		return true;
	if (overrideMode == ButtonMode::Toggle)
		return false;

	// Auto-detect from Rack's actual UI Switch widget (`Switch::momentary`)
	if (APP && APP->scene && APP->scene->rack) {
		if (app::ModuleWidget* mw = APP->scene->rack->getModule(moduleId)) {
			if (app::ParamWidget* pw = mw->getParam(paramId)) {
				if (app::Switch* sw = dynamic_cast<app::Switch*>(pw)) {
					return sw->momentary;
				}
			}
		}
	}

	// Fallback heuristic matching Module::configButton() when custom widget does not inherit app::Switch
	if (auto* sq = dynamic_cast<engine::SwitchQuantity*>(pq)) {
		if (sq->labels.empty() && !sq->randomizeEnabled &&
			std::fabs(sq->getMinValue() - 0.f) < 1e-4f &&
			std::fabs(sq->getMaxValue() - 1.f) < 1e-4f) {
			return true;
		}
	}
	return false;
}

std::vector<DiscoveredParam> discoverModuleParams(engine::Module* target) {
	std::vector<DiscoveredParam> result;
	if (!target)
		return result;

	result.reserve(target->paramQuantities.size());
	for (size_t i = 0; i < target->paramQuantities.size(); ++i) {
		engine::ParamQuantity* pq = target->paramQuantities[i];
		if (!pq)
			continue;
		DiscoveredParam dp;
		dp.paramId = static_cast<int>(i);
		dp.name = pq->getLabel();
		if (dp.name.empty()) {
			dp.name = "Param " + std::to_string(i + 1);
		}
		dp.isDiscrete = isDiscreteParam(pq);
		result.push_back(dp);
	}
	return result;
}

} // namespace

enum class ThemeMode : int {
	Auto = 0,   // Follow VCV Rack global settings::preferDarkPanels
	Dark = 1,
	Light = 2
};

enum class FocusMode : int {
	Off = 0,          // Never move rack viewport
	IfOffscreen = 1,  // Smoothly pan only when newly selected module is outside viewport
	AlwaysCenter = 2  // Always smoothly center newly selected module
};

enum class PickMode : int {
	None = 0,
	Single = 1,  // Normal click on '+': add one module and exit pick mode
	Multi = 2    // Shift+click on '+' or context menu: click multiple modules to add them
};

struct AssociatedDevice {
	int64_t moduleId = -1;
	bool autoAdjacent = false;
	ModuleProfile profile;
	int slotOffset = 0;
};

struct McuBridge : engine::Module {
	midi::InputQueue midiInput;
	midi::Output midiOutput;

	std::unique_ptr<McuProtocol> mcuProtocol;
	SurfaceProtocol* protocol = nullptr;

	std::vector<AssociatedDevice> devices;
	int activeDeviceIdx = -1;
	bool autoDetectAdjacent = true;
	bool autoSaveProfiles = true;
	bool showDeviceBannerOnSelect = true;
	bool showParamIndicators = true;
	bool highlightControlledModule = true;
	FocusMode focusMode = FocusMode::IfOffscreen;
	ThemeMode themeMode = ThemeMode::Auto;
	bool deviceSelectMode = false;
	int deviceSelectPage = 0;
	int selectedStrip = -1;
	PickMode pickMode = PickMode::None;

	bool isPicking() const {
		return pickMode != PickMode::None;
	}
	bool isMultiPicking() const {
		return pickMode == PickMode::Multi;
	}

	// Monotonic counter + timestamp bumped on device switches (drives highlight pulse & viewport focus)
	uint64_t deviceSwitchSeq = 0;
	bool forceFocusNextSwitch = false;
	double lastDeviceSwitchTime = -1000.0;

	// Temporary hardware banner toast state (e.g. device name on switch)
	uint64_t bannerSeq = 0;
	uint8_t bannerDurationDeciSec = 9;
	std::string bannerTitle;
	std::string bannerSub;

	// Used during native Preset Open / Paste across patches when saved moduleIds do not exist in this rack
	std::vector<AssociatedDevice> preservedDevicesOnPresetLoad;
	std::vector<ModuleProfile> pendingPresetProfiles;

	engine::ParamHandle paramHandles[kStripCount];
	SurfaceState lastSurfaceState;
	uint64_t uiVersion = 1;

	bool immediateFlushNeeded = true;
	double lastFlushTime = -1000.0;
	double lastAdjacentCheckTime = -1000.0;
	int deferredInitFrames = 0;

	// Fractional accumulator for smooth relative stepping of discrete switches
	float discreteAccum[kStripCount] = {};

	// Tracks momentary buttons held by hardware so fast taps always emit a clean >= 40ms pulse
	// and holding a button holds it down until hardware release.
	struct HeldMomentary {
		bool active = false;
		bool releasePending = false;
		int64_t moduleId = -1;
		int paramId = -1;
		double pressTime = 0.0;
	};
	HeldMomentary heldMomentary[kStripCount];
	static constexpr double kMinMomentaryPulseSeconds = 0.04;

	bool isDarkTheme() const {
		if (themeMode == ThemeMode::Dark)
			return true;
		if (themeMode == ThemeMode::Light)
			return false;
		return settings::preferDarkPanels;
	}

	void notifyDeviceSwitched(bool forceFocus = false) {
		lastDeviceSwitchTime = system::getTime();
		if (forceFocus) {
			forceFocusNextSwitch = true;
		}
		++deviceSwitchSeq;
	}

	void triggerDeviceBanner() {
		if (!showDeviceBannerOnSelect)
			return;
		const AssociatedDevice* dev = getActiveDevice();
		if (!dev)
			return;
		std::string name = dev->profile.modelSlug.empty() ? dev->profile.displayName : dev->profile.modelSlug;
		if (name.empty())
			name = "Device";
		bannerTitle = name;
		bannerSub = "DEVICE " + std::to_string(activeDeviceIdx + 1) + "/" + std::to_string(devices.size());
		bannerDurationDeciSec = 9; // 900 ms
		++bannerSeq;
		immediateFlushNeeded = true;
	}

	McuBridge() {
		config(0, 0, 0, 0);

		midiInput.setChannel(-1);
		midiOutput.setChannel(-1);

		mcuProtocol.reset(new McuProtocol());
		protocol = mcuProtocol.get();

		for (int i = 0; i < kStripCount; ++i) {
			paramHandles[i].color = nvgRGB(0x06, 0xb6, 0xd4);
			paramHandles[i].text = "MCU Strip " + std::to_string(i + 1);
			if (APP && APP->engine) {
				APP->engine->addParamHandle(&paramHandles[i]);
			}
		}
	}

	~McuBridge() override {
		if (APP && APP->engine) {
			for (int i = 0; i < kStripCount; ++i) {
				APP->engine->removeParamHandle(&paramHandles[i]);
			}
		}
	}

	void onReset(const ResetEvent& e) override {
		Module::onReset(e);
		releaseAllHeldMomentary();
		autoDetectAdjacent = true;
		autoSaveProfiles = true;
		showDeviceBannerOnSelect = true;
		showParamIndicators = true;
		highlightControlledModule = true;
		focusMode = FocusMode::IfOffscreen;
		themeMode = ThemeMode::Auto;
		if (mcuProtocol) {
			mcuProtocol->setConfig(McuConfig());
		}
		// Reset parameter layout of associated devices back to default order
		if (APP && APP->engine) {
			for (AssociatedDevice& dev : devices) {
				if (engine::Module* target = APP->engine->getModule(dev.moduleId)) {
					dev.profile.resetToDefaults(discoverModuleParams(target));
					dev.slotOffset = 0;
				}
			}
		}
		deviceSelectMode = false;
		deviceSelectPage = 0;
		selectedStrip = -1;
		pickMode = PickMode::None;
		refreshParamHandles();
		if (protocol)
			protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	void process(const ProcessArgs& args) override {
		// Intentionally empty: all Engine ParamHandle updates, ParamQuantity string formatting,
		// profile persistence, and MIDI I/O run safely on the UI thread via stepFromUi()
		// to avoid Engine mutex deadlocks or audio-thread allocations.
	}

	AssociatedDevice* getActiveDevice() {
		if (activeDeviceIdx < 0 || activeDeviceIdx >= static_cast<int>(devices.size()))
			return nullptr;
		return &devices[static_cast<size_t>(activeDeviceIdx)];
	}

	const AssociatedDevice* getActiveDevice() const {
		if (activeDeviceIdx < 0 || activeDeviceIdx >= static_cast<int>(devices.size()))
			return nullptr;
		return &devices[static_cast<size_t>(activeDeviceIdx)];
	}

	int findDeviceIndex(int64_t moduleId) const {
		for (size_t i = 0; i < devices.size(); ++i) {
			if (devices[i].moduleId == moduleId)
				return static_cast<int>(i);
		}
		return -1;
	}

	void clearParamHandles() {
		if (!APP || !APP->engine)
			return;
		for (int i = 0; i < kStripCount; ++i) {
			APP->engine->updateParamHandle(&paramHandles[i], -1, 0, false);
		}
	}

	void clampActiveDeviceOffset() {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev)
			return;
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();
		int total = static_cast<int>(visible.size());
		if (total <= 0) {
			dev->slotOffset = 0;
			return;
		}
		int maxOffset = std::max(0, total - 1);
		if (dev->slotOffset > maxOffset)
			dev->slotOffset = (maxOffset / kStripCount) * kStripCount;
		if (dev->slotOffset < 0)
			dev->slotOffset = 0;
	}

	void refreshParamHandles() {
		if (!APP || !APP->engine)
			return;

		AssociatedDevice* dev = getActiveDevice();
		if (!showParamIndicators || !dev || deviceSelectMode) {
			clearParamHandles();
			return;
		}

		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target) {
			clearParamHandles();
			return;
		}

		clampActiveDeviceOffset();
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();

		for (int i = 0; i < kStripCount; ++i) {
			int visIdx = dev->slotOffset + i;
			if (visIdx >= 0 && visIdx < static_cast<int>(visible.size())) {
				const ParamSlot& slot = dev->profile.slots[visible[static_cast<size_t>(visIdx)]];
				if (!slot.isSpacer && slot.paramId >= 0 && slot.paramId < static_cast<int>(target->paramQuantities.size())) {
					APP->engine->updateParamHandle(&paramHandles[i], dev->moduleId, slot.paramId, false);
					continue;
				}
			}
			APP->engine->updateParamHandle(&paramHandles[i], -1, 0, false);
		}
	}

	bool addOrSelectModule(int64_t moduleId, bool autoAdjacent = false, bool selectIfAdded = true, bool suppressFocus = false) {
		if (!APP || !APP->engine || moduleId < 0 || moduleId == this->id)
			return false;

		engine::Module* target = APP->engine->getModule(moduleId);
		if (!target)
			return false;

		int existing = findDeviceIndex(moduleId);
		if (existing >= 0) {
			if (!autoAdjacent) {
				// Manually picking an auto-detected module pins it permanently
				devices[static_cast<size_t>(existing)].autoAdjacent = false;
				if (!suppressFocus) {
					activeDeviceIdx = existing;
					deviceSelectMode = false;
					refreshParamHandles();
					if (protocol) protocol->forceFullSync();
					triggerDeviceBanner();
					notifyDeviceSwitched();
				}
				immediateFlushNeeded = true;
				++uiVersion;
			}
			return true;
		}

		AssociatedDevice dev;
		dev.moduleId = moduleId;
		dev.autoAdjacent = autoAdjacent;
		dev.slotOffset = 0;

		std::string pluginSlug = getModulePluginSlug(target);
		std::string modelSlug = getModuleModelSlug(target);
		std::string displayName = getModuleDisplayName(target);
		std::vector<DiscoveredParam> discovered = discoverModuleParams(target);

		// Auto-load saved default profile if present; otherwise expose all params in default order
		if (ProfileStore::loadProfile(getProfileBaseDir(), pluginSlug, modelSlug, &dev.profile)) {
			dev.profile.displayName = displayName;
			dev.profile.syncWithDiscoveredParams(discovered);
		} else {
			dev.profile.pluginSlug = pluginSlug;
			dev.profile.modelSlug = modelSlug;
			dev.profile.displayName = displayName;
			dev.profile.resetToDefaults(discovered);
		}

		devices.push_back(std::move(dev));
		bool switched = false;
		if (activeDeviceIdx < 0 || selectIfAdded) {
			activeDeviceIdx = static_cast<int>(devices.size()) - 1;
			deviceSelectMode = false;
			switched = !autoAdjacent;
		}

		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		if (switched) {
			triggerDeviceBanner();
			if (!suppressFocus) {
				notifyDeviceSwitched();
			}
		}
		immediateFlushNeeded = true;
		++uiVersion;
		return true;
	}

	void removeDeviceAt(int idx) {
		if (idx < 0 || idx >= static_cast<int>(devices.size()))
			return;
		devices.erase(devices.begin() + idx);
		if (devices.empty()) {
			activeDeviceIdx = -1;
		} else if (activeDeviceIdx == idx) {
			activeDeviceIdx = std::min(idx, static_cast<int>(devices.size()) - 1);
		} else if (activeDeviceIdx > idx) {
			--activeDeviceIdx;
		}
		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	void removeAllDevices() {
		if (devices.empty())
			return;
		releaseAllHeldMomentary();
		devices.clear();
		activeDeviceIdx = -1;
		deviceSelectMode = false;
		deviceSelectPage = 0;
		selectedStrip = -1;
		pickMode = PickMode::None;
		clearParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	bool moveDevice(int fromIdx, int toIdx) {
		int count = static_cast<int>(devices.size());
		if (fromIdx < 0 || fromIdx >= count || toIdx < 0 || toIdx >= count || fromIdx == toIdx)
			return false;

		int64_t activeModId = (activeDeviceIdx >= 0 && activeDeviceIdx < count)
			? devices[static_cast<size_t>(activeDeviceIdx)].moduleId
			: -1;

		AssociatedDevice moved = std::move(devices[static_cast<size_t>(fromIdx)]);
		devices.erase(devices.begin() + fromIdx);
		devices.insert(devices.begin() + toIdx, std::move(moved));

		if (activeModId >= 0) {
			activeDeviceIdx = findDeviceIndex(activeModId);
		}
		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
		return true;
	}

	std::vector<int64_t> getPatchControllableModuleIds() const {
		std::vector<int64_t> ids;
		if (!APP || !APP->engine)
			return ids;

		// Prefer visual rack order (top-to-bottom row, then left-to-right X) when RackWidget is available
		if (APP->scene && APP->scene->rack) {
			struct RackEntry {
				int row;
				float x;
				int64_t id;
			};
			std::vector<RackEntry> entries;
			for (app::ModuleWidget* mw : APP->scene->rack->getModules()) {
				if (!mw || !mw->module || mw->module->id == this->id)
					continue;
				if (mw->module->paramQuantities.empty())
					continue;
				int row = static_cast<int>(std::lround(mw->box.pos.y / RACK_GRID_HEIGHT));
				entries.push_back({row, mw->box.pos.x, mw->module->id});
			}
			std::sort(entries.begin(), entries.end(), [](const RackEntry& a, const RackEntry& b) {
				if (a.row != b.row) return a.row < b.row;
				if (a.x != b.x) return a.x < b.x;
				return a.id < b.id;
			});
			ids.reserve(entries.size());
			for (const RackEntry& e : entries) {
				ids.push_back(e.id);
			}
			return ids;
		}

		for (int64_t mid : APP->engine->getModuleIds()) {
			if (mid == this->id)
				continue;
			engine::Module* m = APP->engine->getModule(mid);
			if (!m || m->paramQuantities.empty())
				continue;
			ids.push_back(mid);
		}
		return ids;
	}

	void addAllModulesFromPatch() {
		std::vector<int64_t> ids = getPatchControllableModuleIds();
		bool hadActive = (activeDeviceIdx >= 0);
		for (int64_t mid : ids) {
			int existing = findDeviceIndex(mid);
			if (existing >= 0) {
				// Pin already-added adjacent modules without stealing focus
				devices[static_cast<size_t>(existing)].autoAdjacent = false;
			} else {
				addOrSelectModule(mid, /*autoAdjacent=*/false, /*selectIfAdded=*/!hadActive);
				hadActive = true;
			}
		}
		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	void sortDevicesByRackPosition() {
		if (devices.size() < 2 || !APP || !APP->scene || !APP->scene->rack)
			return;
		int64_t activeModId = (activeDeviceIdx >= 0 && activeDeviceIdx < static_cast<int>(devices.size()))
			? devices[static_cast<size_t>(activeDeviceIdx)].moduleId
			: -1;

		std::map<int64_t, std::pair<int, float>> posMap;
		for (app::ModuleWidget* mw : APP->scene->rack->getModules()) {
			if (!mw || !mw->module)
				continue;
			int row = static_cast<int>(std::lround(mw->box.pos.y / RACK_GRID_HEIGHT));
			posMap[mw->module->id] = {row, mw->box.pos.x};
		}

		std::stable_sort(devices.begin(), devices.end(), [&posMap](const AssociatedDevice& a, const AssociatedDevice& b) {
			auto itA = posMap.find(a.moduleId);
			auto itB = posMap.find(b.moduleId);
			if (itA == posMap.end() || itB == posMap.end())
				return itA != posMap.end();
			if (itA->second.first != itB->second.first)
				return itA->second.first < itB->second.first;
			return itA->second.second < itB->second.second;
		});

		if (activeModId >= 0) {
			activeDeviceIdx = findDeviceIndex(activeModId);
		}
		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	void selectDevice(int idx) {
		if (devices.empty()) {
			activeDeviceIdx = -1;
			return;
		}
		int clamped = std::max(0, std::min(static_cast<int>(devices.size()) - 1, idx));
		if (clamped != activeDeviceIdx || deviceSelectMode) {
			releaseAllHeldMomentary();
			activeDeviceIdx = clamped;
			deviceSelectMode = false;
			selectedStrip = -1;
			refreshParamHandles();
			if (protocol) protocol->forceFullSync();
			triggerDeviceBanner();
			notifyDeviceSwitched();
			immediateFlushNeeded = true;
			++uiVersion;
		}
	}

	void stepDevice(int delta) {
		if (devices.empty() || delta == 0)
			return;
		int count = static_cast<int>(devices.size());
		int next = (activeDeviceIdx < 0) ? 0 : ((activeDeviceIdx + delta) % count + count) % count;
		selectDevice(next);
	}

	void stepPage(int deltaPages) {
		if (deltaPages == 0)
			return;

		if (deviceSelectMode) {
			int totalPages = std::max(1, (static_cast<int>(devices.size()) + kStripCount - 1) / kStripCount);
			deviceSelectPage = std::max(0, std::min(totalPages - 1, deviceSelectPage + deltaPages));
			immediateFlushNeeded = true;
			return;
		}

		AssociatedDevice* dev = getActiveDevice();
		if (!dev)
			return;
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();
		int totalPages = std::max(1, (static_cast<int>(visible.size()) + kStripCount - 1) / kStripCount);
		int currentPage = dev->slotOffset / kStripCount;
		int nextPage = std::max(0, std::min(totalPages - 1, currentPage + deltaPages));
		if (nextPage * kStripCount != dev->slotOffset) {
			releaseAllHeldMomentary();
		}
		dev->slotOffset = nextPage * kStripCount;
		refreshParamHandles();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	void stepSlotOffset(int deltaSlots) {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev || deltaSlots == 0)
			return;
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();
		int maxOffset = std::max(0, static_cast<int>(visible.size()) - 1);
		int next = std::max(0, std::min(maxOffset, dev->slotOffset + deltaSlots));
		if (next != dev->slotOffset) {
			dev->slotOffset = next;
			refreshParamHandles();
			immediateFlushNeeded = true;
			++uiVersion;
		}
	}

	void onProfileEdited() {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev)
			return;
		clampActiveDeviceOffset();
		if (autoSaveProfiles) {
			ProfileStore::saveProfile(getProfileBaseDir(), dev->profile);
		}
		refreshParamHandles();
		immediateFlushNeeded = true;
		++uiVersion;
	}

	bool saveActiveProfileAsDefault() {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev)
			return false;
		return ProfileStore::saveProfile(getProfileBaseDir(), dev->profile);
	}

	bool reloadActiveProfileFromDefault() {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev || !APP || !APP->engine)
			return false;
		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target)
			return false;

		ModuleProfile loaded;
		if (!ProfileStore::loadProfile(getProfileBaseDir(), dev->profile.pluginSlug, dev->profile.modelSlug, &loaded)) {
			return false;
		}
		loaded.displayName = getModuleDisplayName(target);
		loaded.syncWithDiscoveredParams(discoverModuleParams(target));
		dev->profile = std::move(loaded);
		dev->slotOffset = 0;
		refreshParamHandles();
		if (protocol) protocol->forceFullSync();
		immediateFlushNeeded = true;
		++uiVersion;
		return true;
	}

	void resetActiveProfileToDefaults() {
		AssociatedDevice* dev = getActiveDevice();
		if (!dev || !APP || !APP->engine)
			return;
		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target)
			return;
		dev->profile.resetToDefaults(discoverModuleParams(target));
		dev->slotOffset = 0;
		onProfileEdited();
	}

	struct StripParamTarget {
		int64_t moduleId = -1;
		int paramId = -1;
		engine::ParamQuantity* pq = nullptr;
		ButtonMode buttonMode = ButtonMode::Auto;
	};

	StripParamTarget getStripParamTarget(int stripIndex) {
		StripParamTarget out;
		if (stripIndex < 0 || stripIndex >= kStripCount || !APP || !APP->engine)
			return out;
		AssociatedDevice* dev = getActiveDevice();
		if (!dev || deviceSelectMode)
			return out;
		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target)
			return out;
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();
		int visIdx = dev->slotOffset + stripIndex;
		if (visIdx < 0 || visIdx >= static_cast<int>(visible.size()))
			return out;
		const ParamSlot& slot = dev->profile.slots[visible[static_cast<size_t>(visIdx)]];
		if (slot.isSpacer || slot.paramId < 0 || slot.paramId >= static_cast<int>(target->paramQuantities.size()))
			return out;
		out.moduleId = dev->moduleId;
		out.paramId = slot.paramId;
		out.pq = target->paramQuantities[static_cast<size_t>(slot.paramId)];
		out.buttonMode = slot.buttonMode;
		return out;
	}

	engine::ParamQuantity* getStripParamQuantity(int stripIndex) {
		return getStripParamTarget(stripIndex).pq;
	}

	void finishMomentaryRelease(int strip) {
		if (strip < 0 || strip >= kStripCount)
			return;
		HeldMomentary& h = heldMomentary[strip];
		if (!h.active)
			return;
		if (APP && APP->engine) {
			if (engine::Module* m = APP->engine->getModule(h.moduleId)) {
				if (h.paramId >= 0 && h.paramId < static_cast<int>(m->paramQuantities.size())) {
					if (engine::ParamQuantity* pq = m->paramQuantities[static_cast<size_t>(h.paramId)]) {
						pq->setImmediateValue(pq->getMinValue());
					}
				}
			}
		}
		h.active = false;
		h.releasePending = false;
		h.moduleId = -1;
		h.paramId = -1;
		immediateFlushNeeded = true;
	}

	void pressMomentaryStrip(int strip, const StripParamTarget& target, double now) {
		if (strip < 0 || strip >= kStripCount || !target.pq)
			return;
		// Release any previously held different parameter on this strip first
		if (heldMomentary[strip].active &&
			(heldMomentary[strip].moduleId != target.moduleId || heldMomentary[strip].paramId != target.paramId)) {
			finishMomentaryRelease(strip);
		}
		target.pq->setImmediateValue(target.pq->getMaxValue());
		heldMomentary[strip].active = true;
		heldMomentary[strip].releasePending = false;
		heldMomentary[strip].moduleId = target.moduleId;
		heldMomentary[strip].paramId = target.paramId;
		heldMomentary[strip].pressTime = now;
		immediateFlushNeeded = true;
	}

	void releaseMomentaryStrip(int strip, double now) {
		if (strip < 0 || strip >= kStripCount)
			return;
		HeldMomentary& h = heldMomentary[strip];
		if (!h.active)
			return;
		if ((now - h.pressTime) >= kMinMomentaryPulseSeconds) {
			finishMomentaryRelease(strip);
		} else {
			h.releasePending = true;
		}
	}

	void processPendingMomentaryReleases(double now) {
		for (int i = 0; i < kStripCount; ++i) {
			if (heldMomentary[i].active && heldMomentary[i].releasePending &&
				(now - heldMomentary[i].pressTime) >= kMinMomentaryPulseSeconds) {
				finishMomentaryRelease(i);
			}
		}
	}

	void releaseAllHeldMomentary() {
		for (int i = 0; i < kStripCount; ++i) {
			if (heldMomentary[i].active) {
				finishMomentaryRelease(i);
			}
		}
	}

	void sendRawMidi(const RawMidiMessage& bytes) {
		if (bytes.empty() || !midiOutput.getDevice())
			return;
		midi::Message msg;
		msg.bytes = bytes;
		msg.frame = -1;
		midiOutput.sendMessage(msg);
	}

	void pruneDeletedModules() {
		if (!APP || !APP->engine)
			return;
		bool changed = false;
		for (int i = static_cast<int>(devices.size()) - 1; i >= 0; --i) {
			engine::Module* target = APP->engine->getModule(devices[static_cast<size_t>(i)].moduleId);
			if (!target) {
				devices.erase(devices.begin() + i);
				if (activeDeviceIdx == i) {
					activeDeviceIdx = devices.empty() ? -1 : std::min(i, static_cast<int>(devices.size()) - 1);
				} else if (activeDeviceIdx > i) {
					--activeDeviceIdx;
				}
				changed = true;
			}
		}
		if (changed) {
			refreshParamHandles();
			if (protocol) protocol->forceFullSync();
			immediateFlushNeeded = true;
			++uiVersion;
		}
	}

	void syncAdjacentModules() {
		if (!APP || !APP->engine)
			return;

		std::vector<int64_t> adjacentIds;
		if (autoDetectAdjacent) {
			std::set<int64_t> visited;
			visited.insert(this->id);

			// Walk contiguous right-expander neighbors (up to 8 modules)
			engine::Module* cur = this->rightExpander.module;
			int steps = 0;
			while (cur && steps < 8 && !visited.count(cur->id)) {
				visited.insert(cur->id);
				adjacentIds.push_back(cur->id);
				cur = cur->rightExpander.module;
				++steps;
			}

			// Also check immediate left neighbor if present
			if (this->leftExpander.module && !visited.count(this->leftExpander.module->id)) {
				adjacentIds.push_back(this->leftExpander.module->id);
			}
		}

		std::set<int64_t> adjacentSet(adjacentIds.begin(), adjacentIds.end());

		// Remove auto-added devices that are no longer adjacent
		bool removedAny = false;
		for (int i = static_cast<int>(devices.size()) - 1; i >= 0; --i) {
			const AssociatedDevice& dev = devices[static_cast<size_t>(i)];
			if (dev.autoAdjacent && !adjacentSet.count(dev.moduleId)) {
				devices.erase(devices.begin() + i);
				if (activeDeviceIdx == i) {
					activeDeviceIdx = devices.empty() ? -1 : std::min(i, static_cast<int>(devices.size()) - 1);
				} else if (activeDeviceIdx > i) {
					--activeDeviceIdx;
				}
				removedAny = true;
			}
		}

		// Add newly adjacent modules (don't steal focus if user already has an active device)
		for (int64_t adjId : adjacentIds) {
			if (findDeviceIndex(adjId) < 0) {
				addOrSelectModule(adjId, /*autoAdjacent=*/true, /*selectIfAdded=*/(activeDeviceIdx < 0));
			}
		}

		if (removedAny) {
			refreshParamHandles();
			if (protocol) protocol->forceFullSync();
			immediateFlushNeeded = true;
			++uiVersion;
		}
	}

	SurfaceState buildSurfaceState() {
		SurfaceState state;
		state.totalDevices = static_cast<int>(devices.size());
		state.activeDeviceIndex = activeDeviceIdx;
		state.deviceSelectMode = deviceSelectMode;
		state.canPrevDevice = devices.size() > 1;
		state.canNextDevice = devices.size() > 1;
		state.bannerSeq = bannerSeq;
		state.bannerDurationDeciSec = bannerDurationDeciSec;
		state.bannerTitle = bannerTitle;
		state.bannerSub = bannerSub;

		if (deviceSelectMode) {
			int totalPages = std::max(1, (static_cast<int>(devices.size()) + kStripCount - 1) / kStripCount);
			deviceSelectPage = std::max(0, std::min(totalPages - 1, deviceSelectPage));
			state.pageIndex = deviceSelectPage;
			state.totalPages = totalPages;
			state.canBankLeft = deviceSelectPage > 0;
			state.canBankRight = (deviceSelectPage + 1) < totalPages;

			for (int i = 0; i < kStripCount; ++i) {
				int devIdx = deviceSelectPage * kStripCount + i;
				if (devIdx >= static_cast<int>(devices.size()))
					continue;
				const AssociatedDevice& dev = devices[static_cast<size_t>(devIdx)];
				StripState& s = state.strips[i];
				s.assigned = true;
				std::string label = dev.profile.modelSlug.empty() ? dev.profile.displayName : dev.profile.modelSlug;
				s.topText = abbreviateLabel(label, mcu::kStripWidth);
				s.fullLabel = abbreviateLabel(label, 14);
				bool isActive = (devIdx == activeDeviceIdx);
				s.bottomText = isActive
					? "ACTIVE"
					: ("P:" + std::to_string(dev.profile.getVisibleSlotIndices().size()));
				s.pureValue = s.bottomText;
				s.unitText.clear();
				s.normalizedValue = isActive ? 1.f : 0.f;
				s.isSelected = isActive;
				s.isToggledOn = isActive;
				s.color = isActive ? StripColor::Yellow : StripColor::Blue;
			}
			return state;
		}

		AssociatedDevice* dev = getActiveDevice();
		if (!dev || !APP || !APP->engine)
			return state;

		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target)
			return state;

		clampActiveDeviceOffset();
		std::vector<size_t> visible = dev->profile.getVisibleSlotIndices();
		int totalPages = std::max(1, (static_cast<int>(visible.size()) + kStripCount - 1) / kStripCount);
		state.pageIndex = dev->slotOffset / kStripCount;
		state.totalPages = totalPages;
		state.canBankLeft = dev->slotOffset > 0;
		state.canBankRight = (dev->slotOffset + kStripCount) < static_cast<int>(visible.size());

		for (int i = 0; i < kStripCount; ++i) {
			int visIdx = dev->slotOffset + i;
			if (visIdx < 0 || visIdx >= static_cast<int>(visible.size()))
				continue;
			const ParamSlot& slot = dev->profile.slots[visible[static_cast<size_t>(visIdx)]];
			if (slot.isSpacer) {
				if (!slot.customLabel.empty()) {
					StripState& s = state.strips[i];
					s.assigned = true;
					s.topText = abbreviateLabel(slot.customLabel, mcu::kStripWidth);
					s.fullLabel = toAscii7(slot.customLabel);
					if (s.fullLabel.size() > 16) s.fullLabel.resize(16);
					s.bottomText.clear();
					s.pureValue.clear();
					s.unitText.clear();
					s.normalizedValue = 0.f;
					s.color = StripColor::Off; // Signals label-only spacer on Nauta MCU
				}
				continue;
			}
			if (slot.paramId < 0 || slot.paramId >= static_cast<int>(target->paramQuantities.size()))
				continue;
			engine::ParamQuantity* pq = target->paramQuantities[static_cast<size_t>(slot.paramId)];
			if (!pq)
				continue;

			StripState& s = state.strips[i];
			s.assigned = true;
			std::string rawLabel = pq->getLabel().empty() ? ("P" + std::to_string(slot.paramId + 1)) : pq->getLabel();
			s.topText = !slot.customLabel.empty()
				? padOrTrimAscii(slot.customLabel, mcu::kStripWidth)
				: abbreviateLabel(rawLabel, mcu::kStripWidth);
			s.fullLabel = !slot.customLabel.empty()
				? toAscii7(slot.customLabel)
				: abbreviateLabel(rawLabel, 16);
			s.bottomText = formatStripValue(pq->getDisplayValueString(), pq->getUnit(), mcu::kStripWidth);
			splitDisplayValueAndUnit(pq->getDisplayValueString(), pq->getUnit(), &s.pureValue, &s.unitText);
			if (s.unitText.size() > 8) {
				s.unitText.resize(8);
			}
			if (s.pureValue.size() > 10) {
				if (s.pureValue.find('.') != std::string::npos) {
					s.pureValue.resize(10);
					while (!s.pureValue.empty() && s.pureValue.back() == '.') {
						s.pureValue.pop_back();
					}
				} else {
					s.pureValue = abbreviateLabel(s.pureValue, 10);
				}
			}
			s.normalizedValue = pq->isBounded() ? math::clamp(pq->getScaledValue(), 0.f, 1.f) : 0.f;
			bool momentary = isMomentaryParam(dev->moduleId, slot.paramId, pq, slot.buttonMode);
			s.isDiscrete = isDiscreteParam(pq) || momentary;
			s.isToggledOn = s.isDiscrete ? (pq->getValue() > pq->getMinValue() + 1e-4f) : false;
			s.isSelected = (selectedStrip == i);
			if (momentary) {
				s.color = s.isToggledOn ? StripColor::Red : StripColor::Magenta;
			} else {
				s.color = s.isDiscrete ? StripColor::Green : StripColor::Cyan;
			}
		}
		return state;
	}

	void stepFromUi() {
		if (!protocol)
			return;

		// Ensure multi-channel MCU Pitch Bend is never filtered by a single channel setting
		if (midiInput.getChannel() != -1)
			midiInput.setChannel(-1);
		if (midiOutput.getChannel() != -1)
			midiOutput.setChannel(-1);

		double now = system::getTime();

		if (deferredInitFrames > 0) {
			--deferredInitFrames;
			if (deferredInitFrames == 0) {
				// Check whether incoming moduleIds exist in this rack (patch load) or not (cross-patch native Preset / Template load)
				bool anyIncomingAlive = false;
				if (APP && APP->engine) {
					for (const AssociatedDevice& dev : devices) {
						if (APP->engine->getModule(dev.moduleId) != nullptr) {
							anyIncomingAlive = true;
							break;
						}
					}
				}
				if (!anyIncomingAlive && !preservedDevicesOnPresetLoad.empty()) {
					// Native Preset / Template loaded into a live patch: keep live module associations
					// and apply any matching saved layouts by pluginSlug + modelSlug!
					devices = std::move(preservedDevicesOnPresetLoad);
					if (activeDeviceIdx < 0 || activeDeviceIdx >= static_cast<int>(devices.size())) {
						activeDeviceIdx = devices.empty() ? -1 : 0;
					}
					for (AssociatedDevice& dev : devices) {
						for (const ModuleProfile& presetProf : pendingPresetProfiles) {
							if (presetProf.pluginSlug == dev.profile.pluginSlug &&
								presetProf.modelSlug == dev.profile.modelSlug) {
								dev.profile = presetProf;
								if (autoSaveProfiles) {
									ProfileStore::saveProfile(getProfileBaseDir(), dev.profile);
								}
								break;
							}
						}
					}
				}
				preservedDevicesOnPresetLoad.clear();
				pendingPresetProfiles.clear();

				pruneDeletedModules();
				// Re-sync loaded patch profiles against live parameters
				if (APP && APP->engine) {
					for (AssociatedDevice& dev : devices) {
						engine::Module* target = APP->engine->getModule(dev.moduleId);
						if (target) {
							dev.profile.displayName = getModuleDisplayName(target);
							dev.profile.syncWithDiscoveredParams(discoverModuleParams(target));
						}
					}
				}
				syncAdjacentModules();
				refreshParamHandles();
				protocol->forceFullSync();
				immediateFlushNeeded = true;
				++uiVersion;
			}
		} else {
			pruneDeletedModules();
			if ((now - lastAdjacentCheckTime) >= 0.25) {
				lastAdjacentCheckTime = now;
				syncAdjacentModules();
			}
		}

		// Build inbound MIDI callbacks
		SurfaceCallbacks cb;
		cb.onStripValueAbsolute = [this](int strip, float norm) {
			if (deviceSelectMode)
				return;
			if (engine::ParamQuantity* pq = getStripParamQuantity(strip)) {
				if (pq->isBounded()) {
					pq->setScaledValue(norm);
					immediateFlushNeeded = true;
				}
			}
		};
		cb.onStripValueRelative = [this](int strip, float delta, bool fine) {
			if (deviceSelectMode)
				return;
			if (engine::ParamQuantity* pq = getStripParamQuantity(strip)) {
				if (!pq->isBounded())
					return;
				float range = pq->getRange();
				if (isDiscreteParam(pq) && range >= 1.f && range <= 64.f) {
					// Step discrete switches smoothly without getting stuck between integers
					discreteAccum[strip] += (delta > 0.f ? 1.f : -1.f);
					int stepThreshold = fine ? 2 : 1;
					if (std::fabs(discreteAccum[strip]) >= static_cast<float>(stepThreshold)) {
						float dir = discreteAccum[strip] > 0.f ? 1.f : -1.f;
						discreteAccum[strip] = 0.f;
						float nextVal = math::clamp(std::round(pq->getValue()) + dir, pq->getMinValue(), pq->getMaxValue());
						pq->setValue(nextVal);
					}
				} else if (pq->snapEnabled && range >= 1.f) {
					// Wide integer-snapped knobs (e.g. CLKD BPM): guarantee at least +/-1 integer step per detent
					float rawStep = delta * range;
					float intStep = std::round(rawStep);
					if (intStep == 0.f) {
						intStep = (delta > 0.f) ? 1.f : -1.f;
					}
					float nextVal = math::clamp(std::round(pq->getValue()) + intStep, pq->getMinValue(), pq->getMaxValue());
					pq->setValue(nextVal);
				} else {
					pq->moveScaledValue(delta);
				}
				immediateFlushNeeded = true;
			}
		};
		cb.onStripEncoderPress = [this, now](int strip, bool pressed) {
			if (deviceSelectMode) {
				if (!pressed)
					return;
				int devIdx = deviceSelectPage * kStripCount + strip;
				if (devIdx < static_cast<int>(devices.size())) {
					selectDevice(devIdx);
				}
				return;
			}
			StripParamTarget target = getStripParamTarget(strip);
			if (!target.pq) {
				if (!pressed) releaseMomentaryStrip(strip, now);
				return;
			}
			if (isMomentaryParam(target.moduleId, target.paramId, target.pq, target.buttonMode)) {
				if (pressed) {
					pressMomentaryStrip(strip, target, now);
				} else {
					releaseMomentaryStrip(strip, now);
				}
				return;
			}
			if (!pressed)
				return;
			if (isDiscreteParam(target.pq) && target.pq->isBounded()) {
				float cur = std::round(target.pq->getValue());
				float next = cur + 1.f;
				if (next > target.pq->getMaxValue() + 1e-4f)
					next = target.pq->getMinValue();
				target.pq->setValue(next);
			} else {
				target.pq->reset();
			}
			immediateFlushNeeded = true;
		};
		cb.onStripSelect = [this](int strip) {
			if (deviceSelectMode) {
				int devIdx = deviceSelectPage * kStripCount + strip;
				if (devIdx < static_cast<int>(devices.size())) {
					selectDevice(devIdx);
				}
				return;
			}
			selectedStrip = (selectedStrip == strip) ? -1 : strip;
			immediateFlushNeeded = true;
		};
		cb.onStripToggle = [this, now](int strip, bool pressed) {
			if (deviceSelectMode)
				return;
			StripParamTarget target = getStripParamTarget(strip);
			if (!target.pq) {
				if (!pressed) releaseMomentaryStrip(strip, now);
				return;
			}
			if (isMomentaryParam(target.moduleId, target.paramId, target.pq, target.buttonMode)) {
				if (pressed) {
					pressMomentaryStrip(strip, target, now);
				} else {
					releaseMomentaryStrip(strip, now);
				}
				return;
			}
			if (!pressed)
				return;
			if (target.pq->isBounded()) {
				target.pq->toggle();
				immediateFlushNeeded = true;
			}
		};
		cb.onPageDelta = [this](int deltaPages) {
			stepPage(deltaPages);
		};
		cb.onSlotOffsetDelta = [this](int deltaSlots) {
			stepSlotOffset(deltaSlots);
		};
		cb.onDeviceDelta = [this](int deltaDevices) {
			stepDevice(deltaDevices);
		};
		cb.onToggleDeviceSelectMode = [this]() {
			deviceSelectMode = !deviceSelectMode;
			refreshParamHandles();
			protocol->forceFullSync();
			immediateFlushNeeded = true;
			++uiVersion;
		};
		cb.onRequestFullSync = [this]() {
			immediateFlushNeeded = true;
		};

		MidiSendFn sendFn = [this](const RawMidiMessage& raw) {
			sendRawMidi(raw);
		};

		// Drain all incoming MIDI messages
		midi::Message msg;
		while (midiInput.tryPop(&msg, std::numeric_limits<int64_t>::max())) {
			protocol->handleIncomingMidi(msg.bytes, now, cb, sendFn);
		}

		// Finish any fast-tap momentary button pulses after minimum pulse duration
		processPendingMomentaryReleases(now);

		// Flush outbound MCU updates at ~30 Hz or immediately after state changes
		if (immediateFlushNeeded || (now - lastFlushTime) >= (1.0 / 30.0)) {
			lastFlushTime = now;
			immediateFlushNeeded = false;
			lastSurfaceState = buildSurfaceState();
			protocol->flushOutbound(lastSurfaceState, now, sendFn);
		}
	}

	json_t* dataToJson() override {
		json_t* rootJ = json_object();
		json_object_set_new(rootJ, "midiInput", midiInput.toJson());
		json_object_set_new(rootJ, "midiOutput", midiOutput.toJson());
		json_object_set_new(rootJ, "autoDetectAdjacent", json_boolean(autoDetectAdjacent));
		json_object_set_new(rootJ, "autoSaveProfiles", json_boolean(autoSaveProfiles));
		json_object_set_new(rootJ, "showDeviceBannerOnSelect", json_boolean(showDeviceBannerOnSelect));
		json_object_set_new(rootJ, "showParamIndicators", json_boolean(showParamIndicators));
		json_object_set_new(rootJ, "highlightControlledModule", json_boolean(highlightControlledModule));
		json_object_set_new(rootJ, "focusMode", json_integer(static_cast<int>(focusMode)));
		json_object_set_new(rootJ, "themeMode", json_integer(static_cast<int>(themeMode)));
		json_object_set_new(rootJ, "activeDeviceIdx", json_integer(activeDeviceIdx));

		if (mcuProtocol) {
			const McuConfig& cfg = mcuProtocol->getConfig();
			json_t* mcuJ = json_object();
			json_object_set_new(mcuJ, "modelId", json_integer(cfg.modelId));
			json_object_set_new(mcuJ, "sendColors", json_boolean(cfg.sendColors));
			json_object_set_new(mcuJ, "ringMode", json_integer(static_cast<int>(cfg.ringMode)));
			json_object_set_new(rootJ, "mcuConfig", mcuJ);
		}

		json_t* devicesJ = json_array();
		for (const AssociatedDevice& dev : devices) {
			json_t* devJ = json_object();
			json_object_set_new(devJ, "moduleId", json_integer(dev.moduleId));
			json_object_set_new(devJ, "autoAdjacent", json_boolean(dev.autoAdjacent));
			json_object_set_new(devJ, "slotOffset", json_integer(dev.slotOffset));
			json_object_set_new(devJ, "profile", dev.profile.toJson());
			json_array_append_new(devicesJ, devJ);
		}
		json_object_set_new(rootJ, "devices", devicesJ);
		return rootJ;
	}

	void dataFromJson(json_t* rootJ) override {
		if (!rootJ || !json_is_object(rootJ))
			return;

		if (json_t* inJ = json_object_get(rootJ, "midiInput")) {
			midiInput.fromJson(inJ);
			midiInput.setChannel(-1);
		}
		if (json_t* outJ = json_object_get(rootJ, "midiOutput")) {
			midiOutput.fromJson(outJ);
			midiOutput.setChannel(-1);
		}
		if (json_t* adjJ = json_object_get(rootJ, "autoDetectAdjacent")) {
			autoDetectAdjacent = json_boolean_value(adjJ);
		}
		if (json_t* autoSaveJ = json_object_get(rootJ, "autoSaveProfiles")) {
			autoSaveProfiles = json_boolean_value(autoSaveJ);
		}
		showDeviceBannerOnSelect = true;
		if (json_t* indJ = json_object_get(rootJ, "showParamIndicators")) {
			showParamIndicators = json_boolean_value(indJ);
		}
		if (json_t* hlJ = json_object_get(rootJ, "highlightControlledModule")) {
			highlightControlledModule = json_boolean_value(hlJ);
		}
		if (json_t* fmJ = json_object_get(rootJ, "focusMode")) {
			int fm = static_cast<int>(json_integer_value(fmJ));
			if (fm >= 0 && fm <= 2) {
				focusMode = static_cast<FocusMode>(fm);
			}
		}
		if (json_t* themeJ = json_object_get(rootJ, "themeMode")) {
			int tm = static_cast<int>(json_integer_value(themeJ));
			if (tm >= 0 && tm <= 2) {
				themeMode = static_cast<ThemeMode>(tm);
			}
		}
		if (json_t* activeJ = json_object_get(rootJ, "activeDeviceIdx")) {
			activeDeviceIdx = static_cast<int>(json_integer_value(activeJ));
		}

		if (json_t* mcuJ = json_object_get(rootJ, "mcuConfig")) {
			if (mcuProtocol && json_is_object(mcuJ)) {
				McuConfig cfg = mcuProtocol->getConfig();
				if (json_t* midJ = json_object_get(mcuJ, "modelId"))
					cfg.modelId = static_cast<uint8_t>(json_integer_value(midJ));
				if (json_t* colJ = json_object_get(mcuJ, "sendColors"))
					cfg.sendColors = json_boolean_value(colJ);
				if (json_t* ringJ = json_object_get(mcuJ, "ringMode"))
					cfg.ringMode = static_cast<VPotRingMode>(json_integer_value(ringJ) & 0x03);
				mcuProtocol->setConfig(cfg);
			}
		}

		// Snapshot currently live devices in case this is a native Preset / Template load across patches
		preservedDevicesOnPresetLoad = devices;
		pendingPresetProfiles.clear();
		devices.clear();
		if (json_t* devicesJ = json_object_get(rootJ, "devices")) {
			if (json_is_array(devicesJ)) {
				size_t count = json_array_size(devicesJ);
				for (size_t i = 0; i < count; ++i) {
					json_t* devJ = json_array_get(devicesJ, i);
					if (!devJ || !json_is_object(devJ))
						continue;
					AssociatedDevice dev;
					if (json_t* idJ = json_object_get(devJ, "moduleId"))
						dev.moduleId = json_integer_value(idJ);
					if (json_t* adjJ = json_object_get(devJ, "autoAdjacent"))
						dev.autoAdjacent = json_boolean_value(adjJ);
					if (json_t* offJ = json_object_get(devJ, "slotOffset"))
						dev.slotOffset = static_cast<int>(json_integer_value(offJ));
					if (json_t* profJ = json_object_get(devJ, "profile")) {
						dev.profile.fromJson(profJ);
						if (!dev.profile.pluginSlug.empty() && !dev.profile.modelSlug.empty()) {
							pendingPresetProfiles.push_back(dev.profile);
						}
					}
					if (dev.moduleId >= 0) {
						devices.push_back(std::move(dev));
					}
				}
			}
		}

		if (activeDeviceIdx >= static_cast<int>(devices.size())) {
			activeDeviceIdx = devices.empty() ? -1 : 0;
		}

		// Wait 2 UI frames so all modules in a newly loaded patch are registered in Engine before pruning
		deferredInitFrames = 2;
		immediateFlushNeeded = true;
		++uiVersion;
	}
};

// ============================================================================
// Light & Dark Theme Palette + NanoVG UI Components for the McuBridge Panel
// ============================================================================

struct ThemePalette {
	bool dark = true;
	NVGcolor headerAccent;
	NVGcolor headerText;
	NVGcolor logoLine;
	NVGcolor logoDotPrimary;
	NVGcolor logoDotSecondary;
	NVGcolor logoWord;

	NVGcolor btnIdleBg;
	NVGcolor btnHoverBg;
	NVGcolor btnActiveBg;
	NVGcolor btnBorder;
	NVGcolor btnActiveBorder;
	NVGcolor btnText;
	NVGcolor btnActiveText;
	NVGcolor dangerIdleBg;
	NVGcolor dangerHoverBg;
	NVGcolor dangerBorder;
	NVGcolor dangerText;
	NVGcolor visOnBg;

	NVGcolor pillBg;
	NVGcolor pillHoverBg;
	NVGcolor pillBorder;
	NVGcolor pillText;

	NVGcolor pageBg;
	NVGcolor pageBorder;
	NVGcolor pageText;
	NVGcolor pageDevBg;
	NVGcolor pageDevBorder;
	NVGcolor pageDevText;

	NVGcolor rowEvenBg;
	NVGcolor rowOddBg;
	NVGcolor rowActiveEvenBg;
	NVGcolor rowActiveOddBg;
	NVGcolor rowSpacerBg;
	NVGcolor rowActiveBar;
	NVGcolor badgeActiveText;
	NVGcolor badgeIdleText;
	NVGcolor badgeHiddenText;
	NVGcolor paramText;
	NVGcolor paramHiddenText;
};

ThemePalette getThemePalette(const McuBridge* module) {
	bool dark = module ? module->isDarkTheme() : settings::preferDarkPanels;
	ThemePalette p;
	p.dark = dark;
	if (dark) {
		p.headerAccent     = nvgRGB(0x06, 0xb6, 0xd4);
		p.headerText       = nvgRGB(0xf8, 0xfa, 0xfc);
		p.logoLine         = nvgRGB(0x2d, 0x39, 0x4b);
		p.logoDotPrimary   = nvgRGB(0x38, 0xbd, 0xf8);
		p.logoDotSecondary = nvgRGB(0x06, 0xb6, 0xd4);
		p.logoWord         = nvgRGB(0xe2, 0xe8, 0xf0);

		p.btnIdleBg        = nvgRGB(0x26, 0x2e, 0x3b);
		p.btnHoverBg       = nvgRGB(0x35, 0x41, 0x54);
		p.btnActiveBg      = nvgRGB(0x0e, 0x74, 0x90);
		p.btnBorder        = nvgRGB(0x41, 0x4c, 0x5e);
		p.btnActiveBorder  = nvgRGB(0x38, 0xbd, 0xf8);
		p.btnText          = nvgRGB(0xe2, 0xe8, 0xf0);
		p.btnActiveText    = nvgRGB(0xff, 0xff, 0xff);
		p.dangerIdleBg     = nvgRGB(0x52, 0x24, 0x24);
		p.dangerHoverBg    = nvgRGB(0x70, 0x2e, 0x2e);
		p.dangerBorder     = nvgRGB(0x88, 0x38, 0x38);
		p.dangerText       = nvgRGB(0xfe, 0xe2, 0xe2);
		p.visOnBg          = nvgRGB(0x0f, 0x76, 0x6e);

		p.pillBg           = nvgRGB(0x16, 0x1b, 0x22);
		p.pillHoverBg      = nvgRGB(0x32, 0x3b, 0x4a);
		p.pillBorder       = nvgRGB(0x3f, 0x49, 0x59);
		p.pillText         = nvgRGB(0xe2, 0xe8, 0xf0);

		p.pageBg           = nvgRGB(0x11, 0x17, 0x1f);
		p.pageBorder       = nvgRGB(0x28, 0x34, 0x44);
		p.pageText         = nvgRGB(0x7d, 0xd3, 0xfc);
		p.pageDevBg        = nvgRGB(0x3d, 0x2b, 0x09);
		p.pageDevBorder    = nvgRGB(0xca, 0x8a, 0x04);
		p.pageDevText      = nvgRGB(0xfd, 0xe0, 0x47);

		p.rowEvenBg        = nvgRGB(0x12, 0x16, 0x1c);
		p.rowOddBg         = nvgRGB(0x16, 0x1b, 0x22);
		p.rowActiveEvenBg  = nvgRGB(0x12, 0x1d, 0x26);
		p.rowActiveOddBg   = nvgRGB(0x15, 0x22, 0x2d);
		p.rowSpacerBg      = nvgRGB(0x1b, 0x1f, 0x26);
		p.rowActiveBar     = nvgRGB(0x06, 0xb6, 0xd4);
		p.badgeActiveText  = nvgRGB(0x38, 0xbd, 0xf8);
		p.badgeIdleText    = nvgRGB(0x7d, 0x99, 0xb2);
		p.badgeHiddenText  = nvgRGB(0x52, 0x5c, 0x6b);
		p.paramText        = nvgRGB(0xf1, 0xf5, 0xf9);
		p.paramHiddenText  = nvgRGB(0x64, 0x74, 0x8b);
	} else {
		p.headerAccent     = nvgRGB(0x02, 0x84, 0xc7);
		p.headerText       = nvgRGB(0x11, 0x18, 0x27);
		p.logoLine         = nvgRGB(0xb4, 0xbd, 0xca);
		p.logoDotPrimary   = nvgRGB(0x02, 0x84, 0xc7);
		p.logoDotSecondary = nvgRGB(0x0e, 0x74, 0x90);
		p.logoWord         = nvgRGB(0x1e, 0x29, 0x3b);

		p.btnIdleBg        = nvgRGB(0xf4, 0xf6, 0xf9);
		p.btnHoverBg       = nvgRGB(0xe2, 0xe8, 0xf0);
		p.btnActiveBg      = nvgRGB(0x02, 0x84, 0xc7);
		p.btnBorder        = nvgRGB(0xb0, 0xba, 0xc9);
		p.btnActiveBorder  = nvgRGB(0x03, 0x69, 0xa1);
		p.btnText          = nvgRGB(0x1e, 0x29, 0x3b);
		p.btnActiveText    = nvgRGB(0xff, 0xff, 0xff);
		p.dangerIdleBg     = nvgRGB(0xfc, 0xe1, 0xe1);
		p.dangerHoverBg    = nvgRGB(0xf9, 0xc2, 0xc2);
		p.dangerBorder     = nvgRGB(0xdc, 0x78, 0x78);
		p.dangerText       = nvgRGB(0x99, 0x1b, 0x1b);
		p.visOnBg          = nvgRGB(0x0d, 0x94, 0x88);

		p.pillBg           = nvgRGB(0xf4, 0xf6, 0xf9);
		p.pillHoverBg      = nvgRGB(0xe2, 0xe8, 0xf0);
		p.pillBorder       = nvgRGB(0xa8, 0xb3, 0xc4);
		p.pillText         = nvgRGB(0x1e, 0x29, 0x3b);

		p.pageBg           = nvgRGB(0xe8, 0xee, 0xf5);
		p.pageBorder       = nvgRGB(0xb4, 0xc2, 0xd4);
		p.pageText         = nvgRGB(0x03, 0x69, 0xa1);
		p.pageDevBg        = nvgRGB(0xfe, 0xf3, 0xc7);
		p.pageDevBorder    = nvgRGB(0xd9, 0x77, 0x06);
		p.pageDevText      = nvgRGB(0x92, 0x40, 0x0e);

		p.rowEvenBg        = nvgRGB(0xf8, 0xfa, 0xfc);
		p.rowOddBg         = nvgRGB(0xee, 0xf2, 0xf6);
		p.rowActiveEvenBg  = nvgRGB(0xe0, 0xf2, 0xfe);
		p.rowActiveOddBg   = nvgRGB(0xd6, 0xec, 0xfd);
		p.rowSpacerBg      = nvgRGB(0xe6, 0xea, 0xf0);
		p.rowActiveBar     = nvgRGB(0x02, 0x84, 0xc7);
		p.badgeActiveText  = nvgRGB(0x03, 0x69, 0xa1);
		p.badgeIdleText    = nvgRGB(0x47, 0x55, 0x69);
		p.badgeHiddenText  = nvgRGB(0x94, 0xa3, 0xb8);
		p.paramText        = nvgRGB(0x0f, 0x17, 0x2a);
		p.paramHiddenText  = nvgRGB(0x88, 0x96, 0xa8);
	}
	return p;
}

struct McuBridgePanel : app::SvgPanel {
	McuBridge* module = nullptr;
	std::shared_ptr<window::Svg> lightSvg;
	std::shared_ptr<window::Svg> darkSvg;

	void initThemes(McuBridge* mod, std::shared_ptr<window::Svg> light, std::shared_ptr<window::Svg> dark) {
		module = mod;
		lightSvg = light;
		darkSvg = dark;
		bool isDark = module ? module->isDarkTheme() : settings::preferDarkPanels;
		SvgPanel::setBackground(isDark ? darkSvg : lightSvg);
	}

	void step() override {
		bool isDark = module ? module->isDarkTheme() : settings::preferDarkPanels;
		SvgPanel::setBackground(isDark ? darkSvg : lightSvg);
		SvgPanel::step();
	}
};

enum class ButtonStyle {
	Default,
	Danger,
	VisToggle,
	Pick
};

struct FlatButton : widget::OpaqueWidget {
	McuBridge* module = nullptr;
	std::string label;
	std::function<void()> onClick;
	std::function<bool()> isActiveFn;
	std::function<std::string()> dynamicLabelFn;
	ButtonStyle style = ButtonStyle::Default;
	float fontSize = 12.f;
	bool hovered = false;

	void onEnter(const EnterEvent& e) override {
		hovered = true;
	}
	void onLeave(const LeaveEvent& e) override {
		hovered = false;
	}
	void onButton(const ButtonEvent& e) override {
		if (e.action == GLFW_PRESS && e.button == GLFW_MOUSE_BUTTON_LEFT) {
			if (onClick)
				onClick();
			e.consume(this);
		}
	}
	void draw(const DrawArgs& args) override {
		ThemePalette pal = getThemePalette(module);
		bool active = isActiveFn ? isActiveFn() : false;
		std::string text = dynamicLabelFn ? dynamicLabelFn() : label;

		NVGcolor bg = pal.btnIdleBg;
		NVGcolor border = pal.btnBorder;
		NVGcolor txt = pal.btnText;

		if (style == ButtonStyle::Danger) {
			bg = hovered ? pal.dangerHoverBg : pal.dangerIdleBg;
			border = pal.dangerBorder;
			txt = pal.dangerText;
		} else if (style == ButtonStyle::Pick && active) {
			bg = nvgRGB(0xd9, 0x77, 0x06);
			border = nvgRGB(0xf5, 0x9e, 0x0b);
			txt = nvgRGB(0xff, 0xff, 0xff);
		} else if (style == ButtonStyle::VisToggle && active) {
			bg = pal.visOnBg;
			border = pal.btnActiveBorder;
			txt = pal.btnActiveText;
		} else if (active) {
			bg = pal.btnActiveBg;
			border = pal.btnActiveBorder;
			txt = pal.btnActiveText;
		} else if (hovered) {
			bg = pal.btnHoverBg;
		}

		nvgBeginPath(args.vg);
		nvgRoundedRect(args.vg, 0.f, 0.f, box.size.x, box.size.y, 3.f);
		nvgFillColor(args.vg, bg);
		nvgFill(args.vg);

		nvgStrokeColor(args.vg, border);
		nvgStrokeWidth(args.vg, 1.f);
		nvgStroke(args.vg);

		nvgFontSize(args.vg, fontSize);
		nvgFontFaceId(args.vg, APP->window->uiFont->handle);
		nvgTextAlign(args.vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
		nvgFillColor(args.vg, txt);
		nvgSave(args.vg);
		nvgIntersectScissor(args.vg, 2.f, 0.f, box.size.x - 4.f, box.size.y);
		nvgText(args.vg, box.size.x * 0.5f, box.size.y * 0.5f + 0.5f, text.c_str(), nullptr);
		nvgRestore(args.vg);
	}
};

struct ModulePickButton : FlatButton {
	ModulePickButton() {
		label = "+";
		fontSize = 14.f;
		style = ButtonStyle::Pick;
		isActiveFn = [this]() { return module && module->isPicking(); };
		dynamicLabelFn = [this]() -> std::string {
			if (!module) return "+";
			if (module->pickMode == PickMode::Multi) return "++";
			if (module->pickMode == PickMode::Single) return "?";
			return "+";
		};
	}

	void onButton(const ButtonEvent& e) override {
		if (e.action == GLFW_PRESS && e.button == GLFW_MOUSE_BUTTON_LEFT) {
			if (!module)
				return;
			if (module->isPicking()) {
				module->pickMode = PickMode::None;
			} else if ((e.mods & RACK_MOD_SHIFT) != 0) {
				module->pickMode = PickMode::Multi;
			} else {
				module->pickMode = PickMode::Single;
			}
			e.consume(this);
		}
	}
};

struct MidiStatusPill : widget::OpaqueWidget {
	McuBridge* module = nullptr;
	bool hovered = false;

	void onEnter(const EnterEvent& e) override { hovered = true; }
	void onLeave(const LeaveEvent& e) override { hovered = false; }

	void onButton(const ButtonEvent& e) override {
		if (!module || e.action != GLFW_PRESS || e.button != GLFW_MOUSE_BUTTON_LEFT)
			return;
		McuBridge* mod = module;
		ui::Menu* menu = createMenu();
		menu->addChild(createMenuLabel("MIDI Ports (MCU uses all ch)"));
		menu->addChild(createSubmenuItem("MIDI Input",
			mod->midiInput.getDevice() ? mod->midiInput.getDeviceName(mod->midiInput.getDeviceId()) : "(None)",
			[mod](ui::Menu* sub) { app::appendMidiMenu(sub, &mod->midiInput); }
		));
		menu->addChild(createSubmenuItem("MIDI Output",
			mod->midiOutput.getDevice() ? mod->midiOutput.getDeviceName(mod->midiOutput.getDeviceId()) : "(None)",
			[mod](ui::Menu* sub) { app::appendMidiMenu(sub, &mod->midiOutput); }
		));
		menu->addChild(new ui::MenuSeparator());
		menu->addChild(createMenuItem("Force Full Hardware Sync", "", [mod]() {
			if (mod->protocol) mod->protocol->forceFullSync();
			mod->immediateFlushNeeded = true;
		}));
		e.consume(this);
	}

	void draw(const DrawArgs& args) override {
		ThemePalette pal = getThemePalette(module);
		bool hasIn = module ? (module->midiInput.getDevice() != nullptr) : true;
		bool hasOut = module ? (module->midiOutput.getDevice() != nullptr) : true;

		NVGcolor dotCol = (hasIn && hasOut)
			? nvgRGB(0x22, 0xc5, 0x5e)
			: ((hasIn || hasOut) ? nvgRGB(0xf5, 0x9e, 0x0b) : nvgRGB(0x64, 0x74, 0x8b));

		nvgBeginPath(args.vg);
		nvgRoundedRect(args.vg, 0.f, 0.f, box.size.x, box.size.y, 9.f);
		nvgFillColor(args.vg, hovered ? pal.pillHoverBg : pal.pillBg);
		nvgFill(args.vg);
		nvgStrokeColor(args.vg, pal.pillBorder);
		nvgStrokeWidth(args.vg, 0.85f);
		nvgStroke(args.vg);

		// Connection status LED dot
		nvgBeginPath(args.vg);
		nvgCircle(args.vg, 9.f, box.size.y * 0.5f, 3.2f);
		nvgFillColor(args.vg, dotCol);
		nvgFill(args.vg);

		nvgFontSize(args.vg, 10.f);
		nvgFontFaceId(args.vg, APP->window->uiFont->handle);
		nvgTextAlign(args.vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
		nvgFillColor(args.vg, pal.pillText);
		nvgText(args.vg, 16.5f, box.size.y * 0.5f + 0.5f, "MIDI", nullptr);
	}
};

struct PageStatusWidget : widget::OpaqueWidget {
	McuBridge* module = nullptr;

	void draw(const DrawArgs& args) override {
		ThemePalette pal = getThemePalette(module);
		nvgBeginPath(args.vg);
		nvgRoundedRect(args.vg, 0.f, 0.f, box.size.x, box.size.y, 3.f);
		bool pickActive = module && module->isPicking();
		bool devMode = module && module->deviceSelectMode;
		bool highlightBanner = pickActive || devMode;
		nvgFillColor(args.vg, highlightBanner ? pal.pageDevBg : pal.pageBg);
		nvgFill(args.vg);
		nvgStrokeColor(args.vg, highlightBanner ? pal.pageDevBorder : pal.pageBorder);
		nvgStrokeWidth(args.vg, 0.9f);
		nvgStroke(args.vg);

		std::string text = "Page 1 / 2   (9p)";
		if (module) {
			const SurfaceState& st = module->lastSurfaceState;
			if (module->pickMode == PickMode::Multi) {
				text = "MULTI-ADD (" + std::to_string(module->devices.size()) + ")  Esc/RMB";
			} else if (module->pickMode == PickMode::Single) {
				text = "CLICK MODULE TO ADD";
			} else if (st.deviceSelectMode) {
				text = "DEVICE SELECT  " + std::to_string(st.pageIndex + 1) + "/" + std::to_string(st.totalPages);
			} else if (const AssociatedDevice* dev = module->getActiveDevice()) {
				size_t visCount = dev->profile.getVisibleSlotIndices().size();
				text = "Page " + std::to_string(st.pageIndex + 1) + " / " + std::to_string(st.totalPages) +
					"   (" + std::to_string(visCount) + "p)";
			} else {
				text = "+ Add  (Shift++ Multi)";
			}
		}

		nvgFontSize(args.vg, pickActive ? 10.5f : 11.5f);
		nvgFontFaceId(args.vg, APP->window->uiFont->handle);
		nvgTextAlign(args.vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
		nvgFillColor(args.vg, highlightBanner ? pal.pageDevText : pal.pageText);
		nvgSave(args.vg);
		nvgIntersectScissor(args.vg, 4.f, 0.f, box.size.x - 8.f, box.size.y);
		nvgText(args.vg, box.size.x * 0.5f, box.size.y * 0.5f + 0.5f, text.c_str(), nullptr);
		nvgRestore(args.vg);
	}
};

struct CustomLabelField : ui::TextField {
	std::function<void(const std::string&)> onApply;
	std::string originalText;
	std::string lastAppliedText;
	bool cancelled = false;

	void applyIfChanged(const std::string& val) {
		if (cancelled || !onApply || val == lastAppliedText)
			return;
		lastAppliedText = val;
		onApply(val);
	}

	void onChange(const ChangeEvent& e) override {
		TextField::onChange(e);
		applyIfChanged(text);
	}

	void onSelectKey(const SelectKeyEvent& e) override {
		if (e.action == GLFW_PRESS && (e.key == GLFW_KEY_ENTER || e.key == GLFW_KEY_KP_ENTER)) {
			applyIfChanged(text);
			ui::MenuOverlay* overlay = getAncestorOfType<ui::MenuOverlay>();
			if (overlay)
				overlay->requestDelete();
			e.consume(this);
			return;
		}
		if (e.action == GLFW_PRESS && e.key == GLFW_KEY_ESCAPE) {
			cancelled = true;
			if (onApply && lastAppliedText != originalText) {
				lastAppliedText = originalText;
				onApply(originalText);
			}
			ui::MenuOverlay* overlay = getAncestorOfType<ui::MenuOverlay>();
			if (overlay)
				overlay->requestDelete();
			e.consume(this);
			return;
		}
		TextField::onSelectKey(e);
	}

	void onDeselect(const DeselectEvent& e) override {
		applyIfChanged(text);
		TextField::onDeselect(e);
	}
};

struct ParamRowWidget : widget::OpaqueWidget {
	McuBridge* module = nullptr;
	size_t slotIndex = 0;
	int visibleOrderIndex = -1; // >= 0 if visible, -1 if hidden

	int paramId = -1;
	std::string rawParamName;
	std::string customLabel;
	bool isSpacer = false;
	bool visible = true;
	bool rowHovered = false;
	float previewNormValue = 0.f;
	bool previewOnActivePage = false;

	ParamRowWidget(McuBridge* mod, size_t idx, int visIdx, const ParamSlot& slot, const std::string& liveName)
		: module(mod), slotIndex(idx), visibleOrderIndex(visIdx),
		  paramId(slot.paramId), rawParamName(liveName), customLabel(slot.customLabel),
		  isSpacer(slot.isSpacer), visible(slot.visible) {
		// Leave a 12px gutter on the right of the 224px ScrollWidget for its vertical scrollbar
		box.size = math::Vec(212.f, 26.f);

		if (isSpacer) {
			// One-click red [×] delete button on spacer rows so removal is immediately obvious
			FlatButton* rmBtn = new FlatButton();
			rmBtn->module = mod;
			rmBtn->box.pos = math::Vec(5.f, 3.f);
			rmBtn->box.size = math::Vec(20.f, 20.f);
			rmBtn->fontSize = 12.f;
			rmBtn->label = "×";
			rmBtn->style = ButtonStyle::Danger;
			rmBtn->onClick = [this]() {
				if (!module) return;
				if (AssociatedDevice* dev = module->getActiveDevice()) {
					if (dev->profile.removeSpacer(slotIndex)) {
						module->onProfileEdited();
					}
				}
			};
			addChild(rmBtn);
		} else {
			// [Show/Hide] toggle pill
			FlatButton* visBtn = new FlatButton();
			visBtn->module = mod;
			visBtn->box.pos = math::Vec(5.f, 3.f);
			visBtn->box.size = math::Vec(20.f, 20.f);
			visBtn->fontSize = 10.5f;
			visBtn->label = visible ? "●" : "○";
			visBtn->style = ButtonStyle::VisToggle;
			visBtn->isActiveFn = [this]() { return visible; };
			visBtn->onClick = [this]() {
				if (!module) return;
				if (AssociatedDevice* dev = module->getActiveDevice()) {
					dev->profile.setSlotVisible(slotIndex, !visible);
					module->onProfileEdited();
				}
			};
			addChild(visBtn);
		}

		// [Up] reorder button
		FlatButton* upBtn = new FlatButton();
		upBtn->module = mod;
		upBtn->box.pos = math::Vec(171.f, 3.f);
		upBtn->box.size = math::Vec(19.f, 20.f);
		upBtn->fontSize = 9.5f;
		upBtn->label = "▲";
		upBtn->onClick = [this]() {
			if (!module) return;
			if (AssociatedDevice* dev = module->getActiveDevice()) {
				if (dev->profile.moveSlot(slotIndex, -1)) {
					module->onProfileEdited();
				}
			}
		};
		addChild(upBtn);

		// [Down] reorder button
		FlatButton* dnBtn = new FlatButton();
		dnBtn->module = mod;
		dnBtn->box.pos = math::Vec(192.f, 3.f);
		dnBtn->box.size = math::Vec(19.f, 20.f);
		dnBtn->fontSize = 9.5f;
		dnBtn->label = "▼";
		dnBtn->onClick = [this]() {
			if (!module) return;
			if (AssociatedDevice* dev = module->getActiveDevice()) {
				if (dev->profile.moveSlot(slotIndex, +1)) {
					module->onProfileEdited();
				}
			}
		};
		addChild(dnBtn);
	}

	void onEnter(const EnterEvent& e) override {
		rowHovered = true;
		OpaqueWidget::onEnter(e);
	}

	void onLeave(const LeaveEvent& e) override {
		rowHovered = false;
		OpaqueWidget::onLeave(e);
	}

	void onButton(const ButtonEvent& e) override {
		// Dispatch to child buttons (vis/remove/up/down) first WITHOUT letting OpaqueWidget eat left-click!
		widget::Widget::onButton(e);
		if (e.isConsumed())
			return;
		// Left-click row body opens per-parameter / spacer editor; right-click bubbles to ModuleWidget context menu.
		if (module && e.action == GLFW_PRESS &&
			e.button == GLFW_MOUSE_BUTTON_LEFT &&
			e.pos.x >= 26.f && e.pos.x < 170.f) {
			CustomLabelField* tf = openRowMenu();
			// Consume onto the text field so Rack's EventState keeps focus inside the text box!
			e.consume(tf ? static_cast<widget::Widget*>(tf) : static_cast<widget::Widget*>(this));
		}
	}

	CustomLabelField* openRowMenu() {
		if (!module)
			return nullptr;
		AssociatedDevice* dev = module->getActiveDevice();
		if (!dev || slotIndex >= dev->profile.slots.size())
			return nullptr;

		McuBridge* mod = module;
		size_t idx = slotIndex;
		ui::Menu* menu = createMenu();
		CustomLabelField* tf = nullptr;

		if (!isSpacer) {
			menu->addChild(createMenuLabel("Edit Parameter Name (" + rawParamName + ")"));

			tf = new CustomLabelField();
			tf->box.size.x = 200.f;
			tf->placeholder = rawParamName;
			std::string initial = dev->profile.slots[slotIndex].customLabel;
			tf->originalText = initial;
			tf->lastAppliedText = initial;
			tf->setText(initial);
			tf->selectAll();
			tf->onApply = [mod, idx](const std::string& val) {
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					if (d->profile.setCustomLabel(idx, val)) {
						mod->onProfileEdited();
					}
				}
			};
			menu->addChild(tf);

			menu->addChild(createMenuItem("Reset Name to Default", "", [mod, idx, tf]() {
				tf->cancelled = true;
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					if (d->profile.setCustomLabel(idx, "")) {
						mod->onProfileEdited();
					}
				}
			}));

			menu->addChild(new ui::MenuSeparator());
			menu->addChild(createIndexSubmenuItem("Button Behavior",
				{"Auto (detect from module)", "Momentary (hold / pulse)", "Toggle (latch / cycle)"},
				[mod, idx]() -> size_t {
					if (AssociatedDevice* d = mod->getActiveDevice()) {
						if (idx < d->profile.slots.size())
							return static_cast<size_t>(d->profile.slots[idx].buttonMode);
					}
					return 0;
				},
				[mod, idx](size_t val) {
					if (AssociatedDevice* d = mod->getActiveDevice()) {
						if (d->profile.setButtonMode(idx, static_cast<ButtonMode>(val))) {
							mod->onProfileEdited();
						}
					}
				}
			));
			menu->addChild(new ui::MenuSeparator());
			menu->addChild(createMenuItem("Insert Spacer Above", "", [mod, idx]() {
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					d->profile.insertSpacer(idx);
					mod->onProfileEdited();
				}
			}));
		} else {
			menu->addChild(createMenuLabel("Edit Spacer Name"));

			tf = new CustomLabelField();
			tf->box.size.x = 200.f;
			tf->placeholder = "Optional label (empty = blank)";
			std::string initial = dev->profile.slots[slotIndex].customLabel;
			tf->originalText = initial;
			tf->lastAppliedText = initial;
			tf->setText(initial);
			tf->selectAll();
			tf->onApply = [mod, idx](const std::string& val) {
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					if (d->profile.setCustomLabel(idx, val)) {
						mod->onProfileEdited();
					}
				}
			};
			menu->addChild(tf);

			menu->addChild(createMenuItem("Clear Spacer Name", "", [mod, idx, tf]() {
				tf->cancelled = true;
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					if (d->profile.setCustomLabel(idx, "")) {
						mod->onProfileEdited();
					}
				}
			}));

			menu->addChild(new ui::MenuSeparator());
			menu->addChild(createMenuItem("Remove Spacer", "", [mod, idx, tf]() {
				tf->cancelled = true;
				if (AssociatedDevice* d = mod->getActiveDevice()) {
					d->profile.removeSpacer(idx);
					mod->onProfileEdited();
				}
			}));
		}
		return tf;
	}

	void draw(const DrawArgs& args) override {
		ThemePalette pal = getThemePalette(module);
		NVGcontext* vg = args.vg;

		bool onActivePage = previewOnActivePage;
		if (module && visibleOrderIndex >= 0 && !module->deviceSelectMode) {
			if (const AssociatedDevice* dev = module->getActiveDevice()) {
				onActivePage = (visibleOrderIndex >= dev->slotOffset) &&
					(visibleOrderIndex < dev->slotOffset + kStripCount);
			}
		}

		bool alt = (slotIndex % 2) == 1;
		nvgBeginPath(vg);
		nvgRect(vg, 0.f, 0.f, box.size.x, box.size.y);
		if (isSpacer) {
			nvgFillColor(vg, pal.rowSpacerBg);
		} else if (onActivePage) {
			nvgFillColor(vg, alt ? pal.rowActiveOddBg : pal.rowActiveEvenBg);
		} else {
			nvgFillColor(vg, alt ? pal.rowOddBg : pal.rowEvenBg);
		}
		nvgFill(vg);

		// Subtle hover tint so clicking a row to edit its name / button mode feels tactile
		if (rowHovered) {
			nvgBeginPath(vg);
			nvgRect(vg, 26.f, 0.f, 144.f, box.size.y);
			nvgFillColor(vg, pal.dark ? nvgRGBA(0xff, 0xff, 0xff, 0x0e) : nvgRGBA(0x00, 0x00, 0x00, 0x0c));
			nvgFill(vg);
		}

		// Vertical parameter-value meter bar on the left edge (bright cyan for active hardware page)
		if (!isSpacer) {
			float normVal = module ? 0.f : previewNormValue;
			if (module && paramId >= 0 && APP && APP->engine) {
				if (const AssociatedDevice* dev = module->getActiveDevice()) {
					if (engine::Module* target = APP->engine->getModule(dev->moduleId)) {
						if (paramId < static_cast<int>(target->paramQuantities.size())) {
							if (engine::ParamQuantity* pq = target->paramQuantities[static_cast<size_t>(paramId)]) {
								if (pq->isBounded()) {
									normVal = math::clamp(pq->getScaledValue(), 0.f, 1.f);
								}
							}
						}
					}
				}
			}

			float barX = 0.f;
			float barY = 1.f;
			float barW = 3.5f;
			float barH = box.size.y - 2.f;

			// Subtle track background
			nvgBeginPath(vg);
			nvgRect(vg, barX, barY, barW, barH);
			nvgFillColor(vg, pal.dark
				? (onActivePage ? nvgRGB(0x1e, 0x35, 0x45) : nvgRGB(0x1c, 0x22, 0x2c))
				: (onActivePage ? nvgRGB(0xba, 0xdd, 0xf2) : nvgRGB(0xd5, 0xdc, 0xe6)));
			nvgFill(vg);

			// Live bottom-up fill reflecting current parameter value
			float fillH = normVal * barH;
			if (fillH > 0.5f) {
				nvgBeginPath(vg);
				nvgRect(vg, barX, barY + (barH - fillH), barW, fillH);
				nvgFillColor(vg, !visible
					? pal.badgeHiddenText
					: (onActivePage ? pal.rowActiveBar : pal.badgeIdleText));
				nvgFill(vg);
			}
		} else if (onActivePage) {
			// Spacer on active page keeps a subtle full-height active-page indicator
			nvgBeginPath(vg);
			nvgRect(vg, 0.f, 1.f, 3.5f, box.size.y - 2.f);
			nvgFillColor(vg, pal.badgeHiddenText);
			nvgFill(vg);
		}

		// Page.Strip badge (e.g. "1.1" .. "2.4")
		std::string badge = "--";
		if (visibleOrderIndex >= 0) {
			int pg = (visibleOrderIndex / kStripCount) + 1;
			int st = (visibleOrderIndex % kStripCount) + 1;
			badge = std::to_string(pg) + "." + std::to_string(st);
		}

		nvgFontFaceId(vg, APP->window->uiFont->handle);
		nvgFontSize(vg, 10.5f);
		nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
		nvgFillColor(vg, visible ? (onActivePage ? pal.badgeActiveText : pal.badgeIdleText) : pal.badgeHiddenText);
		nvgText(vg, 29.f, box.size.y * 0.5f + 0.5f, badge.c_str(), nullptr);

		// Parameter name (crisp 11.5pt readable text) - intersect with ScrollWidget's scissor!
		nvgSave(vg);
		nvgIntersectScissor(vg, 52.f, 0.f, 116.f, box.size.y);
		nvgFontSize(vg, 11.5f);
		if (isSpacer) {
			if (customLabel.empty()) {
				nvgFillColor(vg, pal.paramHiddenText);
				nvgText(vg, 53.f, box.size.y * 0.5f + 0.5f, "--- Spacer ---", nullptr);
			} else {
				std::string display = "-- " + customLabel + " --";
				nvgFillColor(vg, pal.badgeIdleText);
				nvgText(vg, 53.f, box.size.y * 0.5f + 0.5f, display.c_str(), nullptr);
			}
		} else {
			std::string display = customLabel.empty()
				? rawParamName
				: (customLabel + "  (" + rawParamName + ")");
			nvgFillColor(vg, visible ? pal.paramText : pal.paramHiddenText);
			nvgText(vg, 53.f, box.size.y * 0.5f + 0.5f, display.c_str(), nullptr);
		}
		nvgRestore(vg);

		OpaqueWidget::draw(args);
	}
};

struct ParamListScrollWidget : ui::ScrollWidget {
	McuBridge* module = nullptr;
	uint64_t builtVersion = 0;

	void populateBrowserPreview() {
		container->clearChildren();
		struct DemoRow {
			const char* name;
			const char* custom;
			bool visible;
			bool isSpacer;
			float val;
		};
		static const DemoRow kDemo[] = {
			{"Engine", "", true, false, 0.65f},
			{"Frequency", "Freq", true, false, 0.52f},
			{"Harmonics", "", true, false, 0.78f},
			{"Timbre", "", true, false, 0.44f},
			{"Morph", "", true, false, 0.60f},
			{"Spacer", "Mod", true, true, 0.0f},
			{"FM Amount", "FM Amt", true, false, 0.30f},
			{"Level", "", true, false, 0.85f},
			{"Timbre CV", "", false, false, 0.25f},
			{"Trigger", "", true, false, 0.0f},
		};
		float y = 0.f;
		int visCounter = 0;
		for (size_t i = 0; i < sizeof(kDemo) / sizeof(kDemo[0]); ++i) {
			ParamSlot slot;
			slot.paramId = kDemo[i].isSpacer ? -1 : static_cast<int>(i);
			slot.visible = kDemo[i].visible;
			slot.isSpacer = kDemo[i].isSpacer;
			slot.customLabel = kDemo[i].custom;
			int visIdx = slot.visible ? visCounter++ : -1;
			ParamRowWidget* row = new ParamRowWidget(nullptr, i, visIdx, slot, kDemo[i].name);
			row->previewNormValue = kDemo[i].val;
			row->previewOnActivePage = (visIdx >= 0 && visIdx < kStripCount);
			row->box.pos = math::Vec(0.f, y);
			container->addChild(row);
			y += row->box.size.y;
		}
	}

	void rebuild() {
		container->clearChildren();
		if (!module) {
			populateBrowserPreview();
			return;
		}
		builtVersion = module->uiVersion;

		AssociatedDevice* dev = module->getActiveDevice();
		if (!dev || !APP || !APP->engine)
			return;
		engine::Module* target = APP->engine->getModule(dev->moduleId);
		if (!target)
			return;

		float y = 0.f;
		int visCounter = 0;
		for (size_t i = 0; i < dev->profile.slots.size(); ++i) {
			const ParamSlot& slot = dev->profile.slots[i];
			int visIdx = slot.visible ? visCounter++ : -1;

			std::string liveName = "Spacer";
			if (!slot.isSpacer) {
				if (slot.paramId >= 0 && slot.paramId < static_cast<int>(target->paramQuantities.size()) &&
					target->paramQuantities[static_cast<size_t>(slot.paramId)]) {
					liveName = target->paramQuantities[static_cast<size_t>(slot.paramId)]->getLabel();
				}
				if (liveName.empty()) {
					liveName = "Param " + std::to_string(slot.paramId + 1);
				}
			}

			ParamRowWidget* row = new ParamRowWidget(module, i, visIdx, slot, liveName);
			row->box.pos = math::Vec(0.f, y);
			container->addChild(row);
			y += row->box.size.y;
		}
	}

	void step() override {
		if (module && module->uiVersion != builtVersion) {
			rebuild();
		}
		ScrollWidget::step();
	}
};

/**
 * Non-interactive rack overlay attached to APP->scene->rack so the controlled module
 * stays highlighted even when McuBridge itself is scrolled off-screen.
 * Safely detaches in both ~TargetHighlightOverlay() and ~McuBridgeWidget().
 */
struct TargetHighlightOverlay : widget::TransparentWidget {
	McuBridge* module = nullptr;
	TargetHighlightOverlay** ownerSlot = nullptr;
	static float pad() { return 5.f; }

	~TargetHighlightOverlay() override {
		if (ownerSlot && *ownerSlot == this) {
			*ownerSlot = nullptr;
		}
	}

	void drawLayer(const DrawArgs& args, int layer) override {
		if (layer != 1 || !visible || !module)
			return;
		NVGcontext* vg = args.vg;

		// Brief ease-out pulse right after switching to a module (0.75 s)
		double elapsed = system::getTime() - module->lastDeviceSwitchTime;
		float pulse = (elapsed >= 0.0 && elapsed < 0.75)
			? static_cast<float>(1.0 - (elapsed / 0.75))
			: 0.f;
		pulse = pulse * pulse; // smooth ease-out

		float x = pad();
		float y = pad();
		float w = box.size.x - 2.f * pad();
		float h = box.size.y - 2.f * pad();
		if (w <= 4.f || h <= 4.f)
			return;

		nvgSave(vg);

		// Expanding soft glow ring during the brief switch pulse
		if (pulse > 0.01f) {
			float expand = (1.f - pulse) * 4.f;
			nvgBeginPath(vg);
			nvgRoundedRect(vg, x - expand, y - expand, w + 2.f * expand, h + 2.f * expand, 4.f);
			nvgStrokeColor(vg, nvgRGBA(0x38, 0xbd, 0xf8, static_cast<unsigned char>(pulse * 190.f)));
			nvgStrokeWidth(vg, 2.f + pulse * 2.5f);
			nvgStroke(vg);
		}

		// Clean thin perimeter border around the controlled module
		nvgBeginPath(vg);
		nvgRoundedRect(vg, x - 1.f, y - 1.f, w + 2.f, h + 2.f, 2.5f);
		nvgStrokeColor(vg, nvgRGBA(0x06, 0xb6, 0xd4, static_cast<unsigned char>(115 + pulse * 120.f)));
		nvgStrokeWidth(vg, 1.5f);
		nvgStroke(vg);

		// Crisp L-shaped corner brackets for immediate visual identification
		float arm = std::min(14.f, std::min(w, h) * 0.25f);
		nvgBeginPath(vg);
		// Top-left
		nvgMoveTo(vg, x - 1.f, y - 1.f + arm);
		nvgLineTo(vg, x - 1.f, y - 1.f);
		nvgLineTo(vg, x - 1.f + arm, y - 1.f);
		// Top-right
		nvgMoveTo(vg, x + w + 1.f - arm, y - 1.f);
		nvgLineTo(vg, x + w + 1.f, y - 1.f);
		nvgLineTo(vg, x + w + 1.f, y - 1.f + arm);
		// Bottom-left
		nvgMoveTo(vg, x - 1.f, y + h + 1.f - arm);
		nvgLineTo(vg, x - 1.f, y + h + 1.f);
		nvgLineTo(vg, x - 1.f + arm, y + h + 1.f);
		// Bottom-right
		nvgMoveTo(vg, x + w + 1.f - arm, y + h + 1.f);
		nvgLineTo(vg, x + w + 1.f, y + h + 1.f);
		nvgLineTo(vg, x + w + 1.f, y + h + 1.f - arm);

		nvgStrokeColor(vg, nvgRGBA(0x38, 0xbd, 0xf8, static_cast<unsigned char>(215 + pulse * 40.f)));
		nvgStrokeWidth(vg, 2.6f);
		nvgLineCap(vg, NVG_ROUND);
		nvgLineJoin(vg, NVG_ROUND);
		nvgStroke(vg);

		nvgRestore(vg);
	}
};

/**
 * Full-rack interactive overlay active only while PickMode::Single or PickMode::Multi is on.
 * Intercepts left-clicks across the rack so clicking modules adds them cleanly without
 * accidentally dragging modules or tweaking knobs, while letting scroll/zoom and middle-click pan through.
 * Right-click, Escape, Enter, or clicking MCU Bridge itself exits pick mode cleanly.
 */
struct RackPickOverlay : widget::Widget {
	McuBridge* module = nullptr;
	RackPickOverlay** ownerSlot = nullptr;
	math::Vec hoverRackPos = math::Vec(-10000.f, -10000.f);
	bool hasHoverPos = false;

	~RackPickOverlay() override {
		if (ownerSlot && *ownerSlot == this) {
			*ownerSlot = nullptr;
		}
	}

	app::ModuleWidget* findModuleAt(math::Vec rackPos) const {
		if (!APP || !APP->scene || !APP->scene->rack)
			return nullptr;
		for (app::ModuleWidget* candidate : APP->scene->rack->getModules()) {
			if (candidate && candidate->box.contains(rackPos)) {
				return candidate;
			}
		}
		return nullptr;
	}

	void onHover(const HoverEvent& e) override {
		if (!visible || !module || !module->isPicking())
			return;
		hoverRackPos = e.pos;
		hasHoverPos = true;
		e.consume(this);
	}

	void onLeave(const LeaveEvent& e) override {
		hasHoverPos = false;
	}

	void onHoverKey(const HoverKeyEvent& e) override {
		if (!visible || !module || !module->isPicking())
			return;
		if (e.action == GLFW_PRESS &&
			(e.key == GLFW_KEY_ESCAPE || e.key == GLFW_KEY_ENTER || e.key == GLFW_KEY_KP_ENTER)) {
			module->pickMode = PickMode::None;
			e.consume(this);
		}
	}

	void onButton(const ButtonEvent& e) override {
		if (!visible || !module || !module->isPicking())
			return;

		// Let middle-click rack panning pass straight through
		if (e.button == GLFW_MOUSE_BUTTON_MIDDLE)
			return;

		// Right-click anywhere exits pick mode cleanly
		if (e.button == GLFW_MOUSE_BUTTON_RIGHT) {
			if (e.action == GLFW_PRESS) {
				module->pickMode = PickMode::None;
			}
			e.consume(this);
			return;
		}

		if (e.button == GLFW_MOUSE_BUTTON_LEFT) {
			e.consume(this);
			if (e.action != GLFW_PRESS)
				return;

			hoverRackPos = e.pos;
			hasHoverPos = true;

			app::ModuleWidget* mw = findModuleAt(e.pos);
			if (!mw || !mw->module) {
				// In Single mode clicking empty rack cancels; in Multi mode ignore misclicks
				if (module->pickMode == PickMode::Single) {
					module->pickMode = PickMode::None;
				}
				return;
			}

			// Clicking MCU Bridge itself (including its '+' button) exits pick mode
			if (mw->module->id == module->id) {
				module->pickMode = PickMode::None;
				return;
			}

			// Ignore blank panels / modules without parameters
			if (mw->module->paramQuantities.empty()) {
				return;
			}

			if (module->pickMode == PickMode::Single) {
				module->addOrSelectModule(mw->module->id, /*autoAdjacent=*/false, /*selectIfAdded=*/true, /*suppressFocus=*/false);
				module->pickMode = PickMode::None;
			} else {
				// Multi-Add mode: add module without panning the rack viewport, and stay in Multi mode
				bool selectFirst = (module->activeDeviceIdx < 0);
				module->addOrSelectModule(mw->module->id, /*autoAdjacent=*/false, /*selectIfAdded=*/selectFirst, /*suppressFocus=*/true);
			}
		}
	}

	void drawBadge(NVGcontext* vg, float x, float y, const std::string& text, NVGcolor bg, NVGcolor fg) const {
		if (!APP || !APP->window || !APP->window->uiFont)
			return;
		nvgFontFaceId(vg, APP->window->uiFont->handle);
		nvgFontSize(vg, 10.5f);
		nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
		float bounds[4] = {};
		nvgTextBounds(vg, 0.f, 0.f, text.c_str(), nullptr, bounds);
		float padX = 5.f;
		float w = (bounds[2] - bounds[0]) + padX * 2.f;
		float h = 16.f;

		nvgBeginPath(vg);
		nvgRoundedRect(vg, x, y, w, h, 3.f);
		nvgFillColor(vg, bg);
		nvgFill(vg);

		nvgFillColor(vg, fg);
		nvgText(vg, x + padX, y + h * 0.5f + 0.5f, text.c_str(), nullptr);
	}

	void drawLayer(const DrawArgs& args, int layer) override {
		if (layer != 1 || !visible || !module || !module->isPicking())
			return;
		if (!APP || !APP->scene || !APP->scene->rack)
			return;

		NVGcontext* vg = args.vg;
		nvgSave(vg);

		// 1. Highlight all already-associated modules with emerald outlines + #N index badges
		for (size_t i = 0; i < module->devices.size(); ++i) {
			app::ModuleWidget* mw = APP->scene->rack->getModule(module->devices[i].moduleId);
			if (!mw)
				continue;
			const math::Rect& r = mw->box;
			nvgBeginPath(vg);
			nvgRoundedRect(vg, r.pos.x + 1.f, r.pos.y + 1.f, r.size.x - 2.f, r.size.y - 2.f, 3.f);
			nvgFillColor(vg, nvgRGBA(0x10, 0xb9, 0x81, 24));
			nvgFill(vg);
			nvgStrokeColor(vg, nvgRGBA(0x10, 0xb9, 0x81, 210));
			nvgStrokeWidth(vg, 2.f);
			nvgStroke(vg);

			drawBadge(vg, r.pos.x + 4.f, r.pos.y + 4.f,
				"#" + std::to_string(i + 1),
				nvgRGBA(0x05, 0x96, 0x69, 235), nvgRGB(0xff, 0xff, 0xff));
		}

		// 2. Highlight currently hovered module under the cursor
		if (hasHoverPos) {
			if (app::ModuleWidget* hovered = findModuleAt(hoverRackPos)) {
				if (hovered->module) {
					const math::Rect& r = hovered->box;
					if (hovered->module->id == module->id) {
						nvgBeginPath(vg);
						nvgRoundedRect(vg, r.pos.x + 1.f, r.pos.y + 1.f, r.size.x - 2.f, r.size.y - 2.f, 3.f);
						nvgStrokeColor(vg, nvgRGBA(0xf5, 0x9e, 0x0b, 220));
						nvgStrokeWidth(vg, 2.2f);
						nvgStroke(vg);
						drawBadge(vg, r.pos.x + 4.f, r.pos.y + 4.f,
							"Done", nvgRGBA(0xd9, 0x77, 0x06, 235), nvgRGB(0xff, 0xff, 0xff));
					} else if (hovered->module->paramQuantities.empty()) {
						nvgBeginPath(vg);
						nvgRoundedRect(vg, r.pos.x + 1.f, r.pos.y + 1.f, r.size.x - 2.f, r.size.y - 2.f, 3.f);
						nvgStrokeColor(vg, nvgRGBA(0x94, 0xa3, 0xb8, 160));
						nvgStrokeWidth(vg, 1.5f);
						nvgStroke(vg);
						drawBadge(vg, r.pos.x + 4.f, r.pos.y + 4.f,
							"No params", nvgRGBA(0x47, 0x55, 0x69, 220), nvgRGB(0xe2, 0xe8, 0xf0));
					} else {
						int existingIdx = module->findDeviceIndex(hovered->module->id);
						if (existingIdx >= 0) {
							nvgBeginPath(vg);
							nvgRoundedRect(vg, r.pos.x + 1.f, r.pos.y + 1.f, r.size.x - 2.f, r.size.y - 2.f, 3.f);
							nvgFillColor(vg, nvgRGBA(0x38, 0xbd, 0xf8, 32));
							nvgFill(vg);
							nvgStrokeColor(vg, nvgRGBA(0x38, 0xbd, 0xf8, 240));
							nvgStrokeWidth(vg, 2.6f);
							nvgStroke(vg);
							drawBadge(vg, r.pos.x + 4.f, r.pos.y + 4.f,
								"Added #" + std::to_string(existingIdx + 1),
								nvgRGBA(0x02, 0x84, 0xc7, 240), nvgRGB(0xff, 0xff, 0xff));
						} else {
							nvgBeginPath(vg);
							nvgRoundedRect(vg, r.pos.x + 1.f, r.pos.y + 1.f, r.size.x - 2.f, r.size.y - 2.f, 3.f);
							nvgFillColor(vg, nvgRGBA(0xf5, 0x9e, 0x0b, 38));
							nvgFill(vg);
							nvgStrokeColor(vg, nvgRGBA(0xf5, 0x9e, 0x0b, 245));
							nvgStrokeWidth(vg, 2.8f);
							nvgStroke(vg);
							drawBadge(vg, r.pos.x + 4.f, r.pos.y + 4.f,
								"+ Add", nvgRGBA(0xd9, 0x77, 0x06, 245), nvgRGB(0xff, 0xff, 0xff));
						}
					}
				}
			}
		}

		nvgRestore(vg);
	}
};

struct McuBridgeWidget : app::ModuleWidget {
	McuBridge* bridgeModule = nullptr;
	TargetHighlightOverlay* highlightOverlay = nullptr;
	RackPickOverlay* pickOverlay = nullptr;

	uint64_t lastHandledSwitchSeq = 0;
	bool scrollAnimActive = false;
	double scrollAnimStartTime = 0.0;
	math::Vec scrollStartOffset;
	math::Vec scrollTargetOffset;
	math::Vec lastAppliedScrollOffset;

	~McuBridgeWidget() override {
		if (pickOverlay) {
			RackPickOverlay* ov = pickOverlay;
			pickOverlay = nullptr;
			ov->ownerSlot = nullptr;
			if (ov->parent) {
				ov->parent->removeChild(ov);
			}
			delete ov;
		}
		if (highlightOverlay) {
			TargetHighlightOverlay* ov = highlightOverlay;
			highlightOverlay = nullptr;
			ov->ownerSlot = nullptr;
			if (ov->parent) {
				ov->parent->removeChild(ov);
			}
			delete ov;
		}
	}

	explicit McuBridgeWidget(McuBridge* module) : bridgeModule(module) {
		setModule(module);

		McuBridgePanel* panel = new McuBridgePanel();
		panel->initThemes(
			module,
			APP->window->loadSvg(asset::plugin(pluginInstance, "res/McuBridgeLight.svg")),
			APP->window->loadSvg(asset::plugin(pluginInstance, "res/McuBridge.svg")));
		setPanel(panel);

		// Corner screws
		addChild(createWidget<ScrewSilver>(math::Vec(RACK_GRID_WIDTH, 0)));
		addChild(createWidget<ScrewSilver>(math::Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0)));
		addChild(createWidget<ScrewSilver>(math::Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
		addChild(createWidget<ScrewSilver>(math::Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));

		// 1. Header MIDI status pill (click for quick MIDI IN / OUT menu)
		MidiStatusPill* midiPill = new MidiStatusPill();
		midiPill->box.pos = math::Vec(159.f, 5.f);
		midiPill->box.size = math::Vec(48.f, 18.f);
		midiPill->module = module;
		addChild(midiPill);

		// 2. Device Selector Bar (y = 33..59, 16HP = 240px width, 8px margins)
		FlatButton* prevDevBtn = new FlatButton();
		prevDevBtn->module = module;
		prevDevBtn->box.pos = math::Vec(8.f, 33.f);
		prevDevBtn->box.size = math::Vec(21.f, 26.f);
		prevDevBtn->fontSize = 12.5f;
		prevDevBtn->label = "<";
		prevDevBtn->onClick = [module]() {
			if (module) module->stepDevice(-1);
		};
		addChild(prevDevBtn);

		FlatButton* devMenuBtn = new FlatButton();
		devMenuBtn->module = module;
		devMenuBtn->box.pos = math::Vec(32.f, 33.f);
		devMenuBtn->box.size = math::Vec(130.f, 26.f);
		devMenuBtn->fontSize = 11.5f;
		devMenuBtn->dynamicLabelFn = [module]() -> std::string {
			if (!module) return "Twist VCO (1/1)";
			if (const AssociatedDevice* dev = module->getActiveDevice()) {
				std::string name = dev->profile.modelSlug.empty() ? dev->profile.displayName : dev->profile.modelSlug;
				return name + " (" + std::to_string(module->activeDeviceIdx + 1) + "/" + std::to_string(module->devices.size()) + ")";
			}
			return "No Device";
		};
		devMenuBtn->onClick = [module]() {
			if (!module) return;
			ui::Menu* menu = createMenu();
			menu->addChild(createMenuLabel("Associated Devices"));
			if (module->devices.empty()) {
				menu->addChild(createMenuLabel("  (none yet)"));
			} else {
				for (size_t i = 0; i < module->devices.size(); ++i) {
					const AssociatedDevice& dev = module->devices[i];
					std::string title = std::to_string(i + 1) + ". " + dev.profile.displayName;
					std::string right = dev.autoAdjacent ? "[Adj]" : "";
					menu->addChild(createCheckMenuItem(title, right,
						[module, i]() { return module->activeDeviceIdx == static_cast<int>(i); },
						[module, i]() { module->selectDevice(static_cast<int>(i)); }
					));
				}
			}

			if (module->devices.size() > 1) {
				menu->addChild(new ui::MenuSeparator());
				int activeIdx = module->activeDeviceIdx;
				int count = static_cast<int>(module->devices.size());
				menu->addChild(createMenuItem("Move Active Device Up", "▲",
					[module, activeIdx]() {
						module->moveDevice(activeIdx, activeIdx - 1);
					},
					/*disabled=*/(activeIdx <= 0)
				));
				menu->addChild(createMenuItem("Move Active Device Down", "▼",
					[module, activeIdx]() {
						module->moveDevice(activeIdx, activeIdx + 1);
					},
					/*disabled=*/(activeIdx < 0 || activeIdx + 1 >= count)
				));
				menu->addChild(createSubmenuItem("Reorder Devices", "", [module](ui::Menu* sub) {
					int n = static_cast<int>(module->devices.size());
					for (int i = 0; i < n; ++i) {
						const AssociatedDevice& dev = module->devices[static_cast<size_t>(i)];
						std::string title = std::to_string(i + 1) + ". " + dev.profile.displayName;
						sub->addChild(createSubmenuItem(title, "", [module, i, n](ui::Menu* itemSub) {
							itemSub->addChild(createMenuItem("Move Up", "▲",
								[module, i]() { module->moveDevice(i, i - 1); },
								i <= 0
							));
							itemSub->addChild(createMenuItem("Move Down", "▼",
								[module, i]() { module->moveDevice(i, i + 1); },
								i + 1 >= n
							));
							itemSub->addChild(createMenuItem("Move to First", "",
								[module, i]() { module->moveDevice(i, 0); },
								i <= 0
							));
							itemSub->addChild(createMenuItem("Move to Last", "",
								[module, i, n]() { module->moveDevice(i, n - 1); },
								i + 1 >= n
							));
							itemSub->addChild(new ui::MenuSeparator());
							itemSub->addChild(createMenuItem("Remove", "",
								[module, i]() { module->removeDeviceAt(i); }
							));
						}));
					}
					sub->addChild(new ui::MenuSeparator());
					sub->addChild(createMenuItem("Sort by Rack Position", "", [module]() {
						module->sortDevicesByRackPosition();
					}));
				}));
			}

			menu->addChild(new ui::MenuSeparator());
			menu->addChild(createBoolMenuItem("Add Multiple Devices...", "Shift++",
				[module]() { return module->pickMode == PickMode::Multi; },
				[module](bool val) {
					module->pickMode = val ? PickMode::Multi : PickMode::None;
				}
			));
			menu->addChild(createSubmenuItem("Add Module from Patch", "", [module](ui::Menu* sub) {
				if (!APP || !APP->engine) return;
				std::vector<int64_t> ids = module->getPatchControllableModuleIds();
				if (ids.empty()) {
					sub->addChild(createMenuLabel("  (no controllable modules)"));
					return;
				}
				sub->addChild(createMenuItem(
					"All Modules (" + std::to_string(ids.size()) + ")", "",
					[module]() { module->addAllModulesFromPatch(); }
				));
				sub->addChild(new ui::MenuSeparator());
				for (int64_t mid : ids) {
					engine::Module* m = APP->engine->getModule(mid);
					if (!m) continue;
					std::string name = getModuleDisplayName(m) + " (" + std::to_string(m->paramQuantities.size()) + "p)";
					std::string right = (module->findDeviceIndex(mid) >= 0) ? "✓" : "";
					sub->addChild(createMenuItem(name, right, [module, mid]() {
						module->addOrSelectModule(mid, false, true);
					}));
				}
			}));
			if (!module->devices.empty()) {
				menu->addChild(createMenuItem("Focus Active Module in Rack", "", [module]() {
					module->notifyDeviceSwitched(/*forceFocus=*/true);
				}));
				menu->addChild(createMenuItem("Remove All Devices", "", [module]() {
					module->removeAllDevices();
				}));
			}
		};
		addChild(devMenuBtn);

		FlatButton* nextDevBtn = new FlatButton();
		nextDevBtn->module = module;
		nextDevBtn->box.pos = math::Vec(165.f, 33.f);
		nextDevBtn->box.size = math::Vec(21.f, 26.f);
		nextDevBtn->fontSize = 12.5f;
		nextDevBtn->label = ">";
		nextDevBtn->onClick = [module]() {
			if (module) module->stepDevice(+1);
		};
		addChild(nextDevBtn);

		ModulePickButton* pickBtn = new ModulePickButton();
		pickBtn->module = module;
		pickBtn->box.pos = math::Vec(189.f, 33.f);
		pickBtn->box.size = math::Vec(20.f, 26.f);
		addChild(pickBtn);

		FlatButton* delDevBtn = new FlatButton();
		delDevBtn->module = module;
		delDevBtn->box.pos = math::Vec(212.f, 33.f);
		delDevBtn->box.size = math::Vec(20.f, 26.f);
		delDevBtn->fontSize = 12.5f;
		delDevBtn->label = "×";
		delDevBtn->style = ButtonStyle::Danger;
		delDevBtn->onClick = [module]() {
			if (module && module->activeDeviceIdx >= 0) {
				module->removeDeviceAt(module->activeDeviceIdx);
			}
		};
		addChild(delDevBtn);

		// 3. Page & Mode Navigation Bar (y = 65..88, large 11.5pt text)
		FlatButton* pgPrevBtn = new FlatButton();
		pgPrevBtn->module = module;
		pgPrevBtn->box.pos = math::Vec(8.f, 65.f);
		pgPrevBtn->box.size = math::Vec(24.f, 23.f);
		pgPrevBtn->fontSize = 12.f;
		pgPrevBtn->label = "<";
		pgPrevBtn->onClick = [module]() {
			if (module) module->stepPage(-1);
		};
		addChild(pgPrevBtn);

		PageStatusWidget* pageStatus = new PageStatusWidget();
		pageStatus->box.pos = math::Vec(36.f, 65.f);
		pageStatus->box.size = math::Vec(168.f, 23.f);
		pageStatus->module = module;
		addChild(pageStatus);

		FlatButton* pgNextBtn = new FlatButton();
		pgNextBtn->module = module;
		pgNextBtn->box.pos = math::Vec(208.f, 65.f);
		pgNextBtn->box.size = math::Vec(24.f, 23.f);
		pgNextBtn->fontSize = 12.f;
		pgNextBtn->label = ">";
		pgNextBtn->onClick = [module]() {
			if (module) module->stepPage(+1);
		};
		addChild(pgNextBtn);

		// 4. Spacious Scrollable Parameter List (y = 97..359, 26px rows, 11.5pt labels)
		ParamListScrollWidget* scroll = new ParamListScrollWidget();
		scroll->box.pos = math::Vec(8.f, 97.f);
		scroll->box.size = math::Vec(224.f, 262.f);
		scroll->module = module;
		if (!module) {
			scroll->populateBrowserPreview();
		}
		addChild(scroll);
	}

	void draw(const DrawArgs& args) override {
		ModuleWidget::draw(args);
		// NanoSVG does not render <text> elements in SVG panels, so draw header and .:nauta:. logo crisp in NanoVG.
		if (APP && APP->window && APP->window->uiFont) {
			ThemePalette pal = getThemePalette(bridgeModule);
			NVGcontext* vg = args.vg;
			nvgSave(vg);
			nvgFontFaceId(vg, APP->window->uiFont->handle);

			// Top header logo (compact 16HP): bridge-arch glyph + [MCU] pill + tracked BRIDGE wordmark
			// 1) Bridge-arch glyph (x = 33..47, y = 6..22)
			nvgBeginPath(vg);
			nvgMoveTo(vg, 34.f, 20.f);
			nvgLineTo(vg, 34.f, 14.f);
			nvgBezierTo(vg, 34.f, 7.5f, 46.f, 7.5f, 46.f, 14.f);
			nvgLineTo(vg, 46.f, 20.f);
			nvgStrokeColor(vg, pal.headerAccent);
			nvgStrokeWidth(vg, 1.6f);
			nvgStroke(vg);

			nvgBeginPath(vg);
			nvgMoveTo(vg, 32.f, 18.f);
			nvgLineTo(vg, 48.f, 18.f);
			nvgStrokeColor(vg, pal.headerText);
			nvgStrokeWidth(vg, 1.0f);
			nvgStroke(vg);

			nvgBeginPath(vg);
			nvgCircle(vg, 34.f, 18.f, 1.4f);
			nvgCircle(vg, 40.f, 9.2f, 1.5f);
			nvgCircle(vg, 46.f, 18.f, 1.4f);
			nvgFillColor(vg, pal.logoDotPrimary);
			nvgFill(vg);

			// 2) Bold inverted [MCU] pill badge
			nvgBeginPath(vg);
			nvgRoundedRect(vg, 51.f, 6.5f, 35.f, 15.f, 3.f);
			nvgFillColor(vg, pal.headerAccent);
			nvgFill(vg);

			nvgFontSize(vg, 10.f);
			nvgTextLetterSpacing(vg, 0.9f);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, pal.dark ? nvgRGB(0x0b, 0x11, 0x18) : nvgRGB(0xff, 0xff, 0xff));
			nvgText(vg, 69.f, 14.3f, "MCU", nullptr);

			// 3) Tracked uppercase "BRIDGE" wordmark + underline rule
			nvgFontSize(vg, 10.5f);
			nvgTextLetterSpacing(vg, 1.5f);
			nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, pal.headerText);
			float bBounds[4] = {};
			nvgTextBounds(vg, 90.f, 13.5f, "BRIDGE", nullptr, bBounds);
			nvgText(vg, 90.f, 13.5f, "BRIDGE", nullptr);

			nvgBeginPath(vg);
			nvgMoveTo(vg, 90.f, 20.5f);
			nvgLineTo(vg, bBounds[2], 20.5f);
			nvgStrokeColor(vg, pal.headerAccent);
			nvgStrokeWidth(vg, 1.1f);
			nvgStroke(vg);

			// Bottom faceplate: stylized ".:nauta:." brand logo between screws
			float cx = box.size.x * 0.5f;
			float cy = box.size.y - 9.5f;

			nvgFontSize(vg, 11.5f);
			nvgTextLetterSpacing(vg, 1.4f);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			float bounds[4] = {};
			nvgTextBounds(vg, cx, cy, "nauta", nullptr, bounds);
			float wordHalfW = (bounds[2] - bounds[0]) * 0.5f;

			// Subtle flanking horizontal hairlines
			nvgBeginPath(vg);
			nvgMoveTo(vg, 38.f, cy);
			nvgLineTo(vg, cx - wordHalfW - 20.f, cy);
			nvgMoveTo(vg, cx + wordHalfW + 20.f, cy);
			nvgLineTo(vg, box.size.x - 38.f, cy);
			nvgStrokeColor(vg, pal.logoLine);
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);

			// Crisp ".:" and ":." geometric dot motifs flanking "nauta"
			float lx = cx - wordHalfW - 7.f;
			float rx = cx + wordHalfW + 7.f;

			nvgBeginPath(vg);
			nvgCircle(vg, lx - 5.5f, cy + 2.4f, 1.35f);
			nvgFillColor(vg, pal.logoDotSecondary);
			nvgFill(vg);

			nvgBeginPath(vg);
			nvgCircle(vg, lx, cy - 2.2f, 1.35f);
			nvgCircle(vg, lx, cy + 2.4f, 1.35f);
			nvgFillColor(vg, pal.logoDotPrimary);
			nvgFill(vg);

			nvgBeginPath(vg);
			nvgCircle(vg, rx, cy - 2.2f, 1.35f);
			nvgCircle(vg, rx, cy + 2.4f, 1.35f);
			nvgFillColor(vg, pal.logoDotPrimary);
			nvgFill(vg);

			nvgBeginPath(vg);
			nvgCircle(vg, rx + 5.5f, cy + 2.4f, 1.35f);
			nvgFillColor(vg, pal.logoDotSecondary);
			nvgFill(vg);

			nvgFillColor(vg, pal.logoWord);
			nvgText(vg, cx + 0.5f, cy + 0.3f, "nauta", nullptr);

			nvgRestore(vg);
		}
	}

	void startSmoothFocus(app::ModuleWidget* targetMw, bool alwaysCenter) {
		if (!targetMw || !APP || !APP->scene || !APP->scene->rackScroll)
			return;
		app::RackScrollWidget* rs = APP->scene->rackScroll;
		if (!rs->container)
			return;

		math::Vec topLeft = targetMw->getRelativeOffset(math::Vec(0.f, 0.f), rs->container);
		math::Vec botRight = targetMw->getRelativeOffset(targetMw->box.size, rs->container);

		if (!alwaysCenter) {
			// Skip panning if the target module is already comfortably visible in the viewport
			const float margin = 20.f;
			math::Vec viewMin = rs->offset + math::Vec(margin, margin);
			math::Vec viewMax = rs->offset + rs->box.size - math::Vec(margin, margin);
			bool fullyVisible = (topLeft.x >= viewMin.x && botRight.x <= viewMax.x &&
				topLeft.y >= viewMin.y && botRight.y <= viewMax.y);
			if (fullyVisible) {
				scrollAnimActive = false;
				return;
			}
		}

		math::Vec center = (topLeft + botRight) * 0.5f;
		math::Vec desired = center - rs->box.size * 0.5f;
		math::Rect bound = rs->getContainerOffsetBound();
		desired.x = math::clamp(desired.x, bound.pos.x, bound.pos.x + bound.size.x);
		desired.y = math::clamp(desired.y, bound.pos.y, bound.pos.y + bound.size.y);

		scrollStartOffset = rs->offset;
		scrollTargetOffset = desired;
		lastAppliedScrollOffset = rs->offset;
		scrollAnimStartTime = system::getTime();
		scrollAnimActive = true;
	}

	void step() override {
		if (bridgeModule) {
			bridgeModule->stepFromUi();

			// Lazily attach the non-interactive rack highlight overlay so it works even when McuBridge is off-screen
			if (APP && APP->scene && APP->scene->rack) {
				if (!highlightOverlay) {
					highlightOverlay = new TargetHighlightOverlay();
					highlightOverlay->module = bridgeModule;
					highlightOverlay->ownerSlot = &highlightOverlay;
					highlightOverlay->visible = false;
					APP->scene->rack->addChild(highlightOverlay);
				}
				if (!pickOverlay) {
					pickOverlay = new RackPickOverlay();
					pickOverlay->module = bridgeModule;
					pickOverlay->ownerSlot = &pickOverlay;
					pickOverlay->visible = false;
					APP->scene->rack->addChild(pickOverlay);
				}

				if (bridgeModule->isPicking()) {
					pickOverlay->box = math::Rect(math::Vec(0.f, 0.f), APP->scene->rack->box.size);
					pickOverlay->visible = true;
				} else {
					pickOverlay->visible = false;
				}

				const AssociatedDevice* dev = bridgeModule->getActiveDevice();
				app::ModuleWidget* targetMw = (dev && !bridgeModule->deviceSelectMode)
					? APP->scene->rack->getModule(dev->moduleId)
					: nullptr;

				if (targetMw && bridgeModule->highlightControlledModule && !bridgeModule->isPicking()) {
					float p = TargetHighlightOverlay::pad();
					highlightOverlay->box = targetMw->box.grow(math::Vec(p, p));
					highlightOverlay->visible = true;
				} else {
					highlightOverlay->visible = false;
				}

				// Handle device-switch viewport focus
				if (bridgeModule->deviceSwitchSeq != lastHandledSwitchSeq) {
					lastHandledSwitchSeq = bridgeModule->deviceSwitchSeq;
					bool forced = bridgeModule->forceFocusNextSwitch;
					bridgeModule->forceFocusNextSwitch = false;
					if (targetMw && (forced || bridgeModule->focusMode != FocusMode::Off)) {
						bool alwaysCenter = forced || (bridgeModule->focusMode == FocusMode::AlwaysCenter);
						startSmoothFocus(targetMw, alwaysCenter);
					}
				}

				// Advance smooth ease-out pan animation (cancels immediately if user scrolls manually)
				if (scrollAnimActive && APP->scene->rackScroll) {
					app::RackScrollWidget* rs = APP->scene->rackScroll;
					if (rs->offset.minus(lastAppliedScrollOffset).norm() > 2.f) {
						scrollAnimActive = false;
					} else {
						double elapsed = system::getTime() - scrollAnimStartTime;
						const double duration = 0.22;
						if (elapsed >= duration) {
							rs->offset = scrollTargetOffset;
							lastAppliedScrollOffset = rs->offset;
							scrollAnimActive = false;
						} else {
							float t = static_cast<float>(elapsed / duration);
							float ease = 1.f - (1.f - t) * (1.f - t) * (1.f - t); // cubic ease-out
							rs->offset = scrollStartOffset.plus(scrollTargetOffset.minus(scrollStartOffset).mult(ease));
							lastAppliedScrollOffset = rs->offset;
						}
					}
				}
			}
		}
		ModuleWidget::step();
	}

	void appendContextMenu(ui::Menu* menu) override {
		McuBridge* mod = bridgeModule;
		if (!mod)
			return;

		menu->addChild(new ui::MenuSeparator());
		menu->addChild(createMenuLabel("MIDI Connection"));

		menu->addChild(createSubmenuItem("MIDI Input",
			mod->midiInput.getDevice() ? mod->midiInput.getDeviceName(mod->midiInput.getDeviceId()) : "(None)",
			[mod](ui::Menu* sub) { app::appendMidiMenu(sub, &mod->midiInput); }
		));
		menu->addChild(createSubmenuItem("MIDI Output",
			mod->midiOutput.getDevice() ? mod->midiOutput.getDeviceName(mod->midiOutput.getDeviceId()) : "(None)",
			[mod](ui::Menu* sub) { app::appendMidiMenu(sub, &mod->midiOutput); }
		));
		menu->addChild(createMenuItem("Force Full Hardware Sync", "", [mod]() {
			if (mod->protocol) mod->protocol->forceFullSync();
			mod->immediateFlushNeeded = true;
		}));

		menu->addChild(new ui::MenuSeparator());
		menu->addChild(createMenuLabel("Active Module Layout"));

		menu->addChild(createMenuItem("Show All Parameters", "", [mod]() {
			if (AssociatedDevice* dev = mod->getActiveDevice()) {
				for (size_t i = 0; i < dev->profile.slots.size(); ++i)
					dev->profile.slots[i].visible = true;
				mod->onProfileEdited();
			}
		}));
		menu->addChild(createMenuItem("Hide All Parameters", "", [mod]() {
			if (AssociatedDevice* dev = mod->getActiveDevice()) {
				for (size_t i = 0; i < dev->profile.slots.size(); ++i)
					dev->profile.slots[i].visible = false;
				mod->onProfileEdited();
			}
		}));
		menu->addChild(createMenuItem("Append Spacer", "", [mod]() {
			if (AssociatedDevice* dev = mod->getActiveDevice()) {
				dev->profile.insertSpacer(dev->profile.slots.size());
				mod->onProfileEdited();
			}
		}));
		menu->addChild(createMenuItem("Remove All Spacers", "", [mod]() {
			if (AssociatedDevice* dev = mod->getActiveDevice()) {
				bool changed = false;
				for (size_t i = dev->profile.slots.size(); i-- > 0;) {
					if (dev->profile.slots[i].isSpacer) {
						dev->profile.removeSpacer(i);
						changed = true;
					}
				}
				if (changed) {
					mod->onProfileEdited();
				}
			}
		}));
		menu->addChild(createMenuItem("Reset Layout to Default", "", [mod]() {
			mod->resetActiveProfileToDefaults();
		}));
		menu->addChild(createBoolPtrMenuItem("Auto-save module layouts", "", &mod->autoSaveProfiles));

		menu->addChild(new ui::MenuSeparator());
		menu->addChild(createMenuLabel("Display & Behavior"));

		menu->addChild(createIndexSubmenuItem("Panel Theme",
			{"Follow Rack", "Dark", "Light"},
			[mod]() -> size_t {
				return static_cast<size_t>(mod->themeMode);
			},
			[mod](size_t idx) {
				if (idx <= 2) {
					mod->themeMode = static_cast<ThemeMode>(idx);
				}
			}
		));
		menu->addChild(createBoolMenuItem("Show parameter indicators on target", "",
			[mod]() { return mod->showParamIndicators; },
			[mod](bool val) {
				mod->showParamIndicators = val;
				mod->refreshParamHandles();
			}
		));
		menu->addChild(createBoolPtrMenuItem("Highlight controlled module", "", &mod->highlightControlledModule));
		menu->addChild(createIndexSubmenuItem("Focus module on switch",
			{"Off", "If off-screen", "Always center"},
			[mod]() -> size_t {
				return static_cast<size_t>(mod->focusMode);
			},
			[mod](size_t idx) {
				if (idx <= 2) {
					mod->focusMode = static_cast<FocusMode>(idx);
				}
			}
		));
		menu->addChild(createBoolMenuItem("Auto-detect adjacent modules", "",
			[mod]() { return mod->autoDetectAdjacent; },
			[mod](bool val) {
				mod->autoDetectAdjacent = val;
				mod->syncAdjacentModules();
			}
		));
		menu->addChild(createBoolMenuItem("Add Multiple Devices", "Shift++",
			[mod]() { return mod->pickMode == PickMode::Multi; },
			[mod](bool val) {
				mod->pickMode = val ? PickMode::Multi : PickMode::None;
			}
		));

		menu->addChild(new ui::MenuSeparator());
		menu->addChild(createMenuLabel("MCU Protocol"));

		menu->addChild(createIndexSubmenuItem("MCU Model ID",
			{"MCU Pro (0x14)", "Logic Control (0x10)", "MCU XT (0x15)", "Logic Control XT (0x11)"},
			[mod]() -> size_t {
				uint8_t id = mod->mcuProtocol->getConfig().modelId;
				if (id == 0x10) return 1;
				if (id == 0x15) return 2;
				if (id == 0x11) return 3;
				return 0;
			},
			[mod](size_t idx) {
				static const uint8_t kIds[4] = {0x14, 0x10, 0x15, 0x11};
				McuConfig cfg = mod->mcuProtocol->getConfig();
				cfg.modelId = kIds[idx < 4 ? idx : 0];
				mod->mcuProtocol->setConfig(cfg);
				mod->immediateFlushNeeded = true;
			}
		));

		menu->addChild(createBoolMenuItem("Send Strip Colors (SysEx 0x72)", "",
			[mod]() { return mod->mcuProtocol->getConfig().sendColors; },
			[mod](bool val) {
				McuConfig cfg = mod->mcuProtocol->getConfig();
				cfg.sendColors = val;
				mod->mcuProtocol->setConfig(cfg);
				mod->immediateFlushNeeded = true;
			}
		));

		menu->addChild(createIndexSubmenuItem("V-Pot LED Ring Mode",
			{"Single Dot", "Boost / Cut", "Wrap (Fill)", "Spread"},
			[mod]() -> size_t {
				return static_cast<size_t>(mod->mcuProtocol->getConfig().ringMode);
			},
			[mod](size_t idx) {
				McuConfig cfg = mod->mcuProtocol->getConfig();
				cfg.ringMode = static_cast<VPotRingMode>(idx & 0x03);
				mod->mcuProtocol->setConfig(cfg);
				mod->immediateFlushNeeded = true;
			}
		));
	}
};

Model* modelMcuBridge = createModel<McuBridge, McuBridgeWidget>("McuBridge");

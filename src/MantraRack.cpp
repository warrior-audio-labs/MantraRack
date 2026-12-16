#include "plugin.hpp"
#include "MantraSocket.hpp"
#include "RackNames.hpp"

#include <patch.hpp>
#include <tag.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <deque>
#include <map>
#include <queue>
#include <set>
#include <utility>
#include <vector>

namespace {

enum ParamId { CONNECTION_PARAM };

// Read-only status readout. Typing, paste, and drag edits are locked out,
// and step() re-asserts the locked text if anything manages to edit it.
// RackAccess can still tab to it and read it, which is the point.
struct StatusTextField : ui::TextField {
	std::string lockedText;

	void setLockedText(const std::string& text) {
		lockedText = text;
		if (this->text != text)
			setText(text);
	}

	void onSelectKey(const SelectKeyEvent& e) override {}
};

json_t* jsonNumber(double value) {
	if (!std::isfinite(value))
		return json_string(value > 0 ? "+inf" : (value < 0 ? "-inf" : "0"));
	return json_real(value);
}

std::string cableColorName(float r, float g, float b) {
	float mx = std::max(r, std::max(g, b));
	float mn = std::min(r, std::min(g, b));
	float delta = mx - mn;
	if (delta < 0.08f) {
		if (mx < 0.16f)
			return "black";
		if (mx > 0.9f)
			return "white";
		return "grey";
	}
	float hue;
	if (mx == r)
		hue = 60.f * std::fmod((g - b) / delta, 6.f);
	else if (mx == g)
		hue = 60.f * ((b - r) / delta + 2.f);
	else
		hue = 60.f * ((r - g) / delta + 4.f);
	if (hue < 0.f)
		hue += 360.f;
	float light = (mx + mn) / 2.f;
	if (hue < 15.f || hue >= 345.f)
		return "red";
	if (hue < 45.f)
		return "orange";
	if (hue < 75.f)
		return "yellow";
	if (hue < 165.f)
		return "green";
	if (hue < 195.f)
		return "cyan";
	if (hue < 260.f)
		return "blue";
	if (hue < 320.f)
		return "purple";
	return light > 0.6f ? "pink" : "magenta";
}

bool cableColorFromName(const std::string& raw, float& r, float& g, float& b) {
	std::string name = raw;
	for (auto& ch : name)
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	struct Named { const char* name; float r, g, b; };
	static const Named palette[] = {
		{"red", 1.f, .2f, .2f}, {"orange", 1.f, .55f, .15f}, {"yellow", 1.f, .9f, .2f},
		{"green", .3f, .9f, .3f}, {"cyan", .2f, .85f, .9f}, {"blue", .25f, .45f, 1.f},
		{"purple", .6f, .35f, .95f}, {"pink", 1.f, .55f, .8f}, {"magenta", 1.f, .3f, 1.f},
		{"brown", .55f, .35f, .2f}, {"black", .1f, .1f, .1f}, {"white", .95f, .95f, .95f},
		{"grey", .55f, .55f, .55f}, {"gray", .55f, .55f, .55f},
	};
	for (auto& entry : palette) {
		if (name == entry.name) {
			r = entry.r; g = entry.g; b = entry.b;
			return true;
		}
	}
	return false;
}

std::string spokenVolts(float volts) {
	char buffer[64];
	std::snprintf(buffer, sizeof(buffer), "%.2f", std::fabs(volts));
	if (volts > 0.005f)
		return "plus " + std::string(buffer) + " volts";
	if (volts < -0.005f)
		return "minus " + std::string(buffer) + " volts";
	return "0 volts";
}

// Personal module names, kept by RackAccess in rack-access.json inside
// the patch autosave folder. Reading is in the first subset; writing
// follows the safe rules in RackNames.cpp and the design spec.
std::map<int64_t, std::string> loadCustomNames() {
	if (!APP || !APP->patch)
		return std::map<int64_t, std::string>();
	return loadCustomNamesFromPath(system::join(APP->patch->autosavePath, "rack-access.json"));
}

bool safeWriteCustomName(int64_t moduleId, const std::string& rawName, std::string& error) {
	if (!APP || !APP->patch) {
		error = "Rack patch state is unavailable.";
		return false;
	}
	return safeWriteCustomNameToAutosaveDir(APP->patch->autosavePath, moduleId, rawName, error);
}

std::string trimLower(const std::string& value) {
	std::string out;
	for (char ch : value) {
		if (!std::isspace(static_cast<unsigned char>(ch)))
			out += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	}
	return out;
}

std::string normalizeUnit(const std::string& value) {
	std::string unit = trimLower(value);
	if (unit == "hertz" || unit == "hz")
		return "hz";
	if (unit == "decibel" || unit == "decibels" || unit == "db")
		return "db";
	if (unit == "millisecond" || unit == "milliseconds" || unit == "ms")
		return "ms";
	if (unit == "percent" || unit == "per cent" || unit == "%")
		return "%";
	return unit;
}

struct RenameModuleAction : history::Action {
	int64_t moduleId = -1;
	std::string oldName;
	std::string newName;

	RenameModuleAction() {
		name = "rename module";
	}

	void undo() override {
		std::string error;
		safeWriteCustomName(moduleId, oldName, error);
	}

	void redo() override {
		std::string error;
		safeWriteCustomName(moduleId, newName, error);
	}
};

struct ModuleLabelInfo {
	std::vector<std::string> labels;
	std::vector<std::string> customs;
	std::vector<std::string> models;
	std::map<int64_t, std::string> byId;
};

// Spoken labels follow the RackAccess convention exactly, so a module
// sounds the same in both places: personal name if one exists, else
// model name, numbered when duplicated, with ", Model" appended
// after a personal name.
ModuleLabelInfo computeModuleLabels(const std::vector<app::ModuleWidget*>& mods,
                                    const std::map<int64_t, std::string>& customNames) {
	ModuleLabelInfo info;
	std::map<std::pair<std::string, std::string>, int> counts;
	for (auto* mw : mods) {
		auto it = customNames.find(mw->module->id);
		std::string custom = it == customNames.end() ? "" : it->second;
		std::string model = mw->model ? mw->model->name : "Unknown module";
		info.customs.push_back(custom);
		info.models.push_back(model);
		counts[std::make_pair(custom, model)]++;
	}
	std::map<std::pair<std::string, std::string>, int> seen;
	for (size_t i = 0; i < mods.size(); i++) {
		auto key = std::make_pair(info.customs[i], info.models[i]);
		std::string base = info.customs[i].empty() ? info.models[i] : info.customs[i];
		std::string label = counts[key] > 1 ? base + " " + std::to_string(++seen[key]) : base;
		if (!info.customs[i].empty())
			label += ", " + info.models[i];
		info.labels.push_back(label);
		info.byId[mods[i]->module->id] = label;
	}
	return info;
}

} // namespace

struct MantraRackModule : engine::Module {
	MantraRackModule() {
		config(1, 0, 0, 0);
		configSwitch(CONNECTION_PARAM, 0.f, 1.f, 1.f, "Mantra connection", {"Off", "On"});
	}
};

struct MantraRackWidget : app::ModuleWidget {
	MantraSocketServer server_;
	StatusTextField* statusField_ = NULL;
	bool serverRunning_ = false;
	double nextPollAt_ = 0.0;
	std::string lastSnapshot_;
	int moduleCount_ = 0;
	int cableCount_ = 0;
	int execCounter_ = 0;
	std::atomic<bool> snapshotRequested_{false};

	std::mutex inboundMutex_;
	std::queue<std::string> inbound_;

	// Rolling one-second voltage history per port, sampled only while the
	// connection switch is on, so a level question can report the peak
	// and RMS of the last second as well as the instant reading.
	std::map<std::pair<int64_t, int>, std::deque<std::pair<double, float>>> peakOutputs_;
	std::map<std::pair<int64_t, int>, std::deque<std::pair<double, float>>> peakInputs_;
	long frameCounter_ = 0;

	// Baseline captured whenever the patch transitions to saved, so a
	// later "what changed since save" can diff without parsing the
	// (possibly compressed) patch file.
	struct SavedModuleState {
		std::string pluginSlug;
		std::string modelSlug;
		std::string label;
		bool bypassed = false;
		std::map<int, float> params;
	};
	std::vector<SavedModuleState> savedBaseline_;
	bool haveSavedBaseline_ = false;
	bool lastSavedFlag_ = false;

	void captureSavedBaseline() {
		savedBaseline_.clear();
		std::vector<app::ModuleWidget*> mods = rackModules();
		ModuleLabelInfo labels = computeModuleLabels(mods, loadCustomNames());
		for (auto* mw : mods) {
			SavedModuleState state;
			state.pluginSlug = mw->model && mw->model->plugin ? mw->model->plugin->slug : "";
			state.modelSlug = mw->model ? mw->model->slug : "";
			auto it = labels.byId.find(mw->module->id);
			state.label = it == labels.byId.end() ? "" : it->second;
			state.bypassed = mw->module->isBypassed();
			for (int p = 0; p < mw->module->getNumParams(); p++) {
				auto* pq = mw->module->getParamQuantity(p);
				if (pq)
					state.params[p] = pq->getValue();
			}
			savedBaseline_.push_back(state);
		}
		haveSavedBaseline_ = true;
	}

	MantraRackWidget(MantraRackModule* module) {
		setModule(module);
		setPanel(createPanel(asset::plugin(pluginInstance, "res/MantraRack.svg")));

		auto connectionSwitch = createParamCentered<componentlibrary::CKSS>(mm2px(math::Vec(20.32f, 38.f)), module, CONNECTION_PARAM);
		addParam(connectionSwitch);

		statusField_ = createWidget<StatusTextField>(mm2px(math::Vec(3.f, 52.f)));
		statusField_->box.size = mm2px(math::Vec(34.64f, 14.f));
		statusField_->multiline = true;
		statusField_->placeholder = "Status";
		statusField_->setLockedText("Starting");
		addChild(statusField_);

		addChild(createWidget<componentlibrary::ScrewBlack>(mm2px(math::Vec(1.5f, 1.5f))));
		addChild(createWidget<componentlibrary::ScrewBlack>(mm2px(math::Vec(33.64f, 1.5f))));
		addChild(createWidget<componentlibrary::ScrewBlack>(mm2px(math::Vec(1.5f, 121.5f))));
		addChild(createWidget<componentlibrary::ScrewBlack>(mm2px(math::Vec(33.64f, 121.5f))));

		server_.setConnectCallback([this]() { snapshotRequested_.store(true); });
		server_.setMessageCallback([this](const std::string& message) {
			std::lock_guard<std::mutex> lock(inboundMutex_);
			inbound_.push(message);
		});
	}

	~MantraRackWidget() {
		server_.stop();
	}

	void step() override {
		app::ModuleWidget::step();
		if (!module)
			return;

		auto pq = module->getParamQuantity(CONNECTION_PARAM);
		bool on = pq && pq->getValue() > 0.5f;

		if (on && !serverRunning_) {
			serverRunning_ = server_.start();
			snapshotRequested_.store(true);
			lastSnapshot_.clear();
		}
		if (!on && serverRunning_) {
			server_.stop();
			serverRunning_ = false;
			snapshotRequested_.store(false);
		}

		{
			bool savedNow = APP->history && APP->history->isSaved();
			if (savedNow && (!lastSavedFlag_ || !haveSavedBaseline_))
				captureSavedBaseline();
			lastSavedFlag_ = savedNow;
		}

		drainInbound();

		if (serverRunning_) {
			samplePortHistory();
			bool want = snapshotRequested_.load();
			double now = system::getTime();
			if (want || lastSnapshot_.empty() || now >= nextPollAt_) {
				std::string snapshot = buildStateMessage();
				if (!snapshot.empty() && (want || snapshot != lastSnapshot_)) {
					if (server_.sendText(snapshot))
						lastSnapshot_ = snapshot;
				}
				snapshotRequested_.store(false);
				nextPollAt_ = now + 0.25;
			}
		}

		updateStatus(on);
	}

	struct Outcome {
		bool ok = false;
		std::string message;
		json_t* details = NULL;
	};

	static json_t* detailsWithMessage(const std::string& message) {
		json_t* details = json_object();
		json_object_set_new(details, "message", json_string(message.c_str()));
		return details;
	}

	Outcome outcomeError(const std::string& message) {
		Outcome outcome;
		outcome.ok = false;
		outcome.message = message;
		outcome.details = detailsWithMessage(message);
		return outcome;
	}

	Outcome outcomeOk(const std::string& message, json_t* details) {
		Outcome outcome;
		outcome.ok = true;
		outcome.message = message;
		outcome.details = details ? details : detailsWithMessage(message);
		return outcome;
	}

	void samplePortHistory() {
		if (!APP || !APP->scene || !APP->scene->rack)
			return;
		double now = system::getTime();
		std::set<int64_t> liveIds;
		auto mods = APP->scene->rack->getModules();
		for (auto* mw : mods) {
			if (!mw || !mw->module)
				continue;
			engine::Module* module = mw->module;
			liveIds.insert(module->id);
			for (int p = 0; p < module->getNumOutputs(); p++) {
				auto& history = peakOutputs_[std::make_pair(module->id, p)];
				history.push_back(std::make_pair(now, module->getOutput(p).getVoltage()));
				while (!history.empty() && now - history.front().first > 1.0)
					history.pop_front();
			}
			for (int p = 0; p < module->getNumInputs(); p++) {
				auto& history = peakInputs_[std::make_pair(module->id, p)];
				history.push_back(std::make_pair(now, module->getInput(p).getVoltage()));
				while (!history.empty() && now - history.front().first > 1.0)
					history.pop_front();
			}
		}
		// Prune history for modules that have left the rack.
		if (frameCounter_++ % 120 == 0) {
			for (auto it = peakOutputs_.begin(); it != peakOutputs_.end();) {
				if (!liveIds.count(it->first.first))
					it = peakOutputs_.erase(it);
				else
					++it;
			}
			for (auto it = peakInputs_.begin(); it != peakInputs_.end();) {
				if (!liveIds.count(it->first.first))
					it = peakInputs_.erase(it);
				else
					++it;
			}
		}
	}

	std::vector<app::ModuleWidget*> rackModules() {
		std::vector<app::ModuleWidget*> mods;
		if (APP && APP->scene && APP->scene->rack) {
			for (auto* mw : APP->scene->rack->getModules()) {
				if (mw && mw->module)
					mods.push_back(mw);
			}
		}
		return mods;
	}

	// Resolve an intent module target ({module_id} and/or spoken names)
	// to a ModuleWidget. On success labelOut gets its spoken label.
	app::ModuleWidget* resolveModuleTarget(json_t* targetJ, std::string& error, std::string* labelOut = NULL) {
		if (!APP || !APP->scene || !APP->scene->rack) {
			error = "Rack scene is unavailable.";
			return NULL;
		}
		if (!targetJ || !json_is_object(targetJ)) {
			error = "Missing module target.";
			return NULL;
		}
		std::vector<app::ModuleWidget*> mods = rackModules();
		json_t* idJ = json_object_get(targetJ, "module_id");
		if (json_is_integer(idJ)) {
			int64_t id = json_integer_value(idJ);
			app::ModuleWidget* mw = APP->scene->rack->getModule(id);
			if (!mw || !mw->module) {
				error = "That module is no longer in the rack. Nothing was changed.";
				return NULL;
			}
			if (labelOut) {
				ModuleLabelInfo info = computeModuleLabels(mods, loadCustomNames());
				auto it = info.byId.find(id);
				*labelOut = it == info.byId.end() ? "" : it->second;
			}
			return mw;
		}
		std::string wanted;
		for (const char* field : {"module_label", "module_name"}) {
			json_t* nameJ = json_object_get(targetJ, field);
			if (json_is_string(nameJ) && json_string_value(nameJ)[0]) {
				wanted = json_string_value(nameJ);
				break;
			}
		}
		if (wanted.empty()) {
			error = "Missing module name or id.";
			return NULL;
		}
		ModuleLabelInfo info = computeModuleLabels(mods, loadCustomNames());
		std::string wantedNorm = trimLower(wanted);
		std::vector<app::ModuleWidget*> matches;
		for (size_t i = 0; i < mods.size(); i++) {
			if (trimLower(info.labels[i]) == wantedNorm || trimLower(info.customs[i]) == wantedNorm ||
			    trimLower(info.models[i]) == wantedNorm) {
				matches.push_back(mods[i]);
			}
		}
		if (matches.empty()) {
			error = "I couldn't find a module called " + wanted + " in the rack. Nothing was changed.";
			return NULL;
		}
		if (matches.size() > 1) {
			std::string labels;
			for (auto* mw : matches) {
				auto it = info.byId.find(mw->module->id);
				if (!labels.empty())
					labels += ", ";
				labels += it == info.byId.end() ? "" : it->second;
			}
			error = "That name matches several modules: " + labels + ". Say the full label. Nothing was changed.";
			return NULL;
		}
		if (labelOut) {
			auto it = info.byId.find(matches[0]->module->id);
			*labelOut = it == info.byId.end() ? "" : it->second;
		}
		return matches[0];
	}

	float clampSnapValue(engine::ParamQuantity* pq, float value) {
		value = math::clamp(value, pq->getMinValue(), pq->getMaxValue());
		if (pq->snapEnabled)
			value = std::round(value);
		return value;
	}

	Outcome executeParameters(json_t* intentJ) {
		json_t* targetJ = json_object_get(intentJ, "target");
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(targetJ, error, &label);
		if (!mw)
			return outcomeError(error);
		engine::Module* module = mw->module;

		int paramIndex = -1;
		json_t* indexJ = json_object_get(targetJ, "parameter_index");
		json_t* nameJ = json_object_get(targetJ, "parameter_name");
		if (json_is_integer(indexJ)) {
			paramIndex = static_cast<int>(json_integer_value(indexJ));
		}
		else if (json_is_string(nameJ)) {
			std::string wanted = trimLower(json_string_value(nameJ));
			std::vector<int> matches;
			for (int i = 0; i < module->getNumParams(); i++) {
				auto* pq = module->getParamQuantity(i);
				if (pq && trimLower(pq->name) == wanted)
					matches.push_back(i);
			}
			if (matches.empty())
				return outcomeError("The " + label + " has no parameter called " + std::string(json_string_value(nameJ)) + ". Nothing was changed.");
			if (matches.size() > 1)
				return outcomeError("That parameter name matches several parameters on " + label + ". Say it with its number. Nothing was changed.");
			paramIndex = matches[0];
		}
		if (paramIndex < 0 || paramIndex >= module->getNumParams())
			return outcomeError("That parameter does not exist on " + label + ". Nothing was changed.");
		engine::ParamQuantity* pq = module->getParamQuantity(paramIndex);
		if (!pq)
			return outcomeError("That parameter is unavailable. Nothing was changed.");

		std::string action = json_string_value(json_object_get(intentJ, "action")) ? json_string_value(json_object_get(intentJ, "action")) : "";
		float oldRaw = pq->getValue();

		auto finish = [&]() -> Outcome {
			float newRaw = clampSnapValue(pq, pq->getValue());
			if (newRaw != pq->getValue())
				pq->setValue(newRaw);
			if (newRaw != oldRaw) {
				history::ParamChange* h = new history::ParamChange;
				h->name = "change " + pq->name;
				h->moduleId = module->id;
				h->paramId = paramIndex;
				h->oldValue = oldRaw;
				h->newValue = newRaw;
				APP->history->push(h);
			}
			std::string display = pq->getDisplayValueString();
			std::string message = "Set " + pq->name + " on " + label + " to " + display;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "display_value", json_string(display.c_str()));
			json_object_set_new(details, "parameter_name", json_string(pq->name.c_str()));
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		};

		if (action == "set") {
			json_t* displayJ = json_object_get(intentJ, "display_value");
			json_t* amountJ = json_object_get(intentJ, "amount");
			json_t* unitJ = json_object_get(intentJ, "unit");
			if (json_is_string(displayJ)) {
				std::string display = json_string_value(displayJ);
				if (auto* sq = dynamic_cast<engine::SwitchQuantity*>(pq)) {
					std::string wanted = trimLower(display);
					int foundIndex = -1;
					for (size_t i = 0; i < sq->labels.size(); i++) {
						if (trimLower(sq->labels[i]) == wanted || display == std::to_string(i))
							foundIndex = static_cast<int>(i);
					}
					if (foundIndex < 0) {
						std::string options;
						for (auto& switchLabel : sq->labels) {
							if (!options.empty())
								options += " or ";
							options += switchLabel;
						}
						return outcomeError(pq->name + " on " + label + " is spoken as " + options + ". Nothing was changed.");
					}
					pq->setValue(clampSnapValue(pq, pq->getMinValue() + foundIndex));
				}
				else {
					pq->setDisplayValueString(display);
				}
			}
			else if (json_is_number(amountJ)) {
				json_t* basisJ = json_object_get(intentJ, "relative_basis");
				bool rangeBasisSet = json_is_string(basisJ) && std::string(json_string_value(basisJ)) == "range";
				if (rangeBasisSet) {
					float pct = static_cast<float>(json_number_value(amountJ));
					pq->setValue(clampSnapValue(pq, pq->getMinValue() + pct / 100.f * (pq->getMaxValue() - pq->getMinValue())));
				}
				else {
					if (json_is_string(unitJ)) {
						std::string wantedUnit = normalizeUnit(json_string_value(unitJ));
						if (wantedUnit != normalizeUnit(pq->getUnit())) {
							std::string spokenUnit = trimLower(pq->getUnit());
							return outcomeError(pq->name + " on " + label + " is spoken in " +
							                    (spokenUnit.empty() ? std::string("display units") : spokenUnit) +
							                    ", not " + json_string_value(unitJ) + ". Nothing was changed.");
						}
					}
					pq->setDisplayValue(static_cast<float>(json_number_value(amountJ)));
				}
			}
			else {
				return outcomeError("No value was given for " + pq->name + ". Nothing was changed.");
			}
			return finish();
		}

		if (action == "increase" || action == "decrease") {
			if (auto* sq = dynamic_cast<engine::SwitchQuantity*>(pq)) {
				// Controlled switch stepping: only the explicit relative-step
				// form moves a switch, one labelled position at a time and
				// clamped at both ends. Bare amounts on switches stay refused.
				json_t* stepsJ2 = json_object_get(intentJ, "relative_steps");
				json_t* amountJ2 = json_object_get(intentJ, "amount");
				if (!(json_is_boolean(stepsJ2) && json_boolean_value(stepsJ2)) || !json_is_number(amountJ2))
					return outcomeError(pq->name + " on " + label + " is a switch. Set it by word, or say next or previous. Nothing was changed.");
				float direction2 = action == "increase" ? 1.f : -1.f;
				int steps = std::max(1, static_cast<int>(std::round(static_cast<float>(json_number_value(amountJ2)))));
				int count = static_cast<int>(sq->labels.size());
				if (count < 1)
					return outcomeError(pq->name + " on " + label + " has no labelled positions. Nothing was changed.");
				int currentIndex = static_cast<int>(std::round(oldRaw - pq->getMinValue()));
				currentIndex = std::max(0, std::min(currentIndex, count - 1));
				int targetIndex = std::max(0, std::min(currentIndex + static_cast<int>(direction2) * steps, count - 1));
				if (targetIndex == currentIndex) {
					std::string message = pq->name + " on " + label + " is already at " + sq->labels[currentIndex] +
					                      ", the " + (direction2 > 0 ? "last" : "first") + " position.";
					json_t* details = detailsWithMessage(message);
					json_object_set_new(details, "display_value", json_string(sq->labels[currentIndex].c_str()));
					json_object_set_new(details, "parameter_name", json_string(pq->name.c_str()));
					json_object_set_new(details, "module_label", json_string(label.c_str()));
					return outcomeOk(message, details);
				}
				pq->setValue(clampSnapValue(pq, pq->getMinValue() + targetIndex));
				return finish();
			}
			json_t* amountJ = json_object_get(intentJ, "amount");
			if (!json_is_number(amountJ))
				return outcomeError("No amount was given for " + pq->name + ". Nothing was changed.");
			float amount = static_cast<float>(json_number_value(amountJ));
			float direction = action == "increase" ? 1.f : -1.f;
			json_t* basisJ = json_object_get(intentJ, "relative_basis");
			json_t* unitJ = json_object_get(intentJ, "unit");
			json_t* stepsJ = json_object_get(intentJ, "relative_steps");
			bool rangeBasis = json_is_string(basisJ) && std::string(json_string_value(basisJ)) == "range";
			if (json_is_string(unitJ) && normalizeUnit(json_string_value(unitJ)) == "%" && !(json_is_string(basisJ) && std::string(json_string_value(basisJ)) == "display"))
				rangeBasis = true;

			if (json_is_boolean(stepsJ) && json_boolean_value(stepsJ)) {
				float delta = (pq->getMaxValue() - pq->getMinValue()) / 128.f * amount;
				pq->setValue(clampSnapValue(pq, oldRaw + direction * delta));
			}
			else if (rangeBasis) {
				float delta = (pq->getMaxValue() - pq->getMinValue()) * amount / 100.f;
				pq->setValue(clampSnapValue(pq, oldRaw + direction * delta));
			}
			else {
				if (json_is_string(unitJ)) {
					std::string wantedUnit = normalizeUnit(json_string_value(unitJ));
					if (wantedUnit != normalizeUnit(pq->getUnit())) {
						std::string spokenUnit = trimLower(pq->getUnit());
						return outcomeError(pq->name + " on " + label + " is spoken in " +
						                    (spokenUnit.empty() ? std::string("display units") : spokenUnit) +
						                    ", not " + json_string_value(unitJ) + ". Nothing was changed.");
					}
				}
				pq->setDisplayValue(pq->getDisplayValue() + direction * amount);
			}
			return finish();
		}

		return outcomeError("Unsupported parameter action: " + action);
	}

	app::PortWidget* findPortWidget(app::ModuleWidget* mw, bool input, int portId) {
		std::vector<widget::Widget*> stack;
		for (auto* child : mw->children)
			stack.push_back(child);
		while (!stack.empty()) {
			widget::Widget* widget = stack.back();
			stack.pop_back();
			if (auto* pw = dynamic_cast<app::PortWidget*>(widget)) {
				if (pw->module == mw->module && pw->portId == portId &&
				    pw->type == (input ? engine::Port::INPUT : engine::Port::OUTPUT))
					return pw;
			}
			for (auto* child : widget->children)
				stack.push_back(child);
		}
		return NULL;
	}

	bool resolveEndpoint(json_t* endpointJ, bool wantInput, app::ModuleWidget** outMw, int& outPortId,
	                     std::string& moduleLabel, std::string& portName, std::string& error) {
		json_t* moduleJ = json_object_get(endpointJ, "module");
		json_t* portJ = json_object_get(endpointJ, "port");
		if (!json_is_object(moduleJ) || !json_is_object(portJ)) {
			error = "A cable endpoint is missing its module or port.";
			return false;
		}
		const char* directionRaw = json_string_value(json_object_get(portJ, "direction"));
		std::string direction = directionRaw ? directionRaw : "";
		if (direction != (wantInput ? "input" : "output")) {
			error = std::string("Expected an ") + (wantInput ? "input" : "output") + " port there.";
			return false;
		}
		app::ModuleWidget* mw = resolveModuleTarget(moduleJ, error, &moduleLabel);
		if (!mw)
			return false;
		engine::Module* module = mw->module;
		json_t* portIdJ = json_object_get(portJ, "port_id");
		json_t* portNameJ = json_object_get(portJ, "port_name");
		int portId = -1;
		if (json_is_integer(portIdJ)) {
			portId = static_cast<int>(json_integer_value(portIdJ));
		}
		else if (json_is_string(portNameJ)) {
			std::string wanted = trimLower(json_string_value(portNameJ));
			std::vector<int> matches;
			int count = wantInput ? module->getNumInputs() : module->getNumOutputs();
			for (int i = 0; i < count; i++) {
				auto* info = wantInput ? module->getInputInfo(i) : module->getOutputInfo(i);
				if (info && trimLower(info->name) == wanted)
					matches.push_back(i);
			}
			if (matches.empty()) {
				error = "The " + moduleLabel + " has no " + direction + " port called " + json_string_value(portNameJ) + ".";
				return false;
			}
			if (matches.size() > 1) {
				error = "That port name matches several ports on " + moduleLabel + ". Say the port number.";
				return false;
			}
			portId = matches[0];
		}
		int count = wantInput ? module->getNumInputs() : module->getNumOutputs();
		if (portId < 0 || portId >= count) {
			error = "That port number does not exist on " + moduleLabel + ".";
			return false;
		}
		auto* info = wantInput ? module->getInputInfo(portId) : module->getOutputInfo(portId);
		portName = info && !info->name.empty() ? info->name : (wantInput ? "Input " : "Output ") + std::to_string(portId + 1);
		*outMw = mw;
		outPortId = portId;
		return true;
	}

	Outcome executeCable(json_t* intentJ, bool connect) {
		std::string action = connect ? "connect_cable" : "disconnect_cable";
		app::ModuleWidget* srcMw = NULL;
		app::ModuleWidget* dstMw = NULL;
		int srcPortId = -1;
		int dstPortId = -1;
		std::string srcLabel, dstLabel, srcPortName, dstPortName, error;
		json_t* sourceJ = json_object_get(intentJ, "source");
		if (!resolveEndpoint(sourceJ, false, &srcMw, srcPortId, srcLabel, srcPortName, error))
			return outcomeError(error);
		app::PortWidget* srcPw = findPortWidget(srcMw, false, srcPortId);
		if (!srcPw)
			return outcomeError("I couldn't find the output widget for " + srcPortName + " on " + srcLabel + ".");

		if (!connect && !json_object_get(intentJ, "destination")) {
			auto cables = APP->scene->rack->getCompleteCablesOnPort(srcPw);
			if (cables.empty())
				return outcomeError(srcPortName + " on " + srcLabel + " is unconnected. Nothing was changed.");
			history::ComplexAction* complex = new history::ComplexAction;
			complex->name = "remove cables";
			for (auto* cw : cables) {
				history::CableRemove* h = new history::CableRemove;
				h->setCable(cw);
				complex->push(h);
				APP->scene->rack->removeCable(cw);
				delete cw;
			}
			APP->history->push(complex);
			std::string message = "Disconnected " + srcPortName + " on " + srcLabel + ".";
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "count", json_integer(static_cast<int>(cables.size())));
			return outcomeOk(message, details);
		}

		json_t* destinationJ = json_object_get(intentJ, "destination");
		if (!resolveEndpoint(destinationJ, true, &dstMw, dstPortId, dstLabel, dstPortName, error))
			return outcomeError(error);
		app::PortWidget* dstPw = findPortWidget(dstMw, true, dstPortId);
		if (!dstPw)
			return outcomeError("I couldn't find the input widget for " + dstPortName + " on " + dstLabel + ".");

		if (connect) {
			if (APP->scene->rack->getCable(srcPw, dstPw))
				return outcomeError(srcPortName + " on " + srcLabel + " is already connected to " + dstPortName + " on " + dstLabel + ".");
			engine::Cable* cable = new engine::Cable;
			cable->outputModule = srcMw->module;
			cable->outputId = srcPortId;
			cable->inputModule = dstMw->module;
			cable->inputId = dstPortId;
			APP->engine->addCable(cable);
			app::CableWidget* cw = new app::CableWidget;
			cw->setCable(cable);
			cw->color = APP->scene->rack->getNextCableColor();
			{
				const char* colorRaw = json_string_value(json_object_get(intentJ, "color"));
				float cr, cg, cb;
				if (colorRaw && cableColorFromName(colorRaw, cr, cg, cb)) {
					cw->color.r = cr;
					cw->color.g = cg;
					cw->color.b = cb;
					cw->color.a = 1.f;
				}
			}
			APP->scene->rack->addCable(cw);
			history::CableAdd* h = new history::CableAdd;
			h->setCable(cw);
			APP->history->push(h);
			std::string message = "Connected " + srcPortName + " on " + srcLabel + " to " + dstPortName + " on " + dstLabel + ".";
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "source_label", json_string(srcLabel.c_str()));
			json_object_set_new(details, "destination_label", json_string(dstLabel.c_str()));
			return outcomeOk(message, details);
		}

		app::CableWidget* cw = APP->scene->rack->getCable(srcPw, dstPw);
		if (!cw)
			return outcomeError("There is no cable from " + srcPortName + " on " + srcLabel + " to " + dstPortName + " on " + dstLabel + ".");
		history::CableRemove* h = new history::CableRemove;
		h->setCable(cw);
		APP->history->push(h);
		APP->scene->rack->removeCable(cw);
		delete cw;
		std::string message = "Disconnected " + srcPortName + " on " + srcLabel + " from " + dstPortName + " on " + dstLabel + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "source_label", json_string(srcLabel.c_str()));
		json_object_set_new(details, "destination_label", json_string(dstLabel.c_str()));
		return outcomeOk(message, details);
	}

	// All registered module models carrying a tag whose name matches the
	// spoken word (allowing a simple plural: "filters" finds "Filter").
	std::vector<plugin::Model*> modelsByTagName(const std::string& wantedRaw, const std::string& brandRaw = "") {
		std::string wanted = trimLower(wantedRaw);
		std::string brand = trimLower(brandRaw);
		std::set<std::string> forms;
		forms.insert(wanted);
		if (wanted.size() > 1 && wanted.back() == 's')
			forms.insert(wanted.substr(0, wanted.size() - 1));
		if (wanted.size() > 2 && wanted.substr(wanted.size() - 2) == "es")
			forms.insert(wanted.substr(0, wanted.size() - 2));
		std::vector<plugin::Model*> out;
		for (auto* plugin : plugin::plugins) {
			for (auto* candidate : plugin->models) {
				if (!brand.empty()) {
					std::string candidateBrand = trimLower(candidate->plugin ? candidate->plugin->getBrand() : std::string(""));
					std::string candidateSlug = trimLower(candidate->plugin ? candidate->plugin->slug : std::string(""));
					if (candidateBrand != brand && candidateSlug != brand)
						continue;
				}
				for (int tagId : candidate->tagIds) {
					if (forms.count(trimLower(tag::getTag(tagId)))) {
						out.push_back(candidate);
						break;
					}
				}
			}
		}
		std::sort(out.begin(), out.end(), [](plugin::Model* a, plugin::Model* b) {
			return a->getFullName() < b->getFullName();
		});
		return out;
	}

	json_t* modelsArrayJson(const std::vector<plugin::Model*>& models) {
		json_t* modelsJ = json_array();
		for (auto* candidate : models) {
			json_t* modelJ = json_object();
			json_object_set_new(modelJ, "full_name", json_string(candidate->getFullName().c_str()));
			json_object_set_new(modelJ, "plugin_slug", json_string(candidate->plugin ? candidate->plugin->slug.c_str() : ""));
			json_object_set_new(modelJ, "model_slug", json_string(candidate->slug.c_str()));
			json_array_append_new(modelsJ, modelJ);
		}
		return modelsJ;
	}

	std::string tagListingMessage(const std::string& tagRaw, const std::vector<plugin::Model*>& models) {
		const size_t spokenCap = 12;
		std::string message = "Found " + std::to_string(models.size()) + " modules tagged " + trimLower(tagRaw) + ": ";
		size_t shown = std::min(models.size(), spokenCap);
		for (size_t i = 0; i < shown; i++) {
			if (i > 0)
				message += ", ";
			message += models[i]->getFullName();
		}
		if (models.size() > shown)
			message += ", and " + std::to_string(models.size() - shown) + " more";
		message += ". Say Add followed by a full model name to add one.";
		return message;
	}

	// Momentary port voltage, read only because the user just asked for it.
	// Nothing is sampled or announced on any schedule.
	Outcome executeReadLevel(json_t* intentJ) {
		json_t* targetJ = json_object_get(intentJ, "target");
		if (!json_is_object(targetJ))
			return outcomeError("No port was given. Nothing was read.");
		json_t* portJ = json_object_get(targetJ, "port");
		const char* directionRaw = portJ ? json_string_value(json_object_get(portJ, "direction")) : NULL;
		bool wantInput = directionRaw && std::string(directionRaw) == "input";
		app::ModuleWidget* mw = NULL;
		int portId = -1;
		std::string label, portName, error;
		if (!resolveEndpoint(targetJ, wantInput, &mw, portId, label, portName, error))
			return outcomeError(error);
		engine::Module* module = mw->module;
		float volts = wantInput ? module->getInput(portId).getVoltage() : module->getOutput(portId).getVoltage();
		std::string message = portName + " on " + label + " is at " + spokenVolts(volts) + " right now.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "voltage", jsonNumber(volts));
		json_object_set_new(details, "direction", json_string(wantInput ? "input" : "output"));
		json_object_set_new(details, "port_name", json_string(portName.c_str()));
		json_object_set_new(details, "module_label", json_string(label.c_str()));

		// Peak and RMS over the tracked last second, when we have it.
		auto& histories = wantInput ? peakInputs_ : peakOutputs_;
		auto found = histories.find(std::make_pair(module->id, portId));
		if (found != histories.end() && found->second.size() >= 2) {
			double now = system::getTime();
			float peak = 0.f;
			double sumSquares = 0.0;
			size_t count = 0;
			for (auto& sample : found->second) {
				if (now - sample.first > 1.0)
					continue;
				peak = std::max(peak, std::fabs(sample.second));
				sumSquares += static_cast<double>(sample.second) * static_cast<double>(sample.second);
				count++;
			}
			if (count >= 2) {
				float rms = static_cast<float>(std::sqrt(sumSquares / static_cast<double>(count)));
				message += " Over the last second it peaked at " + spokenVolts(peak) + " (RMS " + spokenVolts(rms) + ").";
				json_object_set_new(details, "message", json_string(message.c_str()));
				json_object_set_new(details, "peak_volts", jsonNumber(peak));
				json_object_set_new(details, "rms_volts", jsonNumber(rms));
			}
		}
		return outcomeOk(message, details);
	}

	Outcome executeListModulesByTag(json_t* intentJ) {
		const char* tagRaw = json_string_value(json_object_get(intentJ, "tag"));
		if (!tagRaw || !tagRaw[0])
			return outcomeError("No module type was given. Nothing was listed.");
		std::string tag = tagRaw;
		const char* brandRaw = json_string_value(json_object_get(intentJ, "brand"));
		std::string brand = brandRaw ? brandRaw : "";
		std::vector<plugin::Model*> models = modelsByTagName(tag, brand);
		if (models.empty()) {
			std::string wanted = "There are no module models tagged " + trimLower(tag);
			if (!brand.empty())
				wanted += " by " + trimLower(brand);
			return outcomeError(wanted + " installed. Nothing was listed.");
		}
		std::string message = tagListingMessage(tag, models);
		if (!brand.empty()) {
			// tagListingMessage already embeds the tag; name the brand in the count clause.
			std::string needle = " modules tagged ";
			size_t at = message.find(needle);
			if (at != std::string::npos)
				message.insert(at + needle.size() + trimLower(tag).size(), " by " + trimLower(brand));
		}
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "tag", json_string(trimLower(tag).c_str()));
		json_object_set_new(details, "count", json_integer(static_cast<int>(models.size())));
		json_object_set_new(details, "models", modelsArrayJson(models));
		return outcomeOk(message, details);
	}

	std::string presetDirPath() {
		return system::join(asset::userDir, "mantra-presets");
	}

	std::string sanitizePresetStem(const std::string& name) {
		std::string out;
		for (char ch : name) {
			if (std::isalnum(static_cast<unsigned char>(ch)) || ch == ' ' || ch == '_' || ch == '-')
				out += ch;
		}
		while (!out.empty() && out.front() == ' ')
			out.erase(out.begin());
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out.empty() ? "preset" : out;
	}

	std::string presetFilePath(const std::string& name) {
		return system::join(presetDirPath(), sanitizePresetStem(name) + ".json");
	}

	Outcome executeSavePreset(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		if (!nameRaw || !nameRaw[0])
			return outcomeError("No preset name was given. Nothing was saved.");
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		engine::Module* module = mw->module;
		std::string presetName = nameRaw;

		json_t* rootJ = json_object();
		json_object_set_new(rootJ, "name", json_string(presetName.c_str()));
		json_object_set_new(rootJ, "model_slug", json_string(mw->model ? mw->model->slug.c_str() : ""));
		json_object_set_new(rootJ, "plugin_slug", json_string(mw->model && mw->model->plugin ? mw->model->plugin->slug.c_str() : ""));
		json_object_set_new(rootJ, "bypassed", json_boolean(module->isBypassed()));
		json_t* paramsJ = json_array();
		for (int p = 0; p < module->getNumParams(); p++) {
			auto* pq = module->getParamQuantity(p);
			json_array_append_new(paramsJ, jsonNumber(pq ? pq->getValue() : 0));
		}
		json_object_set_new(rootJ, "params", paramsJ);
		json_t* dataJ = module->dataToJson();
		json_object_set_new(rootJ, "data", dataJ ? dataJ : json_null());

		std::string dir = presetDirPath();
		system::createDirectories(dir);
		std::string path = presetFilePath(presetName);
		bool existed = system::isFile(path);
		if (json_dump_file(rootJ, path.c_str(), JSON_INDENT(2)) != 0) {
			json_decref(rootJ);
			return outcomeError("The preset file could not be written. Nothing was saved.");
		}
		json_decref(rootJ);
		std::string message = existed
		             ? "Preset " + presetName + " updated from " + label + "."
		             : "Saved preset " + presetName + " from " + label + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "preset_name", json_string(presetName.c_str()));
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		return outcomeOk(message, details);
	}

	// Apply a preset-shaped JSON root ({params:[raw...], data, bypassed})
	// to a module with undo history. Returns how many parameters changed.
	int applyPresetRoot(app::ModuleWidget* mw, json_t* rootJ) {
		engine::Module* module = mw->module;
		json_t* dataJ = json_object_get(rootJ, "data");
		if (json_is_object(dataJ))
			module->dataFromJson(dataJ);
		history::ComplexAction* complex = new history::ComplexAction;
		complex->name = "recall preset";
		int changed = 0;
		json_t* paramsJ = json_object_get(rootJ, "params");
		if (json_is_array(paramsJ)) {
			size_t count = json_array_size(paramsJ);
			for (size_t i = 0; i < count && static_cast<int>(i) < module->getNumParams(); i++) {
				json_t* valueJ = json_array_get(paramsJ, i);
				if (!json_is_number(valueJ))
					continue;
				auto* pq = module->getParamQuantity(static_cast<int>(i));
				if (!pq)
					continue;
				float oldValue = pq->getValue();
				float newValue = clampSnapValue(pq, static_cast<float>(json_number_value(valueJ)));
				if (newValue != oldValue) {
					pq->setValue(newValue);
					auto* h = new history::ParamChange;
					h->name = "change " + pq->name;
					h->moduleId = module->id;
					h->paramId = static_cast<int>(i);
					h->oldValue = oldValue;
					h->newValue = newValue;
					complex->push(h);
					changed++;
				}
			}
		}
		json_t* bypassedJ = json_object_get(rootJ, "bypassed");
		if (json_is_boolean(bypassedJ) && json_boolean_value(bypassedJ) != module->isBypassed())
			mw->bypassAction(json_boolean_value(bypassedJ));
		if (changed > 0)
			APP->history->push(complex);
		else
			delete complex;
		return changed;
	}

	json_t* buildPresetRoot(app::ModuleWidget* mw, const std::string& presetName) {
		engine::Module* module = mw->module;
		json_t* rootJ = json_object();
		json_object_set_new(rootJ, "name", json_string(presetName.c_str()));
		json_object_set_new(rootJ, "model_slug", json_string(mw->model ? mw->model->slug.c_str() : ""));
		json_object_set_new(rootJ, "plugin_slug", json_string(mw->model && mw->model->plugin ? mw->model->plugin->slug.c_str() : ""));
		json_object_set_new(rootJ, "bypassed", json_boolean(module->isBypassed()));
		json_t* paramsJ = json_array();
		for (int p = 0; p < module->getNumParams(); p++) {
			auto* pq = module->getParamQuantity(p);
			json_array_append_new(paramsJ, jsonNumber(pq ? pq->getValue() : 0));
		}
		json_object_set_new(rootJ, "params", paramsJ);
		json_t* dataJ = module->dataToJson();
		json_object_set_new(rootJ, "data", dataJ ? dataJ : json_null());
		return rootJ;
	}

	Outcome executeRecallPreset(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		if (!nameRaw || !nameRaw[0])
			return outcomeError("No preset name was given. Nothing was recalled.");
		std::string presetName = nameRaw;
		std::string path = presetFilePath(presetName);
		json_error_t loadError{};
		json_t* rootJ = json_load_file(path.c_str(), 0, &loadError);
		if (!rootJ)
			return outcomeError("I couldn't find a saved preset called " + presetName + ". Nothing was recalled.");
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw) {
			json_decref(rootJ);
			return outcomeError(error);
		}
		applyPresetRoot(mw, rootJ);
		json_decref(rootJ);

		std::string message = "Recalled preset " + presetName + " on " + label + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "preset_name", json_string(presetName.c_str()));
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeListPresets() {
		std::string dir = presetDirPath();
		std::vector<std::pair<std::string, std::string>> found;
		DIR* handle = opendir(dir.c_str());
		if (handle) {
			std::vector<std::string> files;
			while (auto* entry = readdir(handle)) {
				std::string name = entry->d_name;
				if (name.size() > 5 && trimLower(name.substr(name.size() - 5)) == ".json")
					files.push_back(name);
			}
			closedir(handle);
			std::sort(files.begin(), files.end());
			for (auto& file : files) {
				std::string path = system::join(dir, file);
				std::string displayName = file.substr(0, file.size() - 5);
				std::string modelSlug;
				json_error_t loadError{};
				json_t* rootJ = json_load_file(path.c_str(), 0, &loadError);
				if (rootJ) {
					const char* storedName = json_string_value(json_object_get(rootJ, "name"));
					if (storedName && storedName[0])
						displayName = storedName;
					const char* slug = json_string_value(json_object_get(rootJ, "model_slug"));
					if (slug)
						modelSlug = slug;
					json_decref(rootJ);
				}
				found.push_back(std::make_pair(displayName, modelSlug));
			}
		}
		if (found.empty())
			return outcomeError("There are no saved presets yet. Say save the settings of a module as a name to save one.");
		std::string message = "Found " + std::to_string(found.size()) + " saved preset" + (found.size() == 1 ? "" : "s") + ": ";
		for (size_t i = 0; i < found.size(); i++) {
			if (i > 0)
				message += ", ";
			message += found[i].first;
			if (!found[i].second.empty())
				message += " (" + found[i].second + ")";
		}
		message += ". Say recall a preset name on a module to apply one.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "count", json_integer(static_cast<int>(found.size())));
		json_t* presetsJ = json_array();
		for (auto& entry : found) {
			json_t* presetJ = json_object();
			json_object_set_new(presetJ, "name", json_string(entry.first.c_str()));
			json_object_set_new(presetJ, "model_slug", json_string(entry.second.c_str()));
			json_array_append_new(presetsJ, presetJ);
		}
		json_object_set_new(details, "presets", presetsJ);
		return outcomeOk(message, details);
	}

	std::vector<std::string> listPresetFiles(const std::string& dir, const char* suffix) {
		std::vector<std::string> files;
		DIR* handle = opendir(dir.c_str());
		if (!handle)
			return files;
		std::string wanted = suffix;
		while (auto* entry = readdir(handle)) {
			std::string name = entry->d_name;
			if (name.size() > wanted.size() && trimLower(name.substr(name.size() - wanted.size())) == wanted)
				files.push_back(name);
		}
		closedir(handle);
		std::sort(files.begin(), files.end());
		return files;
	}

	Outcome executeListFactoryPresets(json_t* intentJ) {
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		if (!mw->model)
			return outcomeError(label + " has no plugin, so it has no factory presets. Nothing was listed.");
		std::string dir = mw->model->getFactoryPresetDirectory();
		std::vector<std::string> files = listPresetFiles(dir, ".vcvpreset");
		if (files.empty())
			return outcomeError("There are no factory presets for " + label + ". Nothing was listed.");
		std::string message = "Found " + std::to_string(files.size()) + " factory preset" + (files.size() == 1 ? "" : "s") + " for " + label + ": ";
		for (size_t i = 0; i < files.size(); i++) {
			if (i > 0)
				message += ", ";
			message += files[i].substr(0, files[i].size() - 10);
		}
		message += ". Say recall the factory preset a name on " + label + " to apply one.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_id", json_integer(mw->module->id));
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		json_t* presetsJ = json_array();
		for (auto& file : files) {
			json_t* presetJ = json_object();
			json_object_set_new(presetJ, "name", json_string(file.substr(0, file.size() - 10).c_str()));
			json_array_append_new(presetsJ, presetJ);
		}
		json_object_set_new(details, "presets", presetsJ);
		return outcomeOk(message, details);
	}

	Outcome executeRecallFactoryPreset(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		if (!nameRaw || !nameRaw[0])
			return outcomeError("No factory preset name was given. Nothing was recalled.");
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		if (!mw->model)
			return outcomeError(label + " has no plugin, so it has no factory presets. Nothing was recalled.");
		std::string wanted = trimLower(nameRaw);
		std::string dir = mw->model->getFactoryPresetDirectory();
		std::vector<std::string> files = listPresetFiles(dir, ".vcvpreset");
		std::string chosen;
		for (auto& file : files) {
			std::string stem = file.substr(0, file.size() - 10);
			if (trimLower(stem) == wanted) {
				chosen = file;
				break;
			}
		}
		if (chosen.empty())
			return outcomeError("I couldn't find a factory preset called " + std::string(nameRaw) + " for " + label + ". Nothing was recalled.");
		try {
			mw->loadAction(system::join(dir, chosen));
		}
		catch (...) {
			return outcomeError("That factory preset could not be loaded. Nothing was changed.");
		}
		std::string stem = chosen.substr(0, chosen.size() - 10);
		std::string message = "Recalled factory preset " + stem + " on " + label + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "preset_name", json_string(stem.c_str()));
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeSearchModules(json_t* intentJ) {
		const char* queryRaw = json_string_value(json_object_get(intentJ, "query"));
		if (!queryRaw || !queryRaw[0])
			return outcomeError("No search words were given. Nothing was listed.");
		std::string query = trimLower(queryRaw);
		std::vector<std::string> tokens;
		{
			std::string current;
			for (char ch : query) {
				if (ch == ' ' || ch == ',' || ch == '-') {
					if (current.size() >= 2)
						tokens.push_back(current);
					current.clear();
				}
				else {
					current += ch;
				}
			}
			if (current.size() >= 2)
				tokens.push_back(current);
		}
		if (tokens.empty())
			return outcomeError("No search words were given. Nothing was listed.");
		std::vector<plugin::Model*> matches;
		for (auto* plugin : plugin::plugins) {
			for (auto* candidate : plugin->models) {
				std::string haystack = trimLower(candidate->name + " " + candidate->getFullName() + " " +
				                                  candidate->description + " " +
				                                  (candidate->plugin ? candidate->plugin->getBrand() + " " + candidate->plugin->slug : std::string("")) + " " +
				                                  candidate->slug);
				for (int tagId : candidate->tagIds)
					haystack += " " + trimLower(tag::getTag(tagId));
				bool all = true;
				for (auto& token : tokens) {
					if (haystack.find(token) == std::string::npos) {
						all = false;
						break;
					}
				}
				if (all)
					matches.push_back(candidate);
			}
		}
		std::sort(matches.begin(), matches.end(), [](plugin::Model* a, plugin::Model* b) {
			return a->getFullName() < b->getFullName();
		});
		if (matches.empty())
			return outcomeError("There are no installed module models matching " + std::string(queryRaw) + ". Nothing was listed.");
		const size_t spokenCap = 12;
		std::string message = "Found " + std::to_string(matches.size()) + " modules matching " + queryRaw + ": ";
		size_t shown = std::min(matches.size(), spokenCap);
		for (size_t i = 0; i < shown; i++) {
			if (i > 0)
				message += ", ";
			message += matches[i]->getFullName();
		}
		if (matches.size() > shown)
			message += ", and " + std::to_string(matches.size() - shown) + " more";
		message += ". Say Add followed by a full model name to add one.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "query", json_string(queryRaw));
		json_object_set_new(details, "count", json_integer(static_cast<int>(matches.size())));
		std::vector<plugin::Model*> capped = matches;
		if (capped.size() > 100)
			capped.resize(100);
		json_object_set_new(details, "models", modelsArrayJson(capped));
		return outcomeOk(message, details);
	}

	std::string portNameByIdForDisconnect(engine::Module* module, int portId, bool input) {
		if (!module)
			return input ? "input" : "output";
		auto* info = input ? module->getInputInfo(portId) : module->getOutputInfo(portId);
		std::string portName = info && !info->name.empty() ? info->name
		                     : std::string(input ? "Input " : "Output ") + std::to_string(portId + 1);
		std::vector<app::ModuleWidget*> mods = rackModules();
		ModuleLabelInfo labels = computeModuleLabels(mods, loadCustomNames());
		auto it = labels.byId.find(module->id);
		std::string label = it == labels.byId.end() ? "another module" : it->second;
		return portName + " on " + label;
	}

	void pushModuleMove(app::ModuleWidget* mw, math::Vec newPos) {
		auto* h = new history::ModuleMove;
		h->name = "move module";
		h->moduleId = mw->module->id;
		h->oldPos = mw->box.pos;
		h->newPos = newPos;
		APP->scene->rack->setModulePosForce(mw, newPos);
		APP->history->push(h);
	}

	Outcome executeMoveModule(json_t* intentJ) {
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		const char* dirRaw = json_string_value(json_object_get(intentJ, "direction"));
		std::string direction = dirRaw ? dirRaw : "";
		std::vector<app::ModuleWidget*> ordered = rackModules();
		std::sort(ordered.begin(), ordered.end(), [](app::ModuleWidget* a, app::ModuleWidget* b) {
			if (std::fabs(a->box.pos.y - b->box.pos.y) > 100.f)
				return a->box.pos.y < b->box.pos.y;
			return a->box.pos.x < b->box.pos.x;
		});
		int index = -1;
		for (size_t i = 0; i < ordered.size(); i++) {
			if (ordered[i] == mw) {
				index = static_cast<int>(i);
				break;
			}
		}
		int neighbourIndex = direction == "right" ? index + 1 : index - 1;
		if (index < 0 || neighbourIndex < 0 || neighbourIndex >= static_cast<int>(ordered.size()))
			return outcomeError(label + " is already at the " + direction + " edge of the rack. Nothing was moved.");
		app::ModuleWidget* neighbour = ordered[neighbourIndex];
		ModuleLabelInfo info = computeModuleLabels(rackModules(), loadCustomNames());
		auto nIt = info.byId.find(neighbour->module->id);
		std::string neighbourLabel = nIt == info.byId.end() ? "another module" : nIt->second;
		math::Vec myPos = mw->box.pos;
		math::Vec neighbourPos = neighbour->box.pos;
		history::ComplexAction* complex = new history::ComplexAction;
		complex->name = "swap modules";
		auto recordMove = [&](app::ModuleWidget* target, math::Vec newPos) {
			auto* h = new history::ModuleMove;
			h->name = "move module";
			h->moduleId = target->module->id;
			h->oldPos = target->box.pos;
			h->newPos = newPos;
			APP->scene->rack->setModulePosForce(target, newPos);
			complex->push(h);
		};
		recordMove(mw, neighbourPos);
		recordMove(neighbour, myPos);
		APP->history->push(complex);
		std::string message = "Moved " + label + " " + direction + ", swapping with " + neighbourLabel + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeSwapModules(json_t* intentJ) {
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		std::string otherLabel;
		app::ModuleWidget* other = resolveModuleTarget(json_object_get(intentJ, "other"), error, &otherLabel);
		if (!other)
			return outcomeError(error);
		if (other == mw)
			return outcomeOk(label + " is already in that position.", detailsWithMessage(label + " is already in that position."));
		math::Vec myPos = mw->box.pos;
		math::Vec otherPos = other->box.pos;
		history::ComplexAction* complex = new history::ComplexAction;
		complex->name = "swap modules";
		auto recordMove = [&](app::ModuleWidget* target, math::Vec newPos) {
			auto* h = new history::ModuleMove;
			h->name = "move module";
			h->moduleId = target->module->id;
			h->oldPos = target->box.pos;
			h->newPos = newPos;
			APP->scene->rack->setModulePosForce(target, newPos);
			complex->push(h);
		};
		recordMove(mw, otherPos);
		recordMove(other, myPos);
		APP->history->push(complex);
		std::string message = "Swapped " + label + " with " + otherLabel + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeCopySettings(json_t* intentJ) {
		std::string sourceLabel;
		std::string error;
		app::ModuleWidget* source = resolveModuleTarget(json_object_get(intentJ, "source"), error, &sourceLabel);
		if (!source)
			return outcomeError(error);
		std::string targetLabel;
		app::ModuleWidget* target = resolveModuleTarget(json_object_get(intentJ, "target"), error, &targetLabel);
		if (!target)
			return outcomeError(error);
		json_t* rootJ = buildPresetRoot(source, "copied settings");
		applyPresetRoot(target, rootJ);
		json_decref(rootJ);
		std::string message = "Copied settings from " + sourceLabel + " to " + targetLabel + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_label", json_string(targetLabel.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeResetMeters() {
		peakOutputs_.clear();
		peakInputs_.clear();
		std::string message = "Meters reset. The next level reading starts from now.";
		return outcomeOk(message, detailsWithMessage(message));
	}

	Outcome executeDisconnectCableByColor(json_t* intentJ) {
		const char* colorRaw = json_string_value(json_object_get(intentJ, "color"));
		if (!colorRaw || !colorRaw[0])
			return outcomeError("No cable colour was given. Nothing was disconnected.");
		std::string wanted = trimLower(colorRaw);
		std::vector<app::CableWidget*> matches;
		for (auto* cw : APP->scene->rack->getCompleteCables()) {
			if (cw && cw->cable && cableColorName(cw->color.r, cw->color.g, cw->color.b) == wanted)
				matches.push_back(cw);
		}
		if (matches.empty())
			return outcomeError("There is no " + wanted + " cable in the rack. Nothing was disconnected.");
		if (matches.size() > 1) {
			std::string options;
			for (auto* cw : matches) {
				if (!options.empty())
					options += ", ";
				engine::Cable* cable = cw->cable;
				options += portNameByIdForDisconnect(cable->outputModule, cable->outputId, false) + " to " +
				           portNameByIdForDisconnect(cable->inputModule, cable->inputId, true);
			}
			return outcomeError("There are " + std::to_string(matches.size()) + " " + wanted + " cables: " + options + ". Say which ports to disconnect. Nothing was disconnected.");
		}
		app::CableWidget* cw = matches[0];
		engine::Cable* cable = cw->cable;
		std::string message = "Disconnected " + portNameByIdForDisconnect(cable->outputModule, cable->outputId, false) + ", the " + wanted + " cable.";
		history::CableRemove* h = new history::CableRemove;
		h->setCable(cw);
		APP->history->push(h);
		APP->scene->rack->removeCable(cw);
		delete cw;
		return outcomeOk(message, detailsWithMessage(message));
	}

	Outcome executeDeletePreset(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		if (!nameRaw || !nameRaw[0])
			return outcomeError("No preset name was given. Nothing was deleted.");
		std::string path = presetFilePath(nameRaw);
		if (!system::isFile(path))
			return outcomeError("I couldn't find a saved preset called " + std::string(nameRaw) + ". Nothing was deleted.");
		std::remove(path.c_str());
		std::string message = "Deleted preset " + std::string(nameRaw) + ".";
		return outcomeOk(message, detailsWithMessage(message));
	}

	Outcome executeRenamePreset(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		const char* newRaw = json_string_value(json_object_get(intentJ, "new_name"));
		if (!nameRaw || !nameRaw[0] || !newRaw || !newRaw[0])
			return outcomeError("Both the old and new preset names are needed. Nothing was renamed.");
		std::string oldPath = presetFilePath(nameRaw);
		if (!system::isFile(oldPath))
			return outcomeError("I couldn't find a saved preset called " + std::string(nameRaw) + ". Nothing was renamed.");
		std::string newPath = presetFilePath(newRaw);
		json_error_t loadError{};
		json_t* rootJ = json_load_file(oldPath.c_str(), 0, &loadError);
		if (rootJ) {
			json_object_set_new(rootJ, "name", json_string(newRaw));
			json_dump_file(rootJ, newPath.c_str(), JSON_INDENT(2));
			json_decref(rootJ);
			std::remove(oldPath.c_str());
		}
		else {
			std::rename(oldPath.c_str(), newPath.c_str());
		}
		std::string message = "Renamed preset " + std::string(nameRaw) + " to " + std::string(newRaw) + ".";
		return outcomeOk(message, detailsWithMessage(message));
	}

	Outcome executeOpenManual(json_t* intentJ) {
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(json_object_get(intentJ, "target"), error, &label);
		if (!mw)
			return outcomeError(error);
		std::string url = mw->model ? mw->model->getManualUrl() : "";
		if (url.empty())
			return outcomeError("There is no manual link for " + label + ".");
		system::openBrowser(url);
		std::string message = "Opened the manual for " + label + " in your browser.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "url", json_string(url.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeListBrands() {
		std::set<std::string> brands;
		for (auto* plugin : plugin::plugins) {
			std::string brand = plugin->getBrand();
			if (brand.empty())
				brand = plugin->slug;
			brands.insert(brand);
		}
		if (brands.empty())
			return outcomeError("No plugin brands are installed. Nothing was listed.");
		std::vector<std::string> sorted(brands.begin(), brands.end());
		std::string message = "Found " + std::to_string(sorted.size()) + " installed module makers: ";
		size_t shown = std::min(sorted.size(), static_cast<size_t>(25));
		for (size_t i = 0; i < shown; i++) {
			if (i > 0)
				message += ", ";
			message += sorted[i];
		}
		if (sorted.size() > shown)
			message += ", and " + std::to_string(sorted.size() - shown) + " more";
		message += ".";
		json_t* details = detailsWithMessage(message);
		json_t* brandsJ = json_array();
		for (auto& brand : sorted)
			json_array_append_new(brandsJ, json_string(brand.c_str()));
		json_object_set_new(details, "brands", brandsJ);
		return outcomeOk(message, details);
	}

	Outcome executeListTemplates() {
		std::string dir = asset::user("templates");
		std::vector<std::string> files = listPresetFiles(dir, ".vcv");
		if (files.empty())
			return outcomeError("There are no patch templates in your templates folder. Nothing was listed.");
		std::string message = "Found " + std::to_string(files.size()) + " patch template" + (files.size() == 1 ? "" : "s") + ": ";
		for (size_t i = 0; i < files.size(); i++) {
			if (i > 0)
				message += ", ";
			message += files[i].substr(0, files[i].size() - 4);
		}
		message += ". Say load template a name to start from one. Loading replaces the current rack.";
		json_t* details = detailsWithMessage(message);
		json_t* templatesJ = json_array();
		for (auto& file : files)
			json_array_append_new(templatesJ, json_string(file.substr(0, file.size() - 4).c_str()));
		json_object_set_new(details, "templates", templatesJ);
		return outcomeOk(message, details);
	}


	Outcome addModelToRack(plugin::Model* model) {
		app::RackWidget* rack = APP->scene->rack;
		history::ComplexAction* complex = new history::ComplexAction;
		complex->name = "add module";
		engine::Module* module = model->createModule();
		APP->engine->addModule(module);
		app::ModuleWidget* mw = model->createModuleWidget(module);
		rack->deselectAll();
		rack->updateModuleOldPositions();
		app::ModuleWidget* after = NULL;
		float rightEdge = 0.f;
		float afterY = 0.f;
		for (auto* candidate : rack->getModules()) {
			float edge = candidate->box.pos.x + candidate->box.size.x;
			if (!after || edge > rightEdge) {
				after = candidate;
				rightEdge = edge;
				afterY = candidate->box.pos.y;
			}
		}
		if (after)
			rack->setModulePosForce(mw, math::Vec(rightEdge, afterY));
		else
			rack->setModulePosNearest(mw, RACK_OFFSET);
		rack->addModule(mw);
		complex->push(rack->getModuleDragAction());
		mw->loadTemplate();
		history::ModuleAdd* ha = new history::ModuleAdd;
		ha->setModule(mw);
		complex->push(ha);
		APP->history->push(complex);

		ModuleLabelInfo info = computeModuleLabels(rackModules(), loadCustomNames());
		auto labelIt = info.byId.find(module->id);
		std::string label = labelIt == info.byId.end() ? model->name : labelIt->second;
		std::string message = "Added " + label;
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_id", json_integer(module->id));
		json_object_set_new(details, "module_label", json_string(label.c_str()));
		json_object_set_new(details, "model_name", json_string(model->getFullName().c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeDiffVsSaved() {
		if (!haveSavedBaseline_)
			return outcomeError("There is no saved baseline yet. Save the patch in Rack first, then ask again.");
		std::vector<app::ModuleWidget*> mods = rackModules();
		ModuleLabelInfo labels = computeModuleLabels(mods, loadCustomNames());
		std::map<std::pair<std::string, std::string>, std::vector<SavedModuleState>> savedByModel;
		for (auto& saved : savedBaseline_)
			savedByModel[std::make_pair(saved.pluginSlug, saved.modelSlug)].push_back(saved);
		std::map<std::pair<std::string, std::string>, int> seenCurrent;
		std::vector<std::string> parts;
		auto fmtRaw = [](float value) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "%.2f", std::fabs(value));
			std::string text = buffer;
			if (value < -0.005f)
				text = "minus " + text;
			return text;
		};
		for (auto* mw : mods) {
			engine::Module* module = mw->module;
			std::string pluginSlug = mw->model && mw->model->plugin ? mw->model->plugin->slug : "";
			std::string modelSlug = mw->model ? mw->model->slug : "";
			auto key = std::make_pair(pluginSlug, modelSlug);
			int occurrence = seenCurrent[key]++;
			auto labelIt = labels.byId.find(module->id);
			std::string label = labelIt == labels.byId.end() ? "" : labelIt->second;
			auto savedIt = savedByModel.find(key);
			if (savedIt == savedByModel.end() || occurrence >= static_cast<int>(savedIt->second.size())) {
				parts.push_back("added " + label);
				continue;
			}
			const SavedModuleState& saved = savedIt->second[occurrence];
			if (saved.bypassed != module->isBypassed())
				parts.push_back(label + (module->isBypassed() ? " bypassed" : " unbypassed"));
			for (int p = 0; p < module->getNumParams(); p++) {
				auto paramIt = saved.params.find(p);
				if (paramIt == saved.params.end())
					continue;
				auto* pq = module->getParamQuantity(p);
				if (!pq)
					continue;
				float current = pq->getValue();
				if (std::fabs(current - paramIt->second) > 0.0001f) {
					std::string unit = trimLower(pq->getUnit());
					parts.push_back(pq->name + " on " + label + " changed from " + fmtRaw(paramIt->second) +
					                (unit.empty() ? "" : " " + unit) + " to " + pq->getDisplayValueString());
				}
			}
		}
		std::map<std::pair<std::string, std::string>, int> seenSaved;
		for (auto& saved : savedBaseline_) {
			auto key = std::make_pair(saved.pluginSlug, saved.modelSlug);
			int occurrence = seenSaved[key]++;
			int currentCount = 0;
			for (auto* mw : mods) {
				std::string ps = mw->model && mw->model->plugin ? mw->model->plugin->slug : "";
				std::string ms = mw->model ? mw->model->slug : "";
				if (ps == key.first && ms == key.second)
					currentCount++;
			}
			if (occurrence >= currentCount)
				parts.push_back("removed " + saved.label);
		}
		if (parts.empty()) {
			std::string message = "The rack matches the saved patch exactly. Nothing has changed since you saved.";
			return outcomeOk(message, detailsWithMessage(message));
		}
		std::string message = "Compared with the saved patch: ";
		for (size_t i = 0; i < parts.size(); i++) {
			if (i > 0)
				message += "; ";
			message += parts[i];
		}
		message += ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "count", json_integer(static_cast<int>(parts.size())));
		return outcomeOk(message, details);
	}

	std::vector<plugin::Model*> favouriteModels() {
		std::vector<plugin::Model*> out;
		for (auto& pluginEntry : settings::moduleInfos) {
			for (auto& modelEntry : pluginEntry.second) {
				if (!modelEntry.second.favorite)
					continue;
				plugin::Model* model = plugin::getModel(pluginEntry.first, modelEntry.first);
				if (model)
					out.push_back(model);
			}
		}
		std::sort(out.begin(), out.end(), [](plugin::Model* a, plugin::Model* b) {
			return a->getFullName() < b->getFullName();
		});
		return out;
	}

	Outcome executeListFavorites() {
		std::vector<plugin::Model*> models = favouriteModels();
		if (models.empty())
			return outcomeError("There are no favourite modules yet. Star modules in Rack's module browser to favourite them.");
		const size_t spokenCap = 12;
		std::string message = "Found " + std::to_string(models.size()) + " favourite module" + (models.size() == 1 ? "" : "s") + ": ";
		size_t shown = std::min(models.size(), spokenCap);
		for (size_t i = 0; i < shown; i++) {
			if (i > 0)
				message += ", ";
			message += models[i]->getFullName();
		}
		if (models.size() > shown)
			message += ", and " + std::to_string(models.size() - shown) + " more";
		message += ". Say Add a favourite followed by a type, or say a full model name.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "count", json_integer(static_cast<int>(models.size())));
		std::vector<plugin::Model*> capped = models;
		if (capped.size() > 100)
			capped.resize(100);
		json_object_set_new(details, "models", modelsArrayJson(capped));
		return outcomeOk(message, details);
	}

	bool modelMatchesWords(plugin::Model* candidate, const std::vector<std::string>& tokens) {
		std::string haystack = trimLower(candidate->name + " " + candidate->getFullName() + " " +
		                                  candidate->description + " " +
		                                  (candidate->plugin ? candidate->plugin->getBrand() + " " + candidate->plugin->slug : std::string("")) + " " +
		                                  candidate->slug);
		for (int tagId : candidate->tagIds)
			haystack += " " + trimLower(tag::getTag(tagId));
		for (auto& token : tokens) {
			if (haystack.find(token) == std::string::npos)
				return false;
		}
		return true;
	}

	std::vector<std::string> splitWords(const std::string& raw) {
		std::string query = trimLower(raw);
		std::vector<std::string> tokens;
		std::string current;
		for (char ch : query) {
			if (ch == ' ' || ch == ',' || ch == '-') {
				if (current.size() >= 2)
					tokens.push_back(current);
				current.clear();
			}
			else {
				current += ch;
			}
		}
		if (current.size() >= 2)
			tokens.push_back(current);
		return tokens;
	}

	Outcome executeAddFavorite(json_t* intentJ) {
		const char* tagRaw = json_string_value(json_object_get(intentJ, "tag"));
		std::string tag = tagRaw ? tagRaw : "";
		std::vector<std::string> tokens = splitWords(tag);
		std::vector<plugin::Model*> candidates;
		for (auto* candidate : favouriteModels()) {
			if (tokens.empty() || modelMatchesWords(candidate, tokens))
				candidates.push_back(candidate);
		}
		if (candidates.empty())
			return outcomeError("None of your favourite modules match " + tag + ". Nothing was added.");
		if (candidates.size() > 1) {
			std::string options;
			for (auto* candidate : candidates) {
				if (!options.empty())
					options += ", ";
				options += candidate->getFullName();
			}
			Outcome outcome = outcomeError("That matches " + std::to_string(candidates.size()) + " favourite modules: " + options + ". Say a full favourite model name, or the second one, and so on. Nothing was added.");
			std::vector<plugin::Model*> capped = candidates;
			if (capped.size() > 100)
				capped.resize(100);
			json_object_set_new(outcome.details, "models", modelsArrayJson(capped));
			return outcome;
		}
		return addModelToRack(candidates[0]);
	}

	Outcome executeAddRandomModule(json_t* intentJ) {
		const char* tagRaw = json_string_value(json_object_get(intentJ, "tag"));
		if (!tagRaw || !tagRaw[0])
			return outcomeError("No module type was given. Nothing was added.");
		std::vector<plugin::Model*> candidates = modelsByTagName(tagRaw);
		if (candidates.empty()) {
			std::vector<std::string> tokens = splitWords(tagRaw);
			for (auto* plugin : plugin::plugins) {
				for (auto* candidate : plugin->models) {
					if (modelMatchesWords(candidate, tokens))
						candidates.push_back(candidate);
				}
			}
		}
		if (candidates.empty())
			return outcomeError("There are no installed modules matching " + std::string(tagRaw) + ". Nothing was added.");
		static bool seeded = false;
		if (!seeded) {
			std::srand(static_cast<unsigned>(std::time(nullptr)));
			seeded = true;
		}
		plugin::Model* chosen = candidates[std::rand() % candidates.size()];
		Outcome outcome = addModelToRack(chosen);
		if (outcome.ok) {
			std::string message = "Added a random " + trimLower(tagRaw) + " module: " + chosen->getFullName() + ".";
			json_object_set_new(outcome.details, "message", json_string(message.c_str()));
			outcome.message = message;
		}
		return outcome;
	}

	struct PresetHit {
		std::string name;
		std::string pluginSlug;
		std::string modelSlug;
		bool factory = false;
		bool ours = false;
	};

	Outcome executeSearchPresets(json_t* intentJ) {
		const char* queryRaw = json_string_value(json_object_get(intentJ, "query"));
		if (!queryRaw || !queryRaw[0])
			return outcomeError("No preset search words were given. Nothing was listed.");
		std::vector<std::string> tokens = splitWords(queryRaw);
		std::vector<PresetHit> hits;
		auto collectFromDir = [&](const std::string& dir, const char* suffix, const std::string& pluginSlug,
		                          const std::string& modelSlug, bool factory, bool ours) {
			for (auto& file : listPresetFiles(dir, suffix)) {
				std::string stem = file.substr(0, file.size() - std::string(suffix).size());
				std::string haystack = trimLower(stem);
				bool all = true;
				for (auto& token : tokens) {
					if (haystack.find(token) == std::string::npos) {
						all = false;
						break;
					}
				}
				if (all) {
					PresetHit hit;
					hit.name = stem;
					hit.pluginSlug = pluginSlug;
					hit.modelSlug = modelSlug;
					hit.factory = factory;
					hit.ours = ours;
					hits.push_back(hit);
				}
			}
		};
		for (auto* plugin : plugin::plugins) {
			for (auto* model : plugin->models) {
				collectFromDir(model->getFactoryPresetDirectory(), ".vcvpreset", plugin->slug, model->slug, true, false);
				collectFromDir(model->getUserPresetDirectory(), ".vcvpreset", plugin->slug, model->slug, false, false);
			}
		}
		{
			std::string dir = presetDirPath();
			for (auto& file : listPresetFiles(dir, ".json")) {
				std::string stem = file.substr(0, file.size() - 5);
				std::string haystack = trimLower(stem);
				bool all = true;
				for (auto& token : tokens) {
					if (haystack.find(token) == std::string::npos) {
						all = false;
						break;
					}
				}
				if (all) {
					std::string pluginSlug;
					std::string modelSlug;
					json_error_t loadError{};
					json_t* rootJ = json_load_file(system::join(dir, file).c_str(), 0, &loadError);
					if (rootJ) {
						const char* ps = json_string_value(json_object_get(rootJ, "plugin_slug"));
						const char* ms = json_string_value(json_object_get(rootJ, "model_slug"));
						if (ps)
							pluginSlug = ps;
						if (ms)
							modelSlug = ms;
						json_decref(rootJ);
					}
					PresetHit hit;
					hit.name = stem;
					hit.pluginSlug = pluginSlug;
					hit.modelSlug = modelSlug;
					hit.factory = false;
					hit.ours = true;
					hits.push_back(hit);
				}
			}
		}
		std::sort(hits.begin(), hits.end(), [](const PresetHit& a, const PresetHit& b) {
			if (a.name != b.name)
				return a.name < b.name;
			return a.modelSlug < b.modelSlug;
		});
		if (hits.empty())
			return outcomeError("No presets matching " + std::string(queryRaw) + " were found. Nothing was listed.");
		const size_t spokenCap = 12;
		std::string message = "Found " + std::to_string(hits.size()) + " preset" + (hits.size() == 1 ? "" : "s") + " matching " + queryRaw + ": ";
		size_t shown = std::min(hits.size(), spokenCap);
		for (size_t i = 0; i < shown; i++) {
			if (i > 0)
				message += ", ";
			message += hits[i].name;
			if (!hits[i].modelSlug.empty())
				message += " (" + hits[i].modelSlug + ")";
		}
		if (hits.size() > shown)
			message += ", and " + std::to_string(hits.size() - shown) + " more";
		message += ". Say the second one, and so on, to apply one to a module of the same model in the rack.";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "count", json_integer(static_cast<int>(hits.size())));
		json_t* presetsJ = json_array();
		for (auto& hit : hits) {
			json_t* presetJ = json_object();
			json_object_set_new(presetJ, "name", json_string(hit.name.c_str()));
			json_object_set_new(presetJ, "plugin_slug", json_string(hit.pluginSlug.c_str()));
			json_object_set_new(presetJ, "model_slug", json_string(hit.modelSlug.c_str()));
			json_object_set_new(presetJ, "factory", json_boolean(hit.factory));
			json_object_set_new(presetJ, "ours", json_boolean(hit.ours));
			json_array_append_new(presetsJ, presetJ);
		}
		json_object_set_new(details, "presets", presetsJ);
		return outcomeOk(message, details);
	}

	Outcome executeRecallPresetGlobal(json_t* intentJ) {
		const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
		const char* pluginRaw = json_string_value(json_object_get(intentJ, "plugin_slug"));
		const char* modelRaw = json_string_value(json_object_get(intentJ, "model_slug"));
		bool factory = json_is_boolean(json_object_get(intentJ, "factory")) &&
		               json_boolean_value(json_object_get(intentJ, "factory"));
		bool ours = json_is_boolean(json_object_get(intentJ, "ours")) &&
		            json_boolean_value(json_object_get(intentJ, "ours"));
		if (!nameRaw || !nameRaw[0] || !pluginRaw || !modelRaw)
			return outcomeError("That preset choice was incomplete. Nothing was recalled.");
		std::string wantedName = trimLower(nameRaw);
		app::ModuleWidget* target = NULL;
		std::string targetLabel;
		for (auto* mw : rackModules()) {
			if (mw->model && mw->model->plugin && mw->model->plugin->slug == pluginRaw && mw->model->slug == modelRaw) {
				target = mw;
				auto labels = computeModuleLabels(rackModules(), loadCustomNames());
				auto it = labels.byId.find(mw->module->id);
				targetLabel = it == labels.byId.end() ? "" : it->second;
				break;
			}
		}
		if (!target)
			return outcomeError("Add a " + std::string(modelRaw) + " module to the rack first, then recall that preset on it.");
		if (ours) {
			std::string path = presetFilePath(nameRaw);
			json_error_t loadError{};
			json_t* rootJ = json_load_file(path.c_str(), 0, &loadError);
			if (!rootJ)
				return outcomeError("That preset file could not be read. Nothing was recalled.");
			applyPresetRoot(target, rootJ);
			json_decref(rootJ);
		}
		else {
			std::string dir = factory ? target->model->getFactoryPresetDirectory() : target->model->getUserPresetDirectory();
			std::string chosen;
			for (auto& file : listPresetFiles(dir, ".vcvpreset")) {
				if (trimLower(file.substr(0, file.size() - 10)) == wantedName) {
					chosen = file;
					break;
				}
			}
			if (chosen.empty())
				return outcomeError("That preset file could not be found. Nothing was recalled.");
			try {
				target->loadAction(system::join(dir, chosen));
			}
			catch (...) {
				return outcomeError("That preset could not be loaded. Nothing was changed.");
			}
		}
		std::string message = "Recalled preset " + std::string(nameRaw) + " on " + targetLabel + ".";
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "module_label", json_string(targetLabel.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeAddModule(json_t* intentJ) {
		plugin::Model* model = NULL;
		json_t* pluginSlugJ = json_object_get(intentJ, "plugin_slug");
		json_t* modelSlugJ = json_object_get(intentJ, "model_slug");
		json_t* modelNameJ = json_object_get(intentJ, "model_name");
		if (json_is_string(pluginSlugJ) && json_is_string(modelSlugJ)) {
			model = plugin::getModel(json_string_value(pluginSlugJ), json_string_value(modelSlugJ));
		}
		else if (json_is_string(modelNameJ)) {
			std::string wanted = trimLower(json_string_value(modelNameJ));
			std::vector<plugin::Model*> matches;
			for (auto* plugin : plugin::plugins) {
				for (auto* candidate : plugin->models) {
					if (trimLower(candidate->slug) == wanted || trimLower(candidate->name) == wanted ||
					    trimLower(candidate->getFullName()) == wanted ||
					    trimLower((candidate->plugin ? candidate->plugin->getBrand() : std::string("")) + " " + candidate->name) == wanted) {
						matches.push_back(candidate);
					}
				}
			}
			if (matches.empty()) {
				std::vector<plugin::Model*> tagged = modelsByTagName(json_string_value(modelNameJ));
				if (!tagged.empty()) {
					Outcome outcome = outcomeError("I couldn't find a module model called " + std::string(json_string_value(modelNameJ)) + ". " + tagListingMessage(json_string_value(modelNameJ), tagged) + " Nothing was added.");
					json_object_set_new(outcome.details, "tag", json_string(trimLower(json_string_value(modelNameJ)).c_str()));
					json_object_set_new(outcome.details, "count", json_integer(static_cast<int>(tagged.size())));
					json_object_set_new(outcome.details, "models", modelsArrayJson(tagged));
					return outcome;
				}
				return outcomeError("I couldn't find a module model called " + std::string(json_string_value(modelNameJ)) + ". Nothing was added.");
			}
			if (matches.size() > 1) {
				std::string options;
				for (auto* candidate : matches) {
					if (!options.empty())
						options += ", ";
					options += candidate->getFullName() + " (" + (candidate->plugin ? candidate->plugin->slug : std::string("?")) + "/" + candidate->slug + ")";
				}
				return outcomeError("That name matches several module models: " + options + ". Say it with its plugin slug. Nothing was added.");
			}
			model = matches[0];
		}
		if (!model)
			return outcomeError("I couldn't find that module model. Nothing was added.");

		return addModelToRack(model);
	}

	bool resolveNamedPatch(const std::string& requested, std::string& resolved, std::string& error) {
		if (requested.find('/') != std::string::npos) {
			if (requested[0] == '/') {
				resolved = requested;
			}
			else {
				std::string inUser = system::join(asset::userDir, requested);
				resolved = system::isFile(inUser) ? inUser : requested;
			}
			if (!system::isFile(resolved)) {
				error = "I couldn't find a patch at " + resolved + ". Nothing was loaded.";
				return false;
			}
			return true;
		}
		std::string wanted = trimLower(requested);
		if (wanted.size() > 4 && wanted.substr(wanted.size() - 4) == ".vcv")
			wanted = wanted.substr(0, wanted.size() - 4);
		std::string dir = asset::user("patches");
		DIR* handle = opendir(dir.c_str());
		if (!handle) {
			error = "The patches folder couldn't be opened. Nothing was loaded.";
			return false;
		}
		std::vector<std::string> matches;
		while (auto* entry = readdir(handle)) {
			std::string name = entry->d_name;
			if (name.size() <= 4 || trimLower(name.substr(name.size() - 4)) != ".vcv")
				continue;
			std::string stem = trimLower(name.substr(0, name.size() - 4));
			if (stem == wanted)
				matches.push_back(system::join(dir, name));
		}
		closedir(handle);
		if (matches.empty()) {
			error = "I couldn't find a patch called " + requested + ". Nothing was loaded.";
			return false;
		}
		if (matches.size() > 1) {
			error = "That patch name matches several files. Say its full path. Nothing was loaded.";
			return false;
		}
		resolved = matches[0];
		return true;
	}

	Outcome executeRack(json_t* intentJ) {
		const char* actionRaw = json_string_value(json_object_get(intentJ, "action"));
		std::string action = actionRaw ? actionRaw : "";

		if (action == "connect_cable")
			return executeCable(intentJ, true);
		if (action == "disconnect_cable")
			return executeCable(intentJ, false);
		if (action == "add_module")
			return executeAddModule(intentJ);
		if (action == "read_level")
			return executeReadLevel(intentJ);
		if (action == "list_modules_by_tag")
			return executeListModulesByTag(intentJ);
		if (action == "save_preset")
			return executeSavePreset(intentJ);
		if (action == "recall_preset")
			return executeRecallPreset(intentJ);
		if (action == "list_presets")
			return executeListPresets();
		if (action == "list_factory_presets")
			return executeListFactoryPresets(intentJ);
		if (action == "recall_factory_preset")
			return executeRecallFactoryPreset(intentJ);
		if (action == "search_modules")
			return executeSearchModules(intentJ);
		if (action == "move_module")
			return executeMoveModule(intentJ);
		if (action == "swap_modules")
			return executeSwapModules(intentJ);
		if (action == "copy_settings")
			return executeCopySettings(intentJ);
		if (action == "reset_meters")
			return executeResetMeters();
		if (action == "disconnect_cable_by_color")
			return executeDisconnectCableByColor(intentJ);
		if (action == "delete_preset")
			return executeDeletePreset(intentJ);
		if (action == "rename_preset")
			return executeRenamePreset(intentJ);
		if (action == "open_manual")
			return executeOpenManual(intentJ);
		if (action == "list_brands")
			return executeListBrands();
		if (action == "list_templates")
			return executeListTemplates();
		if (action == "diff_vs_saved")
			return executeDiffVsSaved();
		if (action == "list_favorites")
			return executeListFavorites();
		if (action == "add_favorite")
			return executeAddFavorite(intentJ);
		if (action == "search_presets")
			return executeSearchPresets(intentJ);
		if (action == "recall_preset_global")
			return executeRecallPresetGlobal(intentJ);
		if (action == "add_random_module")
			return executeAddRandomModule(intentJ);

		if (action == "load_patch") {
			json_t* confirmedJ = json_object_get(intentJ, "confirmed");
			if (!(json_is_boolean(confirmedJ) && json_boolean_value(confirmedJ)))
				return outcomeError("Loading a patch replaces the current rack, so I need the command said again to confirm. Nothing was loaded.");
			const char* pathRaw = json_string_value(json_object_get(intentJ, "path"));
			if (!pathRaw)
				return outcomeError("No patch path was given. Nothing was loaded.");
			std::string resolved;
			std::string error;
			if (!resolveNamedPatch(pathRaw, resolved, error))
				return outcomeError(error);
			APP->patch->loadAction(resolved);
			std::string message = "Patch loaded: " + resolved;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "patch_path", json_string(resolved.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "save_patch") {
			const char* pathRaw = json_string_value(json_object_get(intentJ, "path"));
			if (!pathRaw || !pathRaw[0])
				return outcomeError("No patch path was given. Nothing was saved.");
			std::string requested = pathRaw;
			std::string resolved;
			if (requested.find('/') != std::string::npos) {
				resolved = requested[0] == '/' ? requested : system::join(asset::userDir, requested);
			}
			else {
				resolved = system::join(asset::user("patches"), requested);
			}
			if (resolved.size() < 4 || trimLower(resolved.substr(resolved.size() - 4)) != ".vcv")
				resolved += ".vcv";
			size_t slash = resolved.find_last_of('/');
			if (slash != std::string::npos)
				system::createDirectories(resolved.substr(0, slash));
			APP->patch->save(resolved);
			std::string message = "Patch saved: " + resolved;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "patch_path", json_string(resolved.c_str()));
			return outcomeOk(message, details);
		}

		json_t* targetJ = json_object_get(intentJ, "target");
		std::string label;
		std::string error;
		app::ModuleWidget* mw = resolveModuleTarget(targetJ, error, &label);
		if (!mw)
			return outcomeError(error);

		if (action == "bypass_module") {
			bool bypassed = json_boolean_value(json_object_get(intentJ, "bypassed"));
			if (mw->module->isBypassed() == bypassed) {
				std::string message = label + (bypassed ? " is already bypassed." : " is already not bypassed.");
				return outcomeOk(message, detailsWithMessage(message));
			}
			mw->bypassAction(bypassed);
			std::string message = label + (bypassed ? " bypassed." : " no longer bypassed.");
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			json_object_set_new(details, "bypassed", json_boolean(bypassed));
			return outcomeOk(message, details);
		}
		if (action == "reset_module") {
			mw->resetAction();
			std::string message = "Reset " + label;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "randomize_module") {
			mw->randomizeAction();
			std::string message = "Randomized " + label;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "disconnect_all_cables") {
			mw->disconnectAction();
			std::string message = "Disconnected all cables on " + label;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "duplicate_module") {
			bool withCables = json_is_boolean(json_object_get(intentJ, "with_cables")) &&
			                  json_boolean_value(json_object_get(intentJ, "with_cables"));
			std::set<int64_t> before;
			for (auto* candidate : rackModules())
				before.insert(candidate->module->id);
			int64_t originalId = mw->module->id;
			mw->cloneAction(withCables);
			std::string newLabel = label;
			ModuleLabelInfo info = computeModuleLabels(rackModules(), loadCustomNames());
			for (auto* candidate : rackModules()) {
				if (!before.count(candidate->module->id)) {
					auto it = info.byId.find(candidate->module->id);
					if (it != info.byId.end())
						newLabel = it->second;
				}
			}
			(void)originalId;
			std::string message = "Duplicated " + label + (withCables ? " with its cables" : "") + ". The copy is " + newLabel + ".";
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(newLabel.c_str()));
			json_object_set_new(details, "original_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "remove_module") {
			json_t* confirmedJ = json_object_get(intentJ, "confirmed");
			if (!(json_is_boolean(confirmedJ) && json_boolean_value(confirmedJ)))
				return outcomeError("Removing " + label + " needs the command said again to confirm. Nothing was removed.");
			mw->removeAction();
			std::string message = "Removed " + label;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			return outcomeOk(message, details);
		}
		if (action == "rename_module") {
			const char* nameRaw = json_string_value(json_object_get(intentJ, "name"));
			if (!nameRaw)
				return outcomeError("No new name was given. Nothing was renamed.");
			int64_t moduleId = mw->module->id;
			std::map<int64_t, std::string> names = loadCustomNames();
			std::string oldName = names.count(moduleId) ? names[moduleId] : "";
			std::string newName = sanitizeModuleName(nameRaw);
			std::string writeError;
			if (!safeWriteCustomName(moduleId, newName, writeError))
				return outcomeError(writeError);
			auto* h = new RenameModuleAction;
			h->moduleId = moduleId;
			h->oldName = oldName;
			h->newName = newName;
			APP->history->push(h);
			std::string shownName = newName.empty() ? label : newName;
			std::string message = "Renamed " + label + " to " + shownName;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "module_id", json_integer(moduleId));
			json_object_set_new(details, "name", json_string(newName.c_str()));
			json_object_set_new(details, "module_label", json_string(label.c_str()));
			json_object_set_new(details, "warning",
			                    json_string("RackAccess will speak the new name after it reloads patch names. Mantra uses it immediately."));
			return outcomeOk(message, details);
		}

		return outcomeError("Unsupported rack action: " + action);
	}

	Outcome executeUndoRedo(bool undo) {
		if (!APP || !APP->history)
			return outcomeError("Rack history is unavailable.");
		if (undo) {
			if (!APP->history->canUndo())
				return outcomeError("Nothing to undo.");
			std::string name = APP->history->getUndoName();
			APP->history->undo();
			std::string message = "Undid: " + name;
			json_t* details = detailsWithMessage(message);
			json_object_set_new(details, "action_name", json_string(name.c_str()));
			return outcomeOk(message, details);
		}
		if (!APP->history->canRedo())
			return outcomeError("Nothing to redo.");
		std::string name = APP->history->getRedoName();
		APP->history->redo();
		std::string message = "Redid: " + name;
		json_t* details = detailsWithMessage(message);
		json_object_set_new(details, "action_name", json_string(name.c_str()));
		return outcomeOk(message, details);
	}

	Outcome executeEnvelope(json_t* envelopeJ) {
		if (!json_is_object(envelopeJ))
			return outcomeError("Invalid envelope.");
		const char* domainRaw = json_string_value(json_object_get(envelopeJ, "domain"));
		json_t* intentJ = json_object_get(envelopeJ, "intent");
		if (!domainRaw || !json_is_object(intentJ))
			return outcomeError("Invalid envelope: expected domain and intent.");
		std::string domain = domainRaw;
		const char* actionRaw = json_string_value(json_object_get(intentJ, "action"));
		std::string action = actionRaw ? actionRaw : "";
		if (domain == "transport" && action == "undo")
			return executeUndoRedo(true);
		if (domain == "transport" && action == "redo")
			return executeUndoRedo(false);
		if (domain == "parameters")
			return executeParameters(intentJ);
		if (domain == "rack")
			return executeRack(intentJ);
		return outcomeError("Unsupported action: " + domain + "." + action);
	}

	void drainInbound() {
		std::queue<std::string> local;
		{
			std::lock_guard<std::mutex> lock(inboundMutex_);
			std::swap(local, inbound_);
		}
		bool sawIntent = false;
		while (!local.empty()) {
			std::string raw = local.front();
			local.pop();
			json_error_t error{};
			json_t* rootJ = json_loads(raw.c_str(), 0, &error);
			if (!rootJ)
				continue;
			const char* typeRaw = json_string_value(json_object_get(rootJ, "type"));
			std::string type = typeRaw ? typeRaw : "";
			if (type == "intent") {
				json_t* payload = json_object_get(rootJ, "payload");
				std::vector<json_t*> envelopes;
				if (json_is_object(payload)) {
					envelopes.push_back(payload);
				}
				else if (json_is_array(payload)) {
					size_t count = json_array_size(payload);
					for (size_t i = 0; i < count; i++)
						envelopes.push_back(json_array_get(payload, i));
				}
				if (!envelopes.empty())
					sawIntent = true;

				std::vector<std::string> ids;
				std::vector<json_t*> results;
				for (json_t* envelope : envelopes) {
					if (!json_is_object(envelope))
						continue;
					std::string id;
					json_t* idJ = json_object_get(envelope, "id");
					if (json_is_string(idJ) && json_string_value(idJ)[0]) {
						id = json_string_value(idJ);
					}
					else {
						id = "mantra-" + std::to_string(++execCounter_);
					}
					ids.push_back(id);
					Outcome outcome = executeEnvelope(envelope);
					json_t* resultJ = json_object();
					json_object_set_new(resultJ, "type", json_string("result"));
					json_object_set_new(resultJ, "id", json_string(id.c_str()));
					json_object_set_new(resultJ, "status", json_string(outcome.ok ? "ok" : "error"));
					json_object_set_new(resultJ, "details",
					                    outcome.details ? outcome.details : detailsWithMessage(outcome.message));
					results.push_back(resultJ);
				}

				if (!ids.empty()) {
					json_t* ackJ = json_object();
					json_object_set_new(ackJ, "type", json_string("ack"));
					json_t* idsJ = json_array();
					for (auto& id : ids)
						json_array_append_new(idsJ, json_string(id.c_str()));
					json_object_set_new(ackJ, "ids", idsJ);
					json_object_set_new(ackJ, "status", json_string("accepted"));
					char* ackDumped = json_dumps(ackJ, JSON_COMPACT);
					if (ackDumped) {
						server_.sendText(ackDumped);
						std::free(ackDumped);
					}
					json_decref(ackJ);
				}
				for (json_t* resultJ : results) {
					char* dumped = json_dumps(resultJ, JSON_COMPACT);
					if (dumped) {
						server_.sendText(dumped);
						std::free(dumped);
					}
					json_decref(resultJ);
				}
			}
			json_decref(rootJ);
		}
		if (sawIntent)
			snapshotRequested_.store(true);
	}

	void updateStatus(bool on) {
		if (!statusField_)
			return;
		std::string status;
		if (!on) {
			status = "Off";
		}
		else if (!serverRunning_) {
			status = "Port in use";
		}
		else if (server_.isConnected()) {
			status = "Connected, " + std::to_string(moduleCount_) + " modules, " + std::to_string(cableCount_) + " cables";
		}
		else {
			status = "Listening on " + std::to_string(server_.port());
		}
		if (statusField_->getText() != status)
			statusField_->setLockedText(status);
	}

	// Spoken labels follow the RackAccess convention exactly, so a module
	// sounds the same in both places: personal name if one exists, else
	// model name, numbered when duplicated, with ", Model" appended
	// after a personal name.
	std::string buildStateMessage() {
		if (!APP || !APP->scene || !APP->scene->rack)
			return "";

		app::RackWidget* rack = APP->scene->rack;
		std::vector<app::ModuleWidget*> mods;
		for (auto* mw : rack->getModules()) {
			if (mw && mw->module)
				mods.push_back(mw);
		}
		std::vector<app::CableWidget*> cables = rack->getCompleteCables();
		std::map<int64_t, std::string> customNames = loadCustomNames();
		const std::set<app::ModuleWidget*>& selected = rack->getSelected();

		ModuleLabelInfo labelInfo = computeModuleLabels(mods, customNames);
		std::vector<std::string> customOf = labelInfo.customs;
		std::vector<std::string> modelOf = labelInfo.models;
		std::vector<std::string> labelOf = labelInfo.labels;
		std::map<int64_t, std::string> labelById = labelInfo.byId;

		moduleCount_ = static_cast<int>(mods.size());
		cableCount_ = static_cast<int>(cables.size());

		json_t* stateJ = json_object();
		json_object_set_new(stateJ, "host", json_string("vcv-rack"));
		json_object_set_new(stateJ, "state_version", json_integer(1));
		if (APP->patch && !APP->patch->path.empty())
			json_object_set_new(stateJ, "patch_path", json_string(APP->patch->path.c_str()));
		else
			json_object_set_new(stateJ, "patch_path", json_null());
		json_object_set_new(stateJ, "patch_saved", json_boolean(APP->history && APP->history->isSaved()));
		json_object_set_new(stateJ, "module_count", json_integer(moduleCount_));
		json_object_set_new(stateJ, "cable_count", json_integer(cableCount_));
		json_object_set_new(stateJ, "sample_rate", jsonNumber(APP->engine ? APP->engine->getSampleRate() : 0));
		json_object_set_new(stateJ, "engine_load", jsonNumber(APP->engine ? APP->engine->getMeterAverage() : 0));
		json_object_set_new(stateJ, "mantra_port", json_integer(server_.port()));
		json_object_set_new(stateJ, "mantra_connected", json_boolean(server_.isConnected()));
		json_object_set_new(stateJ, "engine_frames", json_integer(APP->engine ? APP->engine->getFrame() : 0));
		// The active audio device name is not reachable through a stable
		// plugin API, so this reports null; the front end says so honestly.
		json_object_set_new(stateJ, "audio_device", json_null());
		json_object_set_new(stateJ, "undo_name",
		                    APP->history && APP->history->canUndo() ? json_string(APP->history->getUndoName().c_str()) : json_null());
		json_object_set_new(stateJ, "redo_name",
		                    APP->history && APP->history->canRedo() ? json_string(APP->history->getRedoName().c_str()) : json_null());

		json_t* selectedJ = json_array();
		for (size_t i = 0; i < mods.size(); i++) {
			if (selected.count(mods[i]))
				json_array_append_new(selectedJ, json_integer(mods[i]->module->id));
		}
		json_object_set_new(stateJ, "selected_module_ids", selectedJ);

		int missingCount = 0;
		json_t* modulesJ = json_array();
		for (size_t i = 0; i < mods.size(); i++) {
			auto* mw = mods[i];
			engine::Module* module = mw->module;
			json_t* moduleJ = json_object();
			json_object_set_new(moduleJ, "id", json_integer(module->id));
			json_object_set_new(moduleJ, "label", json_string(labelOf[i].c_str()));
			if (customOf[i].empty())
				json_object_set_new(moduleJ, "custom_name", json_null());
			else
				json_object_set_new(moduleJ, "custom_name", json_string(customOf[i].c_str()));
			json_object_set_new(moduleJ, "model_name", json_string(modelOf[i].c_str()));
			json_object_set_new(moduleJ, "plugin_slug",
			                    json_string(mw->model && mw->model->plugin ? mw->model->plugin->slug.c_str() : ""));
			json_object_set_new(moduleJ, "model_slug", json_string(mw->model ? mw->model->slug.c_str() : ""));
			json_object_set_new(moduleJ, "description", json_string(mw->model ? mw->model->description.c_str() : ""));
			json_object_set_new(moduleJ, "manual_url", json_string(mw->model ? mw->model->getManualUrl().c_str() : ""));
			json_object_set_new(moduleJ, "plugin_brand",
			                    json_string(mw->model && mw->model->plugin ? mw->model->plugin->brand.c_str() : ""));
			json_t* tagsJ = json_array();
			if (mw->model) {
				for (int tagId : mw->model->tagIds) {
					std::string tagName = tag::getTag(tagId);
					if (!tagName.empty())
						json_array_append_new(tagsJ, json_string(tagName.c_str()));
				}
			}
			json_object_set_new(moduleJ, "tags", tagsJ);
			json_object_set_new(moduleJ, "index", json_integer(static_cast<int>(i)));
			json_object_set_new(moduleJ, "bypassed", json_boolean(module->isBypassed()));
			json_object_set_new(moduleJ, "selected", json_boolean(selected.count(mw) > 0));
			json_object_set_new(moduleJ, "missing", json_boolean(mw->model == NULL));
			if (!mw->model)
				missingCount++;
			{
				float pxPerMm = mm2px(1.f);
				float toMm = pxPerMm > 0.f ? 1.f / pxPerMm : 0.f;
				json_object_set_new(moduleJ, "pos_x_mm", jsonNumber(mw->box.pos.x * toMm));
				json_object_set_new(moduleJ, "pos_y_mm", jsonNumber(mw->box.pos.y * toMm));
			}

			json_t* paramsJ = json_array();
			for (int p = 0; p < module->getNumParams(); p++) {
				auto* pq = module->getParamQuantity(p);
				json_t* paramJ = json_object();
				json_object_set_new(paramJ, "id", json_integer(p));
				std::string name = pq && !pq->name.empty() ? pq->name : "Parameter " + std::to_string(p + 1);
				json_object_set_new(paramJ, "name", json_string(name.c_str()));
				json_object_set_new(paramJ, "display_value", json_string(pq ? pq->getDisplayValueString().c_str() : ""));
				json_object_set_new(paramJ, "unit", json_string(pq ? pq->unit.c_str() : ""));
				if (pq) {
					json_object_set_new(paramJ, "min_value", jsonNumber(pq->getMinValue()));
					json_object_set_new(paramJ, "max_value", jsonNumber(pq->getMaxValue()));
					json_object_set_new(paramJ, "default_value", jsonNumber(pq->getDefaultValue()));
				}
				if (auto* sq = dynamic_cast<engine::SwitchQuantity*>(pq)) {
					json_t* switchLabelsJ = json_array();
					for (auto& switchLabel : sq->labels)
						json_array_append_new(switchLabelsJ, json_string(switchLabel.c_str()));
					json_object_set_new(paramJ, "switch_labels", switchLabelsJ);
					int switchIndex = 0;
					if (pq && !sq->labels.empty()) {
						switchIndex = static_cast<int>(std::round(pq->getValue() - pq->getMinValue()));
						switchIndex = std::max(0, std::min(switchIndex, static_cast<int>(sq->labels.size()) - 1));
					}
					json_object_set_new(paramJ, "switch_index", json_integer(switchIndex));
				}
				json_array_append_new(paramsJ, paramJ);
			}
			json_object_set_new(moduleJ, "params", paramsJ);

			json_t* inputsJ = json_array();
			for (int p = 0; p < module->getNumInputs(); p++) {
				auto* info = module->getInputInfo(p);
				json_t* portJ = json_object();
				json_object_set_new(portJ, "id", json_integer(p));
				std::string name = info && !info->name.empty() ? info->name : "Input " + std::to_string(p + 1);
				json_object_set_new(portJ, "name", json_string(name.c_str()));
				json_object_set_new(portJ, "connected", json_boolean(module->getInput(p).isConnected()));
				json_object_set_new(portJ, "channels", json_integer(module->getInput(p).getChannels()));
				json_array_append_new(inputsJ, portJ);
			}
			json_object_set_new(moduleJ, "inputs", inputsJ);

			json_t* outputsJ = json_array();
			for (int p = 0; p < module->getNumOutputs(); p++) {
				auto* info = module->getOutputInfo(p);
				json_t* portJ = json_object();
				json_object_set_new(portJ, "id", json_integer(p));
				std::string name = info && !info->name.empty() ? info->name : "Output " + std::to_string(p + 1);
				json_object_set_new(portJ, "name", json_string(name.c_str()));
				json_object_set_new(portJ, "connected", json_boolean(module->getOutput(p).isConnected()));
				json_object_set_new(portJ, "channels", json_integer(module->getOutput(p).getChannels()));
				{
					// Pulse rate from the tracked last second of voltage:
					// rising zero crossings per second, for clocks and LFOs.
					auto found = peakOutputs_.find(std::make_pair(module->id, p));
					if (found != peakOutputs_.end() && found->second.size() >= 4) {
						double now = system::getTime();
						int crossings = 0;
						double firstAt = 0.0;
						double lastAt = 0.0;
						bool haveSpan = false;
						float prev = 0.f;
						bool havePrev = false;
						for (auto& sample : found->second) {
							if (now - sample.first > 1.0)
								continue;
							if (!haveSpan) {
								firstAt = sample.first;
								haveSpan = true;
							}
							lastAt = sample.first;
							if (havePrev && prev < 0.f && sample.second >= 0.f)
								crossings++;
							prev = sample.second;
							havePrev = true;
						}
						double span = lastAt - firstAt;
						if (crossings >= 2 && span > 0.05) {
							double rate = static_cast<double>(crossings) / span;
							json_object_set_new(portJ, "rate_hz", jsonNumber(std::round(rate * 100.0) / 100.0));
						}
					}
				}
				json_array_append_new(outputsJ, portJ);
			}
			json_object_set_new(moduleJ, "outputs", outputsJ);

			json_array_append_new(modulesJ, moduleJ);
		}
		json_object_set_new(stateJ, "modules", modulesJ);
		json_object_set_new(stateJ, "missing_module_count", json_integer(missingCount));

		json_t* cablesJ = json_array();
		for (auto* cw : cables) {
			if (!cw || !cw->cable)
				continue;
			engine::Cable* cable = cw->cable;
			json_t* cableJ = json_object();
			json_object_set_new(cableJ, "id", json_integer(cable->id));
			int64_t outId = cable->outputModule ? cable->outputModule->id : -1;
			int64_t inId = cable->inputModule ? cable->inputModule->id : -1;
			json_object_set_new(cableJ, "output_module_id", json_integer(outId));
			json_object_set_new(cableJ, "output_id", json_integer(cable->outputId));
			json_object_set_new(cableJ, "input_module_id", json_integer(inId));
			json_object_set_new(cableJ, "input_id", json_integer(cable->inputId));
			auto outIt = labelById.find(outId);
			auto inIt = labelById.find(inId);
			json_object_set_new(cableJ, "output_label", json_string(outIt == labelById.end() ? "" : outIt->second.c_str()));
			json_object_set_new(cableJ, "input_label", json_string(inIt == labelById.end() ? "" : inIt->second.c_str()));
			{
				float cr = cw->color.r, cg = cw->color.g, cb = cw->color.b;
				json_t* colorJ = json_array();
				json_array_append_new(colorJ, jsonNumber(cr));
				json_array_append_new(colorJ, jsonNumber(cg));
				json_array_append_new(colorJ, jsonNumber(cb));
				json_object_set_new(cableJ, "color", colorJ);
				json_object_set_new(cableJ, "color_name", json_string(cableColorName(cr, cg, cb).c_str()));
			}
			json_array_append_new(cablesJ, cableJ);
		}
		json_object_set_new(stateJ, "cables", cablesJ);

		// Loudest and silent connected outputs from the tracked history.
		{
			struct PeakEntry { float peak; std::string label; std::string portName; };
			std::vector<PeakEntry> peaks;
			json_t* silentJ = json_array();
			double now = system::getTime();
			for (auto* mw : mods) {
				engine::Module* module = mw->module;
				auto labelIt = labelById.find(module->id);
				std::string moduleLabel = labelIt == labelById.end() ? "" : labelIt->second;
				for (int p = 0; p < module->getNumOutputs(); p++) {
					if (!module->getOutput(p).isConnected())
						continue;
					auto found = peakOutputs_.find(std::make_pair(module->id, p));
					if (found == peakOutputs_.end())
						continue;
					float peak = 0.f;
					for (auto& sample : found->second) {
						if (now - sample.first <= 1.0)
							peak = std::max(peak, std::fabs(sample.second));
					}
					auto* info = module->getOutputInfo(p);
					std::string portName = info && !info->name.empty() ? info->name : "Output " + std::to_string(p + 1);
					peaks.push_back({peak, moduleLabel, portName});
					if (peak < 0.01f && json_array_size(silentJ) < 20) {
						json_array_append_new(silentJ, json_string((moduleLabel + " " + portName).c_str()));
					}
				}
			}
			std::sort(peaks.begin(), peaks.end(), [](const PeakEntry& a, const PeakEntry& b) { return a.peak > b.peak; });
			json_t* loudestJ = json_array();
			for (size_t i = 0; i < peaks.size() && i < 3; i++) {
				json_t* entryJ = json_object();
				json_object_set_new(entryJ, "module_label", json_string(peaks[i].label.c_str()));
				json_object_set_new(entryJ, "port_name", json_string(peaks[i].portName.c_str()));
				json_object_set_new(entryJ, "peak_volts", jsonNumber(peaks[i].peak));
				json_array_append_new(loudestJ, entryJ);
			}
			json_object_set_new(stateJ, "loudest_outputs", loudestJ);
			json_object_set_new(stateJ, "silent_outputs", silentJ);

			json_t* stereoJ = json_array();
			for (auto* mw : mods) {
				engine::Module* module = mw->module;
				auto labelIt = labelById.find(module->id);
				std::string moduleLabel = labelIt == labelById.end() ? "" : labelIt->second;
				int leftIdx = -1;
				int rightIdx = -1;
				for (int p = 0; p < module->getNumOutputs(); p++) {
					auto* info = module->getOutputInfo(p);
					std::string pname = trimLower(info ? info->name : "");
					if (leftIdx < 0 && (pname.find("left") != std::string::npos || pname == "l" || pname.size() > 2 && pname.substr(pname.size() - 2) == " l"))
						leftIdx = p;
					else if (rightIdx < 0 && (pname.find("right") != std::string::npos || pname == "r" || pname.size() > 2 && pname.substr(pname.size() - 2) == " r"))
						rightIdx = p;
				}
				if (leftIdx < 0 || rightIdx < 0)
					continue;
				auto peakOf = [&](int portId) {
					auto found = peakOutputs_.find(std::make_pair(module->id, portId));
					if (found == peakOutputs_.end())
						return 0.f;
					float peak = 0.f;
					for (auto& sample : found->second) {
						if (now - sample.first <= 1.0)
							peak = std::max(peak, std::fabs(sample.second));
					}
					return peak;
				};
				float leftPeak = peakOf(leftIdx);
				float rightPeak = peakOf(rightIdx);
				float sum = leftPeak + rightPeak;
				float balance = sum > 0.0001f ? (rightPeak - leftPeak) / sum : 0.f;
				json_t* entryJ = json_object();
				json_object_set_new(entryJ, "module_label", json_string(moduleLabel.c_str()));
				json_object_set_new(entryJ, "balance", jsonNumber(balance));
				json_object_set_new(entryJ, "left_peak", jsonNumber(leftPeak));
				json_object_set_new(entryJ, "right_peak", jsonNumber(rightPeak));
				json_array_append_new(stereoJ, entryJ);
			}
			json_object_set_new(stateJ, "stereo_images", stereoJ);
		}

		json_t* wrapperJ = json_object();
		json_object_set_new(wrapperJ, "type", json_string("state"));
		json_object_set_new(wrapperJ, "state", stateJ);

		char* dumped = json_dumps(wrapperJ, JSON_COMPACT);
		std::string result = dumped ? dumped : "";
		if (dumped)
			std::free(dumped);
		json_decref(wrapperJ);
		return result;
	}
};

Model* modelMantraRack = createModel<MantraRackModule, MantraRackWidget>("MantraRack");

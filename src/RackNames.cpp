#include "RackNames.hpp"

#include <jansson.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>

namespace {

bool fileExists(const std::string& path) {
	return ::access(path.c_str(), F_OK) == 0;
}

} // namespace

std::string sanitizeModuleName(const std::string& value) {
	std::string out;
	for (char ch : value) {
		unsigned char c = static_cast<unsigned char>(ch);
		if (c < 0x20)
			continue;
		out += ch;
	}
	size_t first = 0;
	while (first < out.size() && std::isspace(static_cast<unsigned char>(out[first])))
		first++;
	size_t last = out.size();
	while (last > first && std::isspace(static_cast<unsigned char>(out[last - 1])))
		last--;
	out = out.substr(first, last - first);
	if (out.size() > 80)
		out = out.substr(0, 80);
	return out;
}

std::map<int64_t, std::string> loadCustomNamesFromPath(const std::string& filePath) {
	std::map<int64_t, std::string> names;
	if (!fileExists(filePath))
		return names;
	json_error_t error{};
	json_t* rootJ = json_load_file(filePath.c_str(), 0, &error);
	if (!rootJ)
		return names;
	json_t* namesJ = json_object_get(rootJ, "names");
	const char* key = NULL;
	json_t* nameJ = NULL;
	json_object_foreach(namesJ, key, nameJ) {
		if (!json_is_string(nameJ))
			continue;
		try {
			names[std::stoll(key)] = json_string_value(nameJ);
		}
		catch (...) {
		}
	}
	json_decref(rootJ);
	return names;
}

bool safeWriteCustomNameToAutosaveDir(const std::string& autosaveDir, int64_t moduleId,
                                      const std::string& rawName, std::string& error) {
	std::string cleanName = sanitizeModuleName(rawName);
	std::string path = autosaveDir + "/rack-access.json";
	bool exists = fileExists(path);

	json_t* rootJ = NULL;
	if (exists) {
		json_error_t loadError{};
		rootJ = json_load_file(path.c_str(), 0, &loadError);
		if (!rootJ) {
			error = "The module names file could not be read, so nothing was changed.";
			return false;
		}
		if (!json_is_object(rootJ)) {
			error = "The module names file is damaged, so nothing was changed.";
			json_decref(rootJ);
			return false;
		}
	}
	else {
		rootJ = json_object();
	}

	json_t* namesJ = json_object_get(rootJ, "names");
	if (namesJ && !json_is_object(namesJ)) {
		error = "The module names file is damaged, so nothing was changed.";
		json_decref(rootJ);
		return false;
	}
	if (!namesJ) {
		namesJ = json_object();
		json_object_set_new(rootJ, "names", namesJ);
	}

	std::string key = std::to_string(moduleId);
	if (cleanName.empty())
		json_object_del(namesJ, key.c_str());
	else
		json_object_set_new(namesJ, key.c_str(), json_string(cleanName.c_str()));

	if (json_object_size(namesJ) == 0) {
		json_decref(rootJ);
		if (exists)
			std::remove(path.c_str());
		return true;
	}

	std::string tempPath = path + ".tmp-" + std::to_string(static_cast<long long>(::getpid()));
	if (json_dump_file(rootJ, tempPath.c_str(), JSON_INDENT(2)) != 0) {
		json_decref(rootJ);
		std::remove(tempPath.c_str());
		error = "The new module names file could not be written, so nothing was changed.";
		return false;
	}
	json_decref(rootJ);
	if (std::rename(tempPath.c_str(), path.c_str()) != 0) {
		std::remove(tempPath.c_str());
		error = "The new module names file could not be installed, so nothing was changed.";
		return false;
	}
	return true;
}

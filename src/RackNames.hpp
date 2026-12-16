#pragma once

#include <cstdint>
#include <map>
#include <string>

// RackAccess personal module names live in rack-access.json inside the
// patch autosave folder, keyed by native Rack module id. These helpers
// are deliberately free of Rack app globals so the file safety behaviour
// can be unit tested standalone.

std::map<int64_t, std::string> loadCustomNamesFromPath(const std::string& filePath);

std::string sanitizeModuleName(const std::string& value);

// Safely set or clear one entry. The file is re-read and parsed first; if
// it does not parse, nothing is written. Only the target entry changes,
// every other key and entry is preserved, and new contents go to a
// temporary file in the same folder renamed over the original in one
// step, so the original is never truncated in place. An empty final
// names map removes the file, mirroring RackAccess's own behaviour.
bool safeWriteCustomNameToAutosaveDir(const std::string& autosaveDir, int64_t moduleId,
                                      const std::string& rawName, std::string& error);

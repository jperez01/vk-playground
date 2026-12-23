// Assimp model import into CPU-side scene data.

#pragma once

#include <optional>
#include <string>
#include "scene_import.h"

// CPU only and thread-safe: Assimp import plus conversion. Returns nothing when the file cannot be imported.
std::optional<SceneImport> importModel(const std::string& filePath);

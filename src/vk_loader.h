// Assimp model import into CPU-side scene data.

#pragma once

#include <optional>
#include <set>
#include <string>
#include <utility>
#include "scene_import.h"

// CPU only and thread-safe: Assimp import plus conversion. Returns nothing when the file cannot be imported.
std::optional<SceneImport> importModel(const std::string& filePath);

// Every texture index and sampler pair the materials use. Each needs one slot in the global texture array.
std::set<std::pair<int, SamplerDesc>> sampledTextures(const SceneImport& import);

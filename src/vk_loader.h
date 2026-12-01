// glTF and Assimp scene loading into GPU meshes, materials and a node hierarchy.

#pragma once

#include "scene.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include "scene_import.h"

class VulkanEngine;

std::optional<std::shared_ptr<LoadedScene>> loadGltf(VulkanEngine* engine, std::string_view filePath);

// CPU only and thread-safe: Assimp import plus conversion. Returns nothing when the file cannot be imported.
std::optional<SceneImport> importModel(const std::string& filePath);

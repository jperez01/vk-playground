
# Reusable CPU rendering math; consumers inherit headers, GLM, and language settings.
add_library(rendering_math STATIC
  rendering_math.h
  rendering_math.cpp
)
target_compile_features(rendering_math PUBLIC cxx_std_20)
target_compile_definitions(rendering_math PUBLIC GLM_FORCE_DEPTH_ZERO_TO_ONE)
target_include_directories(rendering_math PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(rendering_math PUBLIC glm)

# Add source to this project's executable.
add_library (vkguide_shared STATIC
  vk_types.h
  runtime_paths.h
  runtime_paths.cpp
  vk_initializers.cpp
  vk_initializers.h
  vk_images.h
  vk_images.cpp 
  vk_descriptors.h
  vk_descriptors.cpp
  vk_pipelines.h
  vk_pipelines.cpp
  camera.cpp
  camera.h
  vk_resources.h
  vk_resources.cpp
  vk_deletion_queue.h
  vk_deletion_queue.cpp
  retire_queue.h
  texture_slot_pool.h
)

set_property(TARGET vkguide_shared PROPERTY CXX_STANDARD 20)
target_compile_definitions(vkguide_shared PUBLIC GLM_FORCE_DEPTH_ZERO_TO_ONE)

target_include_directories(vkguide_shared PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(vkguide_shared PUBLIC vma glm Vulkan::Vulkan fmt::fmt stb_image SDL2::SDL2)

target_precompile_headers(vkguide_shared PUBLIC <optional> <vector> <memory> <string> <vector> <unordered_map> <glm/mat4x4.hpp>  <glm/vec4.hpp> <vulkan/vulkan.h>)

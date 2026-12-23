
# Add source to this project's executable.
add_executable (demo
  main.cpp
  vk_engine.cpp
  vk_engine.h
  gpu_profiler.cpp
  gpu_profiler.h
  upload_batch.h
  editor_guides.h
  editor_guides.cpp
  upload_batch.cpp
  frame_overlap.h
  surface_binder.h
  cpu_draw_list.h
  cpu_draw_list.cpp
  gpu_scene.h
  gpu_scene.cpp
  gpu_culler.h
  gpu_culler.cpp
  shadow_pass.h
  shadow_pass.cpp
  bloom_pass.h
  bloom_pass.cpp
  depth_pyramid_pass.h
  depth_pyramid_pass.cpp
  cluster_cull_pass.h
  cluster_cull_pass.cpp
  asset_streamer.cpp
  asset_streamer.h
  scene_import.h

  vk_loader.h
  vk_loader.cpp
  scene.h
  scene.cpp
  model/model.cpp
  model/dds.cpp
  model/dds.h
  model/model.h
        app/application.cpp
        app/application.h
        app/ui.cpp
        app/ui.h
        app/transform_gizmo.cpp
        app/transform_gizmo.h
        app/scene_picking.cpp
        app/scene_picking.h
        app/orientation_widget.cpp
        app/orientation_widget.h
)

find_package(assimp CONFIG REQUIRED)
find_package(Taskflow CONFIG REQUIRED)
find_package(nfd CONFIG REQUIRED)

set_property(TARGET demo PROPERTY CXX_STANDARD 20)
set_property(TARGET demo PROPERTY VS_DEBUGGER_WORKING_DIRECTORY $<TARGET_FILE_DIR:demo>)

target_include_directories(demo PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(demo vkguide_shared rendering_math vkbootstrap imgui imguizmo imviewguizmo fastgltf::fastgltf assimp::assimp nfd::nfd Taskflow::Taskflow)
add_dependencies(demo RuntimeResources)

add_custom_command(TARGET demo POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_RUNTIME_DLLS:demo> $<TARGET_FILE_DIR:demo>
  COMMAND_EXPAND_LISTS
)
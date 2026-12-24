# CPU-only tests: no window, GPU or Vulkan driver. See docs/TESTING_PLAN.md.
add_executable(unit_tests EXCLUDE_FROM_ALL
    main.cpp
    test_support.h
    camera_test.cpp
    dds_test.cpp
    image.cpp
    image.h
    image_test.cpp
    model_import_test.cpp
    retire_queue_test.cpp
    scene_picking_test.cpp
)
set_target_properties(unit_tests PROPERTIES
    CXX_STANDARD 20
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(unit_tests PRIVATE scene_cpu doctest)
add_test(NAME unit_tests COMMAND unit_tests)

# Runs the renderer, so it needs a Vulkan driver. Not in ctest: machines without one still run the tests above.
add_executable(render_tests EXCLUDE_FROM_ALL
    main.cpp
    image.cpp
    image.h
    render_test.cpp
)
target_compile_features(render_tests PRIVATE cxx_std_20)
target_compile_definitions(render_tests PRIVATE
    TEST_ASSETS="${CMAKE_CURRENT_SOURCE_DIR}/assets"
    APPROVED_IMAGES="${CMAKE_CURRENT_SOURCE_DIR}/approved"
    RENDER_OUTPUT="${CMAKE_CURRENT_BINARY_DIR}/render-output"
)
target_link_libraries(render_tests PRIVATE renderer doctest)
# The renderer reads shaders and fonts from its executable's folder, so this goes next to demo.
add_dependencies(render_tests RuntimeResources)
add_custom_command(TARGET render_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_RUNTIME_DLLS:render_tests> $<TARGET_FILE_DIR:render_tests>
    COMMAND_EXPAND_LISTS
)

# CPU-only tests: no window, GPU or Vulkan driver. See docs/TESTING_PLAN.md.
add_executable(unit_tests EXCLUDE_FROM_ALL
    main.cpp
    test_support.h
    camera_test.cpp
    dds_test.cpp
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

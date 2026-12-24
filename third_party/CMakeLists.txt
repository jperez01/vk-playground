find_package(Vulkan REQUIRED)

add_library(vkbootstrap STATIC)
add_library(glm INTERFACE)
add_library(vma INTERFACE)

add_library(stb_image INTERFACE)

add_subdirectory(fmt EXCLUDE_FROM_ALL)

# SDL 2.28 defaults to SDL_LIBC=OFF on MSVC and links with /NODEFAULTLIB.
# On ARM64, unoptimized (/Od) builds lower _Interlocked* intrinsics to CRT
# helper calls, so the Debug link fails without the C runtime. AddressSanitizer
# needs the C runtime too.
if(MSVC AND (ENABLE_ASAN OR CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "ARM64"))
  set(SDL_LIBC ON CACHE BOOL "Use the system C library" FORCE)
endif()
add_subdirectory(SDL EXCLUDE_FROM_ALL)

target_sources(vkbootstrap PRIVATE 
  vkbootstrap/VkBootstrap.h
  vkbootstrap/VkBootstrap.cpp
  )

target_include_directories(vkbootstrap PUBLIC vkbootstrap)
target_link_libraries(vkbootstrap PUBLIC Vulkan::Vulkan $<$<BOOL:UNIX>:${CMAKE_DL_LIBS}>)
set_property(TARGET vkbootstrap PROPERTY CXX_STANDARD 20)

#both vma and glm and header only libs so we only need the include path
target_include_directories(vma INTERFACE vma)

target_include_directories(glm INTERFACE glm)

#add_library(sdl2 INTERFACE)

#target_include_directories(sdl2 INTERFACE $ENV{VULKAN_SDK}/Include/SDL2 )
#target_link_directories(sdl2 INTERFACE $ENV{VULKAN_SDK}/Lib )

#target_link_libraries(sdl2 INTERFACE SDL2 SDL2main)

add_library(imgui STATIC)

target_include_directories(imgui PUBLIC imgui)

target_sources(imgui PRIVATE 
  imgui/imgui.h
  imgui/imgui.cpp

  imgui/imgui_demo.cpp
  imgui/imgui_draw.cpp
  imgui/imgui_widgets.cpp
  imgui/imgui_tables.cpp
  imgui/imgui_impl_vulkan.cpp
  imgui/imgui_impl_sdl2.cpp
  )

target_link_libraries(imgui PUBLIC Vulkan::Vulkan SDL2::SDL2)

# Pinned upstream gizmos; sources and MIT licenses are vendored for offline builds.
add_library(imguizmo STATIC ImGuizmo/ImGuizmo.cpp)
target_include_directories(imguizmo PUBLIC ImGuizmo)
target_link_libraries(imguizmo PUBLIC imgui)
set_property(TARGET imguizmo PROPERTY CXX_STANDARD 20)

add_library(imviewguizmo INTERFACE)
target_include_directories(imviewguizmo INTERFACE ImViewGuizmo)
target_link_libraries(imviewguizmo INTERFACE imgui glm)

target_include_directories(stb_image INTERFACE stb_image)

# doctest 2.5.3, used by tests/ only.
add_library(doctest INTERFACE)
target_include_directories(doctest INTERFACE doctest)

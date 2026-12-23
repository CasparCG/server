cmake_minimum_required (VERSION 3.28)
project (screen)

set(SOURCES
	consumer/screen_consumer.cpp
	consumer/screen_consumer.h

	consumer_screen_vertex.h
	consumer_screen_fragment.h

	screen.cpp
	screen.h
)

bin2c("consumer/screen.vert" "consumer_screen_vertex.h" "caspar::screen" "vertex_shader")
bin2c("consumer/screen.frag" "consumer_screen_fragment.h" "caspar::screen" "fragment_shader")

if (MSVC)
else ()
	list(APPEND SOURCES
		util/x11_util.cpp
		util/x11_util.h
	)
endif ()

if (ENABLE_VULKAN)
	list(APPEND SOURCES
		consumer/screen_consumer_vk.cpp
		consumer/screen_consumer_vk.h
	)

	find_program(screen_glslc NAMES glslc HINTS "$ENV{VULKAN_SDK}/Bin" Vulkan::glslc)
	add_custom_command(
		OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/screen_vk.vert.spv
		COMMAND ${screen_glslc} -o ${CMAKE_CURRENT_BINARY_DIR}/screen_vk.vert.spv ${CMAKE_CURRENT_SOURCE_DIR}/consumer/screen_vk.vert
		DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/consumer/screen_vk.vert
	)
	add_custom_command(
		OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/screen_vk.frag.spv
		COMMAND ${screen_glslc} -o ${CMAKE_CURRENT_BINARY_DIR}/screen_vk.frag.spv ${CMAKE_CURRENT_SOURCE_DIR}/consumer/screen_vk.frag
		DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/consumer/screen_vk.frag
	)
	add_custom_target(screen_vk_shaders DEPENDS
		${CMAKE_CURRENT_BINARY_DIR}/screen_vk.vert.spv
		${CMAKE_CURRENT_BINARY_DIR}/screen_vk.frag.spv
	)

	bin2c_generated("screen_vk.vert.spv" "consumer_screen_vk_vertex.h" "caspar::screen" "screen_vk_vertex")
	bin2c_generated("screen_vk.frag.spv" "consumer_screen_vk_fragment.h" "caspar::screen" "screen_vk_fragment")
	list(APPEND SOURCES
		${CMAKE_CURRENT_BINARY_DIR}/consumer_screen_vk_vertex.h
		${CMAKE_CURRENT_BINARY_DIR}/consumer_screen_vk_fragment.h
	)
endif ()

casparcg_add_module_project(screen
	SOURCES ${SOURCES}
	INIT_FUNCTION "screen::init"
)
target_include_directories(screen PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${FFMPEG_INCLUDE_PATH}
)
target_link_libraries(screen PRIVATE accelerator ffmpeg GLEW::glew sfml-system sfml-window)

if (ENABLE_VULKAN)
	add_dependencies(screen screen_vk_shaders)
	target_link_libraries(screen PRIVATE Vulkan::Headers)
endif ()

set_target_properties(screen PROPERTIES FOLDER modules)
source_group(sources\\consumer consumer/*)
source_group(sources ./*)

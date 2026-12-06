# wivrn-agent: the headless "virtual headset" an AI agent wears (see virtual_headset.h).
# Builds on Windows and Linux; only needs the WiVRn common library (and optionally FFmpeg decoders).

add_library(wivrn-agent-core STATIC
	virtual_headset.cpp
	video_decoder.cpp
	vr_view.cpp
)
if (WIN32)
	target_link_libraries(wivrn-agent-core PRIVATE user32 gdi32)
endif()
target_include_directories(wivrn-agent-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(wivrn-agent-core PUBLIC wivrn-common)
target_compile_features(wivrn-agent-core PUBLIC cxx_std_23)

# wivrn_packets.h needs the OpenXR headers
if (WIVRN_BUILD_SERVER OR WIVRN_BUILD_SERVER_LIBRARY)
	target_link_libraries(wivrn-agent-core PUBLIC xrt-external-openxr)
else()
	FetchContent_GetProperties(openxr_loader)
	if (NOT openxr_loader_POPULATED)
		FetchContent_Populate(openxr_loader)
	endif()
	target_include_directories(wivrn-agent-core SYSTEM PUBLIC ${openxr_loader_SOURCE_DIR}/include)
endif()

# h264/h265 need the FFmpeg decoders; without them the agent only accepts raw frames
if (WIN32)
	find_package(FFMPEG)
	if (FFMPEG_FOUND)
		target_include_directories(wivrn-agent-core PRIVATE ${FFMPEG_INCLUDE_DIRS})
		target_link_directories(wivrn-agent-core PRIVATE ${FFMPEG_LIBRARY_DIRS})
		target_link_libraries(wivrn-agent-core PRIVATE ${FFMPEG_LIBRARIES})
		target_compile_definitions(wivrn-agent-core PRIVATE WIVRN_AGENT_HAVE_FFMPEG=1)
	endif()
elseif (PkgConfig_FOUND)
	pkg_check_modules(AGENT_LIBAV IMPORTED_TARGET libavcodec libavutil libswscale)
	if (AGENT_LIBAV_FOUND)
		target_link_libraries(wivrn-agent-core PRIVATE PkgConfig::AGENT_LIBAV)
		target_compile_definitions(wivrn-agent-core PRIVATE WIVRN_AGENT_HAVE_FFMPEG=1)
	endif()
endif()
if (NOT FFMPEG_FOUND AND NOT AGENT_LIBAV_FOUND)
	message(STATUS "wivrn-agent: FFmpeg not found, only the raw codec will be available")
endif()

if (NOT TARGET CLI11::CLI11)
	find_package(CLI11 REQUIRED)
endif()
FetchContent_MakeAvailable(stb)

add_executable(wivrn-agent main.cpp)
target_link_libraries(wivrn-agent PRIVATE wivrn-agent-core CLI11::CLI11)
target_include_directories(wivrn-agent SYSTEM PRIVATE ${stb_SOURCE_DIR})
install(TARGETS wivrn-agent)

if (WIVRN_BUILD_AGENT_PYTHON)
	find_package(Python 3.10 COMPONENTS Interpreter Development.Module REQUIRED)
	find_package(nanobind CONFIG REQUIRED)
	nanobind_add_module(wivrn_agent NB_STATIC python/module.cpp)
	target_link_libraries(wivrn_agent PRIVATE wivrn-agent-core)
	install(TARGETS wivrn_agent LIBRARY DESTINATION python)
endif()

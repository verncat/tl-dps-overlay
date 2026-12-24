cmake_minimum_required(VERSION 3.21)
project(tl-dps-overlay LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
	message(FATAL_ERROR "tl-dps-overlay requires Windows and MSVC.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options(/W4 /WX /permissive- /utf-8)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

# Opt into the Windows visual styles for common controls (including the history tables).
set(TL_WINDOWS_VISUAL_STYLES "/MANIFESTDEPENDENCY:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

add_library(packet src/packet.cpp)
target_include_directories(packet PUBLIC src)

add_library(decoder
	src/protobuf.cpp
	src/stream.cpp
	src/framing.cpp
	src/protocol.cpp
	src/discovery.cpp
	src/decode.cpp)
target_include_directories(decoder PUBLIC src)
target_link_libraries(decoder PUBLIC packet)

add_executable(tl-dps-overlay WIN32 src/main.cpp src/overlay.cpp src/firewall.cpp src/npcap.cpp src/history.cpp src/history_window.cpp src/site_sync.cpp resources/resources.rc)
target_include_directories(tl-dps-overlay PRIVATE resources)
target_link_libraries(tl-dps-overlay PRIVATE packet decoder ws2_32 iphlpapi user32 gdi32 gdiplus shell32 ole32 oleaut32 comctl32 comdlg32 advapi32 dwmapi winhttp)

target_link_options(tl-dps-overlay PRIVATE "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'" ${TL_WINDOWS_VISUAL_STYLES})

# Build the executable straight into the project root (no per-config subfolder),
# so `tl-dps-overlay.exe` lands next to CMakeLists.txt.
set(TL_OUTPUT_DIR "${CMAKE_SOURCE_DIR}" CACHE PATH "Directory for the overlay executable")
set_target_properties(tl-dps-overlay PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY_RELEASE "${TL_OUTPUT_DIR}"
	RUNTIME_OUTPUT_DIRECTORY_DEBUG "${TL_OUTPUT_DIR}"
	RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${TL_OUTPUT_DIR}"
	RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${TL_OUTPUT_DIR}")

install(TARGETS tl-dps-overlay RUNTIME DESTINATION .)

option(TL_BUILD_TESTS "Build TL DPS Overlay tests" OFF)
if(TL_BUILD_TESTS)
	enable_testing()
	add_executable(combat-history-test tests/combat_history.cpp src/history.cpp)
	target_link_libraries(combat-history-test PRIVATE decoder)
	add_test(NAME combat-history COMMAND combat-history-test)

	add_executable(decoder-party-events tests/decoder_party_events.cpp)
	target_link_libraries(decoder-party-events PRIVATE decoder)
	add_test(NAME decoder-party-events COMMAND decoder-party-events)

	add_executable(site-sync-wire-test tests/site_sync_wire.cpp src/site_sync.cpp)
	target_include_directories(site-sync-wire-test PRIVATE src resources)
	target_link_libraries(site-sync-wire-test PRIVATE winhttp advapi32 user32)
	add_test(NAME site-sync-wire COMMAND site-sync-wire-test)

	add_executable(history-window-smoke tests/history_window_smoke.cpp src/overlay.cpp src/history.cpp src/history_window.cpp src/site_sync.cpp resources/resources.rc)
	target_include_directories(history-window-smoke PRIVATE resources)
	target_link_libraries(history-window-smoke PRIVATE decoder user32 gdi32 gdiplus ole32 comctl32 comdlg32 advapi32 dwmapi winhttp)
	target_link_options(history-window-smoke PRIVATE ${TL_WINDOWS_VISUAL_STYLES})
endif()

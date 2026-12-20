# GTA IV Complete Edition (1.2.0.59): no xlive.dll import any more, so the port is an ASI plugin
# loaded by the Ultimate ASI Loader that FusionFix installs. See README.md.
add_library(gtaiv12_steamworks MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv12_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/net_tunnel.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/net_trace.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/net_direct.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/game.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/settings.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fixes.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/lobby.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/session.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/invite.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/voice12.cpp"
    # Voice chat: the SDK's Opus path and the settings window of the 1.0.8.0 build (XLS_GTAIV12 variant).
    "${XLS_SDK_DIR}/src/core/opusvoice.cpp"
    "${XLS_SDK_DIR}/src/core/config.cpp"
    "${XLS_SDK_DIR}/src/core/json.cpp"
    "${XLS_SDK_DIR}/src/core/utils.cpp"
    "${XLS_GAMES_DIR}/gtaiv/src/gtaiv_voice_window.cpp"
    "${XLS_GAMES_DIR}/gtaiv/src/gtaiv_voice.rc")
# Steam headers only: the game's own (older) steam_api.dll is used through exports resolved at run time.
target_include_directories(gtaiv12_steamworks PRIVATE "${XLS_STEAM_INCLUDE}" "${XLS_SDK_DIR}/src" "${XLS_GAMES_DIR}/gtaiv/src")
if(NOT TARGET opus)  # games/gtaiv adds it; only when that folder is not built
    include("${XLS_SDK_DIR}/cmake/CPM.cmake")
    CPMAddPackage(NAME opus GITHUB_REPOSITORY xiph/opus GIT_TAG v1.5.2 OPTIONS
        "OPUS_BUILD_SHARED_LIBRARY OFF" "OPUS_BUILD_TESTING OFF" "OPUS_BUILD_PROGRAMS OFF"
        "OPUS_INSTALL_PKG_CONFIG_MODULE OFF" "OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF"
        "OPUS_DRED OFF" "OPUS_DEEP_PLC OFF" "OPUS_OSCE OFF" "OPUS_STATIC_RUNTIME ON")
endif()
target_link_libraries(gtaiv12_steamworks PRIVATE ws2_32 opus ole32 avrt comctl32 shlwapi)
target_compile_definitions(gtaiv12_steamworks PRIVATE XLS_OPUS=1 XLS_GTAIV12=1 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS)
set_target_properties(gtaiv12_steamworks PROPERTIES
    CXX_STANDARD 17
    OUTPUT_NAME "GTAIV.Steamworks"
    SUFFIX ".asi"
    FOLDER "gtaiv12")

xls_add_release(gtaiv12 FILES "$<TARGET_FILE:gtaiv12_steamworks>" DEPENDS gtaiv12_steamworks)

# GTA IV: the SDK xlive.dll plus the title's own patches (games/gtaiv/src), and the standard release.
set(GTAIV_VOICE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv_voice_window.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv_menu_cleanup.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv_voice.rc")
target_sources(xlive PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv_patches.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/gtaiv_watchdog.cpp" ${GTAIV_VOICE_SOURCES})
target_link_libraries(xlive PRIVATE comctl32)

# Our own voice path (sdk/src/core/opusvoice.cpp): WASAPI capture and playback, Opus in between.
include("${XLS_SDK_DIR}/cmake/CPM.cmake")
CPMAddPackage(
    NAME opus
    GITHUB_REPOSITORY xiph/opus
    GIT_TAG v1.5.2
    OPTIONS
        "OPUS_BUILD_SHARED_LIBRARY OFF"
        "OPUS_BUILD_TESTING OFF"
        "OPUS_BUILD_PROGRAMS OFF"
        "OPUS_INSTALL_PKG_CONFIG_MODULE OFF"
        "OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF"
        "OPUS_DRED OFF"
        "OPUS_DEEP_PLC OFF"
        "OPUS_OSCE OFF"
        "OPUS_STATIC_RUNTIME ON"   # xlive.dll links the static CRT; opus picks the DLL one by default
)
target_link_libraries(xlive PRIVATE opus ole32 avrt)
target_compile_definitions(xlive PRIVATE XLS_OPUS=1)

xls_add_standard_release(gtaiv)

# Offline check of the Opus path (not part of the release): microphone -> Opus -> output.
option(XLS_BUILD_OPUS_TEST "Build tests/opus_loopback.exe" OFF)
if(XLS_BUILD_OPUS_TEST)
    add_executable(opus_loopback
        "${PROJECT_SOURCE_DIR}/tests/opus_loopback.cpp"
        "${XLS_SDK_DIR}/src/core/opusvoice.cpp"
        "${XLS_SDK_DIR}/src/core/config.cpp"
        "${XLS_SDK_DIR}/src/core/json.cpp"
        "${XLS_SDK_DIR}/src/core/log.cpp"
        "${XLS_SDK_DIR}/src/core/utils.cpp"
        ${GTAIV_VOICE_SOURCES})
    target_include_directories(opus_loopback PRIVATE "${XLS_SDK_DIR}/src" "${STEAMWORKS_SDK_DIR}/public" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(opus_loopback PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS XLS_OPUS=1)
    target_link_libraries(opus_loopback PRIVATE opus ole32 avrt shlwapi comctl32)
    set_target_properties(opus_loopback PROPERTIES CXX_STANDARD 17 RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests/$<0:>")
endif()

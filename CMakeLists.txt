cmake_minimum_required(VERSION 3.22)
# Must come BEFORE project(), or CMake ignores them: universal (Apple Silicon + Intel), macOS 11+
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
project(DEADAIR VERSION 2.6.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Same JUCE version as DREAD (keep every Castle Danger plugin on one version).
# To build against a local JUCE checkout instead: -DFETCHCONTENT_SOURCE_DIR_JUCE=/path/to/JUCE
if(JUCE_LOCAL_DIR)
    add_subdirectory(${JUCE_LOCAL_DIR} JUCE)
else()
    include(FetchContent)
    FetchContent_Declare(JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG 8.0.15
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(JUCE)
endif()

# ARA (Dead Air on the clip itself): pass -DDEADAIR_ARA_SDK=/path/to/ARA_SDK (releases/2.3.0).
# Without it Dead Air builds as a plain plugin (on the track only).
set(DEADAIR_ARA_SDK "" CACHE PATH "ARA SDK location (empty = no ARA)")
set(DEADAIR_ARA_ARGS "")
if(DEADAIR_ARA_SDK)
    juce_set_ara_sdk_path("${DEADAIR_ARA_SDK}")
    set(DEADAIR_ARA_ARGS IS_ARA_EFFECT TRUE)
    message(STATUS "Dead Air: ARA on (${DEADAIR_ARA_SDK})")
endif()

juce_add_plugin(DeadAir
    ${DEADAIR_ARA_ARGS}
    COMPANY_NAME "Castle Danger"
    PRODUCT_NAME "Dead Air"
    BUNDLE_ID com.castledanger.deadair
    PLUGIN_MANUFACTURER_CODE Cdgr
    PLUGIN_CODE Dair
    FORMATS VST3 AU
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    COPY_PLUGIN_AFTER_BUILD FALSE
    VST3_CATEGORIES Fx Restoration Dynamics
    AU_MAIN_TYPE kAudioUnitType_Effect)

target_sources(DeadAir PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp)

target_compile_definitions(DeadAir PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_DISPLAY_SPLASH_SCREEN=0)

target_link_libraries(DeadAir
    PRIVATE
        juce::juce_audio_utils
        juce::juce_audio_formats
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

# Offline DSP test (no JUCE): synthetic guitar + amp noise -> before/after/removed WAVs + measurements
add_executable(deadair_render test/render_test.cpp)
target_include_directories(deadair_render PRIVATE Source)

# Headless GUI snapshot + state checks (CI renders the editor to gui.png for review)
juce_add_console_app(DeadAirSnapshot PRODUCT_NAME "DeadAirSnapshot")
target_sources(DeadAirSnapshot PRIVATE test/snapshot.cpp Source/PluginProcessor.cpp Source/PluginEditor.cpp)
target_compile_definitions(DeadAirSnapshot PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_ALSA=0 JUCE_JACK=0
    "JucePlugin_VersionString=\"${PROJECT_VERSION}\"")
target_link_libraries(DeadAirSnapshot PRIVATE juce::juce_audio_utils juce::juce_dsp PUBLIC juce::juce_recommended_config_flags)

# A tiny ARA host that applies the built Dead Air to an in-memory guitar take and checks the gate (ARA builds only)
if(DEADAIR_ARA_SDK)
    juce_add_console_app(DeadAirARAHost PRODUCT_NAME "DeadAirARAHost")
    target_sources(DeadAirARAHost PRIVATE test/ara_host.cpp)
    target_compile_definitions(DeadAirARAHost PRIVATE
        JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_ARA=1 JUCE_MODAL_LOOPS_PERMITTED=1)
    target_link_libraries(DeadAirARAHost PRIVATE juce::juce_audio_processors juce::juce_audio_formats juce_ara_sdk
        PUBLIC juce::juce_recommended_config_flags)
endif()

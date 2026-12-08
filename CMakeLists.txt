cmake_minimum_required(VERSION 3.22)
# Static MSVC runtime: the VST3 then loads on a Windows machine without the Visual C++ redistributable installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(SkellSpacer VERSION 1.2.0 LANGUAGES C CXX)
include(FetchContent)
if(DEFINED JUCE_PATH AND EXISTS "${JUCE_PATH}/CMakeLists.txt")
  add_subdirectory("${JUCE_PATH}" JUCE)
else()
  FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.12 GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(JUCE)
endif()

# Isolate the higher ISA in a separate translation unit. Generic hosts and
# unsupported CPUs never execute AVX2 code; the engine selects it in prepare().
option(SKELL_ENABLE_AVX2_BANK "Enable runtime-dispatched AVX2 analysis on x86-64" ON)
option(SKELL_ENABLE_BANK_TESTS "Build same-compiler scalar/AVX2 engine parity test" OFF)
if(SKELL_ENABLE_AVX2_BANK AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64)$"
   AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT CMAKE_GENERATOR_PLATFORM MATCHES "[Aa][Rr][Mm]"
   AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
  add_library(SkellSpacerAnalysisAVX2 OBJECT Source/AnalysisBankAVX2.cpp)
  target_compile_features(SkellSpacerAnalysisAVX2 PRIVATE cxx_std_17)
  target_compile_definitions(SkellSpacerAnalysisAVX2 PRIVATE SKELL_WITH_AVX2_BANK=1)
  set_target_properties(SkellSpacerAnalysisAVX2 PROPERTIES POSITION_INDEPENDENT_CODE ON INTERPROCEDURAL_OPTIMIZATION OFF)
  if(MSVC)
    target_compile_options(SkellSpacerAnalysisAVX2 PRIVATE /arch:AVX2 /fp:strict /GL-)
  else()
    target_compile_options(SkellSpacerAnalysisAVX2 PRIVATE -mavx2 -ffp-contract=off -fno-lto)
  endif()
endif()
function(skell_attach_analysis_bank target)
  if(TARGET SkellSpacerAnalysisAVX2)
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:SkellSpacerAnalysisAVX2>)
    target_compile_definitions(${target} PRIVATE SKELL_WITH_AVX2_BANK=1)
  endif()
endfunction()
if(SKELL_ENABLE_BANK_TESTS)
  add_executable(SkellSpacerBankParity tests/avx2_bank_parity.cpp)
  target_include_directories(SkellSpacerBankParity PRIVATE Source)
  target_compile_features(SkellSpacerBankParity PRIVATE cxx_std_17)
  if(MSVC)
    target_compile_options(SkellSpacerBankParity PRIVATE /fp:strict)
  else()
    target_compile_options(SkellSpacerBankParity PRIVATE -ffp-contract=off)
  endif()
  skell_attach_analysis_bank(SkellSpacerBankParity)
endif()

juce_add_plugin(SkellSpacer
  COMPANY_NAME "Skell Audio"
  BUNDLE_ID "audio.skell.spacer"
  PLUGIN_MANUFACTURER_CODE SkAu
  PLUGIN_CODE Sk02
  FORMATS VST3
  VST3_CATEGORIES Fx
  PRODUCT_NAME "Skell Spacer"
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  IS_MIDI_EFFECT FALSE
  COPY_PLUGIN_AFTER_BUILD FALSE)
juce_generate_juce_header(SkellSpacer)
skell_attach_analysis_bank(SkellSpacer)
target_sources(SkellSpacer PRIVATE Source/PluginProcessor.cpp Source/PluginProcessor.h Source/PluginEditor.cpp Source/PluginEditor.h Source/SpacerDSP.h Source/ZeroLatencyEngine.h Source/SkellTheme.h)
target_compile_features(SkellSpacer PRIVATE cxx_std_17)
target_compile_definitions(SkellSpacer PUBLIC JUCE_VST3_CAN_REPLACE_VST2=0)
target_compile_definitions(SkellSpacer PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(SkellSpacer PRIVATE juce::juce_audio_utils juce::juce_audio_processors juce::juce_gui_extra)

# Optional, real JUCE editor audit. Excluded from normal production VST3 builds.
option(SKELL_ENABLE_EDITOR_AUDIT "Build real JUCE editor screenshot/control audit" OFF)
if(SKELL_ENABLE_EDITOR_AUDIT)
  juce_add_console_app(SkellSpacerUIAudit PRODUCT_NAME "SkellSpacerUIAudit")
  juce_generate_juce_header(SkellSpacerUIAudit)
  skell_attach_analysis_bank(SkellSpacerUIAudit)
  target_sources(SkellSpacerUIAudit PRIVATE
    tests/ui_render.cpp
    Source/PluginProcessor.cpp Source/PluginEditor.cpp
    Source/PluginProcessor.h Source/PluginEditor.h
    Source/SpacerDSP.h Source/ZeroLatencyEngine.h Source/SkellTheme.h)
  target_include_directories(SkellSpacerUIAudit PRIVATE Source)
  target_compile_features(SkellSpacerUIAudit PRIVATE cxx_std_17)
  target_compile_definitions(SkellSpacerUIAudit PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
    JucePlugin_VersionString=\"${PROJECT_VERSION}\")
  target_link_libraries(SkellSpacerUIAudit PRIVATE
    juce::juce_audio_utils juce::juce_audio_processors juce::juce_gui_extra)

  juce_add_console_app(SkellSpacerUIStress PRODUCT_NAME "SkellSpacerUIStress")
  juce_generate_juce_header(SkellSpacerUIStress)
  skell_attach_analysis_bank(SkellSpacerUIStress)
  target_sources(SkellSpacerUIStress PRIVATE
    tests/stress_ui.cpp Source/PluginProcessor.cpp Source/PluginEditor.cpp
    Source/PluginProcessor.h Source/PluginEditor.h
    Source/SpacerDSP.h Source/ZeroLatencyEngine.h Source/SkellTheme.h)
  target_include_directories(SkellSpacerUIStress PRIVATE Source)
  target_compile_features(SkellSpacerUIStress PRIVATE cxx_std_17)
  target_compile_definitions(SkellSpacerUIStress PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
    JucePlugin_VersionString=\"${PROJECT_VERSION}\")
  target_link_libraries(SkellSpacerUIStress PRIVATE
    juce::juce_audio_utils juce::juce_audio_processors juce::juce_gui_extra)
endif()

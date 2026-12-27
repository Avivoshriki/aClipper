cmake_minimum_required(VERSION 3.22)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
project(aClipper VERSION 0.1.0)
set(CMAKE_CXX_STANDARD 17)

include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

if(APPLE)
  set(FORMATS AU VST3)
  set(COPY TRUE)
else()
  set(FORMATS VST3)
  set(COPY FALSE)
endif()

juce_add_plugin(aClipper
  PRODUCT_NAME "aClipper"
  COMPANY_NAME "aPlugins"
  BUNDLE_ID com.aplugins.aclipper
  PLUGIN_MANUFACTURER_CODE Aplg
  PLUGIN_CODE Aclp
  FORMATS ${FORMATS}
  AU_MAIN_TYPE kAudioUnitType_Effect
  VST3_CATEGORIES Fx Distortion
  COPY_PLUGIN_AFTER_BUILD ${COPY})

target_sources(aClipper PRIVATE Source/Plugin.cpp)
target_compile_definitions(aClipper PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(aClipper PRIVATE juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

cmake_minimum_required(VERSION 3.22)
project(PhonePlay VERSION 3.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include(FetchContent)

# Reuse the JUCE source the other plugin builds already fetched, so
# this project does not re-download JUCE. Falls back to a fresh fetch.
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../simple-lowpass/build/_deps/juce-src/CMakeLists.txt)
    set(FETCHCONTENT_SOURCE_DIR_JUCE ${CMAKE_CURRENT_SOURCE_DIR}/../simple-lowpass/build/_deps/juce-src)
endif()

FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.4
    GIT_SHALLOW ON)
FetchContent_MakeAvailable(JUCE)

# Shine 3.1.1 (fixed-point MP3 encoder, LGPL — see shine/COPYING),
# vendored so the plugin build needs no extra download or tool.
set(SHINE_SOURCES
    shine/bitstream.c
    shine/huffman.c
    shine/l3bitstream.c
    shine/l3loop.c
    shine/l3mdct.c
    shine/l3subband.c
    shine/layer3.c
    shine/reservoir.c
    shine/tables.c)

# Third-party C code: keep the compiler quiet about it.
set_source_files_properties(${SHINE_SOURCES} PROPERTIES COMPILE_OPTIONS "$<$<C_COMPILER_ID:MSVC>:/W0>$<$<NOT:$<C_COMPILER_ID:MSVC>>:-w>")

juce_add_plugin(PhonePlay
    COMPANY_NAME "j5002"
    PLUGIN_MANUFACTURER_CODE j500
    PLUGIN_CODE PhPl
    FORMATS VST3
    PRODUCT_NAME "PhonePlay v3"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE)

target_sources(PhonePlay PRIVATE PhonePlay.cpp qrcodegen.cpp ${SHINE_SOURCES})

target_compile_definitions(PhonePlay PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0)

target_link_libraries(PhonePlay
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

if (WIN32)
    target_link_libraries(PhonePlay PRIVATE ws2_32)
endif()

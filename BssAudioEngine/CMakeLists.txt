cmake_minimum_required(VERSION 3.22)
project(BssAudioEngine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# --- Bundled Xiph RNNoise 0.2 (BSD-3-Clause) with Native AVX2 + FMA + SSE4.1 RTCD ---
add_library(bss_rnnoise STATIC
    third_party/rnnoise/src/denoise.c
    third_party/rnnoise/src/rnn.c
    third_party/rnnoise/src/pitch.c
    third_party/rnnoise/src/kiss_fft.c
    third_party/rnnoise/src/celt_lpc.c
    third_party/rnnoise/src/nnet.c
    third_party/rnnoise/src/nnet_default.c
    third_party/rnnoise/src/parse_lpcnet_weights.c
    third_party/rnnoise/src/rnnoise_data.c
    third_party/rnnoise/src/rnnoise_tables.c
    third_party/rnnoise/src/x86/x86_dnn_map.c
    third_party/rnnoise/src/x86/x86cpu.c
    third_party/rnnoise/src/x86/nnet_sse4_1.c
    third_party/rnnoise/src/x86/nnet_avx2.c
)
target_include_directories(bss_rnnoise
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rnnoise/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rnnoise/src
)
target_compile_definitions(bss_rnnoise PRIVATE
    RNN_ENABLE_X86_RTCD
    __SSE2__
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(bss_rnnoise PRIVATE /O2 /Oi /Ot /GL /fp:fast /W0 /MP)
    set_source_files_properties(third_party/rnnoise/src/x86/nnet_avx2.c PROPERTIES
        COMPILE_OPTIONS "/arch:AVX2;/D__FMA__;/D__SSE4_1__;/D__SSE_4_1__"
    )
    set_source_files_properties(third_party/rnnoise/src/x86/nnet_sse4_1.c PROPERTIES
        COMPILE_OPTIONS "/D__SSE4_1__;/D__SSE_4_1__"
    )
endif()

add_library(BssAudioEngine SHARED
    src/engine_api.cpp
    src/audio_engine.cpp
    src/wasapi_capture.cpp
    src/wasapi_render.cpp
    src/session_router.cpp
    src/usb_mic_server.cpp
    src/dsp_chain.cpp
    src/neural_denoiser.cpp
    src/soundboard.cpp
    src/vst3_host.cpp
    src/resampler.cpp
)

target_include_directories(BssAudioEngine
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(BssAudioEngine PRIVATE
    BSS_ENGINE_EXPORTS
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(BssAudioEngine PRIVATE
        /O2
        /Oi
        /Ot
        /GL
        /arch:AVX2
        /fp:fast
        /W3
        /EHsc
        /MP
    )
    target_link_options(BssAudioEngine PRIVATE /LTCG /OPT:REF /OPT:ICF)
endif()

target_link_libraries(BssAudioEngine PRIVATE
    bss_rnnoise
    ole32
    oleaut32
    avrt
    mmdevapi
    ksuser
    mfplat
    mfreadwrite
    mfuuid
    propsys
    winmm
    runtimeobject
    psapi
    user32
    gdi32
    shell32
    ws2_32
)

# Standalone C++ verification test executable
add_executable(BssEngineTests
    tests/engine_tests.cpp
    src/dsp_chain.cpp
    src/neural_denoiser.cpp
    src/resampler.cpp
    src/vst3_host.cpp
)
target_include_directories(BssEngineTests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(BssEngineTests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(BssEngineTests PRIVATE /O2 /GL /arch:AVX2 /fp:fast /W3 /EHsc)
    target_link_options(BssEngineTests PRIVATE /LTCG /OPT:REF /OPT:ICF)
endif()
target_link_libraries(BssEngineTests PRIVATE bss_rnnoise ole32 user32 gdi32 shell32)

# Standalone deterministic performance benchmark suite
add_executable(BssBenchmarks
    tests/bench_engine.cpp
    src/dsp_chain.cpp
    src/neural_denoiser.cpp
    src/resampler.cpp
)
target_include_directories(BssBenchmarks PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(BssBenchmarks PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(BssBenchmarks PRIVATE /O2 /Oi /Ot /GL /arch:AVX2 /fp:fast /W3 /EHsc)
    target_link_options(BssBenchmarks PRIVATE /LTCG /OPT:REF /OPT:ICF)
endif()
target_link_libraries(BssBenchmarks PRIVATE bss_rnnoise psapi ole32 user32 gdi32 shell32)

# Standalone out-of-process crash-isolated VST3 scanner (Wave Link 3.1 resilience)
add_executable(BssVstScanner
    src/vst3_scanner_main.cpp
    src/vst3_host.cpp
)
target_include_directories(BssVstScanner PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(BssVstScanner PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(BssVstScanner PRIVATE /O2 /W3 /EHsc)
endif()
target_link_libraries(BssVstScanner PRIVATE ole32 user32 gdi32 shell32)

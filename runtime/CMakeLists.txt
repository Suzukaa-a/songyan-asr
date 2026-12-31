cmake_minimum_required(VERSION 3.22)
project(songyan_asr_runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SONGYAN_ENABLE_AVX2 "Enable x86_64 AVX2/FMA SIMD kernels" ON)
option(SONGYAN_ASR_BUILD_TESTS "Build runtime unit tests" ON)

find_package(Threads REQUIRED)

# Speech recognition runtime (AED + streaming recording + voice activity gate).
add_library(songyan_speech_objects OBJECT
  src/sylm_engine.cc
  src/mobile_aed.cc
  src/mobile_audio.cc
  src/mobile_dictation.cc
  src/mobile_transcription.cc
)
target_compile_definitions(songyan_speech_objects PRIVATE SONGYAN_QUANT_KERNELS_ONLY)
target_include_directories(songyan_speech_objects PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(songyan_speech_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(songyan_speech STATIC $<TARGET_OBJECTS:songyan_speech_objects>)
add_library(songyan_speech_shared SHARED $<TARGET_OBJECTS:songyan_speech_objects>)
set_target_properties(songyan_speech_shared PROPERTIES OUTPUT_NAME "songyan_speech")

foreach(target songyan_speech songyan_speech_shared)
  target_include_directories(${target} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(${target} PUBLIC Threads::Threads)
endforeach()

if(MSVC)
  target_compile_options(songyan_speech_objects PRIVATE /O2 /W4)
  if(SONGYAN_ENABLE_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    target_compile_options(songyan_speech_objects PRIVATE /arch:AVX2)
  endif()
else()
  target_compile_options(songyan_speech_objects PRIVATE -O3 -fvisibility=hidden -Wall -Wextra)
  if(SONGYAN_ENABLE_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(songyan_speech_objects PRIVATE -mavx2 -mfma)
  endif()
endif()

# Post-processing / punctuation editor runtime (.sypost).
add_library(songyan_asr STATIC src/syasr_engine.cc src/syasr_corrector.cc)
target_include_directories(songyan_asr PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(songyan_asr PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(songyan_asr PRIVATE /O2 /W4)
else()
  target_compile_options(songyan_asr PRIVATE -O3 -Wall -Wextra -Werror -fvisibility=hidden)
endif()

if(SONGYAN_ASR_BUILD_TESTS)
  enable_testing()
  add_executable(test_syasr_runtime tests/test_runtime.cc)
  target_link_libraries(test_syasr_runtime PRIVATE songyan_asr)
  add_test(NAME syasr_runtime_smoke COMMAND test_syasr_runtime)

  add_executable(test_mel_extractor tests/test_mel_extractor.cc)
  target_link_libraries(test_mel_extractor PRIVATE Threads::Threads)
  if(MSVC)
    target_compile_options(test_mel_extractor PRIVATE /O2 /W4)
  else()
    target_compile_options(test_mel_extractor PRIVATE -O3 -Wall -Wextra -Werror)
  endif()
  add_test(NAME syasr_mel_extractor COMMAND test_mel_extractor)

  add_executable(syasr_bench tests/bench_wav.cc)
  target_link_libraries(syasr_bench PRIVATE songyan_asr)
endif()

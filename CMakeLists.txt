cmake_minimum_required(VERSION 3.25)
project(FmvstPiano VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Aggressive SIMD: AVX2 + FMA3 on x86_64. Falls back cleanly via Simd.h.
if(MSVC)
  set(FMVST_SIMD_FLAGS /arch:AVX2 /fp:fast)
else()
  set(FMVST_SIMD_FLAGS -mavx2 -mfma -O3 -ffast-math -fno-math-errno)
endif()


find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
set(FMVST_GENERATED_DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-data")
file(MAKE_DIRECTORY "${FMVST_GENERATED_DATA_DIR}")
set(FMVST_META_PIANO_HEADER "${FMVST_GENERATED_DATA_DIR}/MetaPianoData.h")
if(NOT EXISTS "${FMVST_META_PIANO_HEADER}")
  execute_process(
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_meta_piano_data.py"
            --download
            --cache "${CMAKE_CURRENT_BINARY_DIR}/downloads/meta-open-sound-meta-piano-wav.zip"
            --output "${FMVST_META_PIANO_HEADER}"
            --report "${FMVST_GENERATED_DATA_DIR}/MetaPianoData.provenance.json"
            --measurements "${FMVST_GENERATED_DATA_DIR}/MetaPianoMeasurements.json"
    RESULT_VARIABLE FMVST_META_PIANO_RESULT
  )
  if(NOT FMVST_META_PIANO_RESULT EQUAL 0)
    message(FATAL_ERROR
      "Failed to generate Meta Piano data. Install Python packages with "
      "'python -m pip install numpy soundfile' and retry configure.")
  endif()
endif()

add_executable(piano_demo demo.cpp)
target_include_directories(piano_demo PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${FMVST_GENERATED_DATA_DIR}"
)

option(FMVST_BUILD_STANDALONE "Build the native Windows standalone piano app" ON)
if(WIN32 AND FMVST_BUILD_STANDALONE)
  add_executable(fmvst_standalone WIN32 standalone/windows_app.cpp)
  target_include_directories(fmvst_standalone PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_features(fmvst_standalone PRIVATE cxx_std_17)
  target_compile_definitions(fmvst_standalone PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
  )
  target_link_libraries(fmvst_standalone PRIVATE winmm comctl32 user32 gdi32 avrt ole32 propsys uuid)
  target_compile_options(fmvst_standalone PRIVATE ${FMVST_SIMD_FLAGS})
  if(MSVC)
    set_property(TARGET fmvst_standalone PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
  endif()
endif()

target_compile_options(piano_demo PRIVATE ${FMVST_SIMD_FLAGS})

option(FMVST_BUILD_VST3 "Build the Windows VST 3 instrument" ${WIN32})
if(FMVST_BUILD_VST3)
  if(NOT WIN32)
    message(FATAL_ERROR "FMVST_BUILD_VST3 is supported on Windows only.")
  endif()

  include(FetchContent)
  set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
  set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
  set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
  set(SMTG_CREATE_MODULE_INFO OFF CACHE BOOL "" FORCE)

  FetchContent_Declare(vst3sdk
    GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
    GIT_TAG 3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96
    GIT_SUBMODULES base cmake pluginterfaces public.sdk
    GIT_SUBMODULES_RECURSE TRUE
    GIT_PROGRESS TRUE
  )
  FetchContent_MakeAvailable(vst3sdk)

  smtg_add_vst3plugin(op1_piano
    PACKAGE_NAME "Fmvst Piano"
    SOURCES_LIST
      "${vst3sdk_SOURCE_DIR}/public.sdk/source/vst/vstsinglecomponenteffect.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/vst3/op1_piano.cpp"
  )
  target_include_directories(op1_piano PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_features(op1_piano PRIVATE cxx_std_17)
  target_compile_definitions(op1_piano PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(op1_piano PRIVATE sdk)
  target_compile_options(op1_piano PRIVATE ${FMVST_SIMD_FLAGS})
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(piano_engine_tests tests/engine_smoke.cpp)
  target_include_directories(piano_engine_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_options(piano_engine_tests PRIVATE ${FMVST_SIMD_FLAGS})
  add_test(NAME piano_engine_smoke COMMAND piano_engine_tests)
endif()

cmake_minimum_required(VERSION 3.25)
project(FmvstPiano VERSION 1.0.0 LANGUAGES C CXX)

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
option(FMVST_ENABLE_FXSOUND_DSP "Integrate the FxSound DfxDsp engine in the standalone output stage" ON)
if(WIN32 AND FMVST_BUILD_STANDALONE)
  if(FMVST_ENABLE_FXSOUND_DSP)
    include(FetchContent)
    # Pin the upstream source so builds are reproducible and auditable.
    FetchContent_Declare(fxsound_upstream
      GIT_REPOSITORY https://github.com/fxsound2/fxsound-app.git
      GIT_TAG 7d854a228120aaa425f40215816bd79309d27cf9
      GIT_SHALLOW FALSE
      GIT_SUBMODULES ""
    )
    FetchContent_GetProperties(fxsound_upstream)
    if(NOT fxsound_upstream_POPULATED)
      FetchContent_Populate(fxsound_upstream)
    endif()

    # Reuse the exact DSP translation-unit list maintained by FxSound's
    # DfxDsp Visual Studio project; the virtual audio driver and JUCE GUI
    # are deliberately not built or required by Fmvst Piano.
    set(_fxsound_project "${fxsound_upstream_SOURCE_DIR}/dsp/DfxDsp.vcxproj")
    if(NOT EXISTS "${_fxsound_project}")
      message(FATAL_ERROR "Pinned FxSound checkout is missing dsp/DfxDsp.vcxproj")
    endif()
    file(READ "${_fxsound_project}" _fxsound_vcxproj)
    string(REGEX MATCHALL "<ClCompile Include=\"[^\"]+\"" _fxsound_source_entries "${_fxsound_vcxproj}")
    set(FXSOUND_DSP_SOURCES)
    foreach(_fxsound_entry IN LISTS _fxsound_source_entries)
      string(REGEX REPLACE "^<ClCompile Include=\"([^\"]+)\"$" "\\1" _fxsound_relative "${_fxsound_entry}")
      string(REPLACE "\\" "/" _fxsound_relative "${_fxsound_relative}")
      set(_fxsound_source "${fxsound_upstream_SOURCE_DIR}/dsp/${_fxsound_relative}")
      if(NOT EXISTS "${_fxsound_source}")
        message(FATAL_ERROR "FxSound DSP source listed in DfxDsp.vcxproj is missing: ${_fxsound_relative}")
      endif()
      list(APPEND FXSOUND_DSP_SOURCES "${_fxsound_source}")
    endforeach()
    if(NOT FXSOUND_DSP_SOURCES)
      message(FATAL_ERROR "Could not read the FxSound DfxDsp source list")
    endif()

    # FxSound's DfxDsp static library imports common registry, string,
    # file and numeric helpers from its separate audiopassthru static project.
    # Build that source project as a library, but do not instantiate its audio
    # routing classes or use its virtual-device pass-through path.
    set(_fxsound_audio_project "${fxsound_upstream_SOURCE_DIR}/audiopassthru/audiopassthru.vcxproj")
    if(NOT EXISTS "${_fxsound_audio_project}")
      message(FATAL_ERROR "Pinned FxSound checkout is missing audiopassthru/audiopassthru.vcxproj")
    endif()
    file(READ "${_fxsound_audio_project}" _fxsound_audio_vcxproj)
    string(REGEX MATCHALL "<ClCompile Include=\\"[^\\"]+\\"" _fxsound_audio_entries "${_fxsound_audio_vcxproj}")
    set(FXSOUND_AUDIOPASSTHRU_SOURCES)
    foreach(_fxsound_audio_entry IN LISTS _fxsound_audio_entries)
      string(REGEX REPLACE "^<ClCompile Include=\\"([^\\"]+)\\"$" "\\1" _fxsound_audio_relative "${_fxsound_audio_entry}")
      string(REPLACE "\\" "/" _fxsound_audio_relative "${_fxsound_audio_relative}")
      set(_fxsound_audio_source "${fxsound_upstream_SOURCE_DIR}/audiopassthru/${_fxsound_audio_relative}")
      if(NOT EXISTS "${_fxsound_audio_source}")
        message(FATAL_ERROR "FxSound audiopassthru source listed in its project is missing: ${_fxsound_audio_relative}")
      endif()
      list(APPEND FXSOUND_AUDIOPASSTHRU_SOURCES "${_fxsound_audio_source}")
    endforeach()
    if(NOT FXSOUND_AUDIOPASSTHRU_SOURCES)
      message(FATAL_ERROR "Could not read the FxSound audiopassthru source list")
    endif()

    add_library(fxsound_audiopassthru STATIC ${FXSOUND_AUDIOPASSTHRU_SOURCES})
    target_include_directories(fxsound_audiopassthru PRIVATE
      "${fxsound_upstream_SOURCE_DIR}/audiopassthru/include"
      "${fxsound_upstream_SOURCE_DIR}/dsp/include"
    )
    target_compile_definitions(fxsound_audiopassthru PRIVATE
      _LIB NDEBUG UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    )
    target_compile_options(fxsound_audiopassthru PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/W0>
    )
    target_link_libraries(fxsound_audiopassthru PUBLIC
      winmm ole32 advapi32 uuid shlwapi
    )
    set_target_properties(fxsound_audiopassthru PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )

    add_library(fxsound_dsp STATIC ${FXSOUND_DSP_SOURCES})
    target_link_libraries(fxsound_dsp PUBLIC fxsound_audiopassthru)
    target_include_directories(fxsound_dsp PRIVATE
      "${fxsound_upstream_SOURCE_DIR}/dsp"
      "${fxsound_upstream_SOURCE_DIR}/dsp/include"
      "${fxsound_upstream_SOURCE_DIR}/dsp/ptutil/include"
      "${fxsound_upstream_SOURCE_DIR}/audiopassthru/include"
    )
    target_compile_definitions(fxsound_dsp PRIVATE
      PT_NON_MFC DSPSOFT_TARGET PT_DSP_BUILD=PT_DSP_DFX _LIB
      UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    )
    target_compile_options(fxsound_dsp PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/W0>
      $<$<C_COMPILER_ID:MSVC>:/W0>
    )
    target_link_libraries(fxsound_dsp PUBLIC winmm ole32 advapi32 uuid)
    set_target_properties(fxsound_dsp PROPERTIES
      C_STANDARD 11
      C_STANDARD_REQUIRED ON
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
  endif()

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
  if(FMVST_ENABLE_FXSOUND_DSP)
    target_include_directories(fmvst_standalone PRIVATE "${fxsound_upstream_SOURCE_DIR}/dsp/include")
    target_link_libraries(fmvst_standalone PRIVATE fxsound_dsp)
    target_compile_definitions(fmvst_standalone PRIVATE FMVST_HAS_FXSOUND_DSP=1)
  else()
    target_compile_definitions(fmvst_standalone PRIVATE FMVST_HAS_FXSOUND_DSP=0)
  endif()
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

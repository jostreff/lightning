include_guard(GLOBAL)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/LightningAiMode.cmake")

option(LIGHTNING_ENABLE_LOCAL_AI
    "Build the experimental local AI runtime protocol and job manager" ON)

if(NOT LIGHTNING_ENABLE_LOCAL_AI)
    return()
endif()

include(GNUInstallDirs)

add_library(lightning-ai-runtime-sdk STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiTypes.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiTypes.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiLog.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/AiFrame.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/AiFrame.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/RuntimeMain.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/RuntimeMain.cpp"
)
target_include_directories(lightning-ai-runtime-sdk
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lightning-ai-runtime-sdk PUBLIC Qt6::Core)
set_target_properties(lightning-ai-runtime-sdk PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

# Every runtime is a separate executable so an engine crash or hang cannot
# take the GUI down. Output sits beside the app in uninstalled builds.
function(lightning_add_ai_runtime)
    cmake_parse_arguments(AI "" "NAME" "SOURCES;LIBS" ${ARGN})
    if(NOT AI_NAME)
        message(FATAL_ERROR "lightning_add_ai_runtime requires NAME <engine>")
    endif()

    set(_target "lightning-ai-${AI_NAME}")
    add_executable(${_target} ${AI_SOURCES})
    target_include_directories(${_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(${_target} PRIVATE lightning-ai-runtime-sdk ${AI_LIBS})

    set(_output_dir "${CMAKE_BINARY_DIR}/ai-runtimes")
    set_target_properties(${_target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_output_dir}")
    foreach(_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_config}" _config_upper)
        set_target_properties(${_target} PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${_config_upper}" "${_output_dir}")
    endforeach()

    if(APPLE)
        install(TARGETS ${_target} RUNTIME DESTINATION "Contents/MacOS")
    elseif(WIN32)
        install(TARGETS ${_target} RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    else()
        install(TARGETS ${_target}
            RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/lightning")
    endif()
endfunction()

set(LIGHTNING_AI_LLAMA "AUTO" CACHE STRING
    "Build the llama.cpp summarization runtime (AUTO, ON, OFF)")
set_property(CACHE LIGHTNING_AI_LLAMA PROPERTY STRINGS AUTO ON OFF)
lightning_ai_normalise_mode(LIGHTNING_AI_LLAMA)

if(NOT LIGHTNING_AI_LLAMA STREQUAL "OFF")
    if(NOT PkgConfig_FOUND)
        find_package(PkgConfig QUIET)
    endif()
    if(PkgConfig_FOUND)
        pkg_check_modules(LIGHTNING_LLAMA QUIET IMPORTED_TARGET llama)
    endif()
    if(NOT LIGHTNING_LLAMA_FOUND)
        find_package(llama CONFIG QUIET)
    endif()

    if(LIGHTNING_LLAMA_FOUND)
        set(_lightning_llama_libs PkgConfig::LIGHTNING_LLAMA)
    elseif(TARGET llama)
        set(_lightning_llama_libs llama)
    else()
        unset(_lightning_llama_libs)
    endif()

    if(_lightning_llama_libs)
        lightning_add_ai_runtime(NAME llama
            SOURCES
                src/ai/runtimes/llama/main.cpp
                src/ai/runtimes/llama/LlamaBackend.cpp
                src/ai/runtimes/llama/LlamaDriver.cpp
                src/ai/runtimes/llama/LlamaPure.cpp
            LIBS ${_lightning_llama_libs})
        # DT_RPATH outranks LD_LIBRARY_PATH so a second ggml cannot be loaded.
        if(UNIX AND NOT APPLE AND LIGHTNING_LLAMA_LIBRARY_DIRS)
            string(JOIN ":" _lightning_llama_rpath
                ${LIGHTNING_LLAMA_LIBRARY_DIRS})
            target_link_options(lightning-ai-llama PRIVATE
                "-Wl,--disable-new-dtags"
                "-Wl,-rpath,${_lightning_llama_rpath}")
        endif()
    elseif(LIGHTNING_AI_LLAMA STREQUAL "ON")
        message(FATAL_ERROR "LIGHTNING_AI_LLAMA=ON but llama.cpp was not found")
    else()
        message(STATUS "llama.cpp not found — lightning-ai-llama is not built")
    endif()
endif()

set(LIGHTNING_AI_WHISPER AUTO CACHE STRING
    "Build the whisper.cpp transcription runtime (AUTO, ON, OFF)")
set_property(CACHE LIGHTNING_AI_WHISPER PROPERTY STRINGS AUTO ON OFF)
lightning_ai_normalise_mode(LIGHTNING_AI_WHISPER)
set(_lightning_whisper_version "1.9.2")
if(NOT LIGHTNING_AI_WHISPER STREQUAL "OFF")
    set(_whisper_lib "")
    set(_whisper_reason
        "whisper.cpp ${_lightning_whisper_version} was not found")
    find_package(whisper CONFIG QUIET)
    set(_whisper_cmake_target "")
    if(TARGET whisper)
        set(_whisper_cmake_target whisper)
    elseif(TARGET whisper::whisper)
        set(_whisper_cmake_target whisper::whisper)
    endif()
    if(_whisper_cmake_target)
        if("${whisper_VERSION}" STREQUAL "${_lightning_whisper_version}")
            set(_whisper_lib ${_whisper_cmake_target})
            set(_whisper_reason "")
        elseif("${whisper_VERSION}" STREQUAL "")
            set(_whisper_reason
                "whisper.cpp was found via CMake but its version could not be confirmed")
        else()
            set(_whisper_reason
                "whisper.cpp ${whisper_VERSION} was found; ${_lightning_whisper_version} is required")
        endif()
    endif()
    if(NOT _whisper_lib AND PkgConfig_FOUND)
        pkg_check_modules(WHISPER QUIET IMPORTED_TARGET whisper)
        if(TARGET PkgConfig::WHISPER)
            if("${WHISPER_VERSION}" STREQUAL "${_lightning_whisper_version}")
                set(_whisper_lib PkgConfig::WHISPER)
                set(_whisper_reason "")
            elseif(NOT "${WHISPER_VERSION}" STREQUAL "")
                set(_whisper_reason
                    "whisper.cpp ${WHISPER_VERSION} was found; ${_lightning_whisper_version} is required")
            endif()
        endif()
    endif()

    if(_whisper_lib)
        lightning_add_ai_runtime(NAME whisper
            SOURCES
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/main.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/WhisperBackend.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/WhisperCppEngine.cpp"
            LIBS ${_whisper_lib})
        message(STATUS
            "whisper.cpp ${_lightning_whisper_version} interface found — building lightning-ai-whisper")
    elseif(LIGHTNING_AI_WHISPER STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_WHISPER=ON but the whisper.cpp ${_lightning_whisper_version} interface cannot be built: ${_whisper_reason}")
    else()
        message(STATUS
            "whisper.cpp ${_lightning_whisper_version} unavailable (${_whisper_reason}) — lightning-ai-whisper skipped")
    endif()
endif()

if(BUILD_TESTING)
    add_executable(lightning-ai-mock
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/mock/main.cpp")
    target_include_directories(lightning-ai-mock PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(lightning-ai-mock PRIVATE lightning-ai-runtime-sdk)
    set(_mock_output_dir "${CMAKE_BINARY_DIR}/ai-runtimes")
    set_target_properties(lightning-ai-mock PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_mock_output_dir}")
    foreach(_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_config}" _config_upper)
        set_target_properties(lightning-ai-mock PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${_config_upper}" "${_mock_output_dir}")
    endforeach()
endif()

# Bergamot is only available from the pinned Linux x86_64 prefix. AUTO builds
# the translation runtime when the prefix is present; ON makes its absence a
# configuration error.
set(LIGHTNING_AI_BERGAMOT "AUTO" CACHE STRING
    "Build the Bergamot translation runtime: AUTO, ON or OFF")
set_property(CACHE LIGHTNING_AI_BERGAMOT PROPERTY STRINGS AUTO ON OFF)
lightning_ai_normalise_mode(LIGHTNING_AI_BERGAMOT)
set(_lightning_ai_bergamot_mode "${LIGHTNING_AI_BERGAMOT}")
set(LIGHTNING_AI_BERGAMOT_AVAILABLE OFF)

if(NOT _lightning_ai_bergamot_mode STREQUAL "OFF"
        AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(_lightning_ai_bergamot_mode STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_BERGAMOT=ON requires a Linux x86_64 target")
    endif()
    message(STATUS "Bergamot supports Linux x86_64 only; the runtime is not built")
elseif(NOT _lightning_ai_bergamot_mode STREQUAL "OFF"
        AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    if(_lightning_ai_bergamot_mode STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_BERGAMOT=ON requires a Linux x86_64 target")
    endif()
    message(STATUS "Bergamot supports Linux x86_64 only; the runtime is not built")
elseif(NOT _lightning_ai_bergamot_mode STREQUAL "OFF")
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    if(NOT Bergamot_ROOT AND DEFINED ENV{LIGHTNING_BERGAMOT_PREFIX})
        set(Bergamot_ROOT "$ENV{LIGHTNING_BERGAMOT_PREFIX}")
    endif()
    find_package(Bergamot MODULE QUIET)

    if(Bergamot_FOUND)
        set(LIGHTNING_AI_BERGAMOT_AVAILABLE ON)
        lightning_add_ai_runtime(NAME bergamot
            SOURCES
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/bergamot/main.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/bergamot/BergamotEngine.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/bergamot/BergamotBackend.cpp"
            LIBS Bergamot::bergamot)
        # FindBergamot exposes the archive and headers only; Marian's public
        # headers depend on the definitions its own build used.
        target_compile_definitions(lightning-ai-bergamot PRIVATE
            USE_INTGEMM=1
            COMPILE_CPU=1
            BLAS_FOUND=1
            USE_SENTENCEPIECE)
    elseif(_lightning_ai_bergamot_mode STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_BERGAMOT=ON but the Bergamot prefix was not found")
    else()
        message(STATUS "Bergamot not found; building without the translation runtime")
    endif()
endif()

set(LIGHTNING_AI_TESSERACT "AUTO" CACHE STRING
    "Build the Tesseract OCR runtime: AUTO (when found), ON (required) or OFF")
set_property(CACHE LIGHTNING_AI_TESSERACT PROPERTY STRINGS AUTO ON OFF)
lightning_ai_normalise_mode(LIGHTNING_AI_TESSERACT)
set(_lightning_ai_tesseract_mode "${LIGHTNING_AI_TESSERACT}")

if(NOT _lightning_ai_tesseract_mode STREQUAL "OFF")
    if(NOT PkgConfig_FOUND)
        find_package(PkgConfig QUIET)
    endif()
    if(PkgConfig_FOUND)
        pkg_check_modules(TESSERACT QUIET IMPORTED_TARGET tesseract lept)
    endif()
    if(TESSERACT_FOUND)
        add_library(lightning-ai-tesseract-backend STATIC
            "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/tesseract/TesseractBackend.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/tesseract/TesseractBackend.cpp")
        target_include_directories(lightning-ai-tesseract-backend
            PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(lightning-ai-tesseract-backend
            PUBLIC lightning-ai-runtime-sdk PkgConfig::TESSERACT)
        set_target_properties(lightning-ai-tesseract-backend PROPERTIES
            POSITION_INDEPENDENT_CODE ON)
        lightning_add_ai_runtime(NAME tesseract
            SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/tesseract/main.cpp"
            LIBS lightning-ai-tesseract-backend)
        set(LIGHTNING_AI_TESSERACT_BUILT ON CACHE INTERNAL "")
        message(STATUS "Tesseract ${TESSERACT_VERSION} found - building lightning-ai-tesseract")
    elseif(_lightning_ai_tesseract_mode STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_TESSERACT=ON but pkg-config tesseract/lept was not found")
    else()
        message(STATUS "Tesseract not found - lightning-ai-tesseract is not built")
    endif()
endif()

if(DEFINED AI_MODE_CHILD)
    include("${SOURCE_DIR}/cmake/LightningAiMode.cmake")
    set(${AI_MODE_OPTION} "${AI_MODE_INPUT}")
    lightning_ai_normalise_mode(${AI_MODE_OPTION})
    message(STATUS "MODE=${${AI_MODE_OPTION}}")
    return()
endif()

if(NOT DEFINED SOURCE_DIR OR NOT EXISTS "${SOURCE_DIR}/cmake/LightningAiMode.cmake")
    message(FATAL_ERROR "cmake/LightningAiMode.cmake not found under SOURCE_DIR")
endif()

function(_run_mode_child _option _input)
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${SOURCE_DIR}"
            "-DAI_MODE_CHILD=ON"
            "-DAI_MODE_OPTION=${_option}"
            "-DAI_MODE_INPUT=${_input}"
            -P "${SOURCE_DIR}/tests/AiTriStateModeTest.cmake"
        RESULT_VARIABLE _result
        OUTPUT_VARIABLE _output
        ERROR_VARIABLE _error)
    set(_AI_MODE_RESULT "${_result}" PARENT_SCOPE)
    set(_AI_MODE_OUTPUT "${_output}${_error}" PARENT_SCOPE)
endfunction()

function(_check_mode _option _input _expected)
    _run_mode_child("${_option}" "${_input}")
    if(NOT _AI_MODE_RESULT EQUAL 0)
        message(FATAL_ERROR
            "${_option}='${_input}' failed to normalise:\n${_AI_MODE_OUTPUT}")
    endif()
    string(FIND "${_AI_MODE_OUTPUT}" "MODE=${_expected}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR
            "${_option}='${_input}' normalised to the wrong mode, expected MODE=${_expected}:\n${_AI_MODE_OUTPUT}")
    endif()
endfunction()

function(_check_mode_fatal _option _input)
    _run_mode_child("${_option}" "${_input}")
    if(_AI_MODE_RESULT EQUAL 0)
        message(FATAL_ERROR
            "${_option}='${_input}' was accepted instead of being rejected:\n${_AI_MODE_OUTPUT}")
    endif()
    string(FIND "${_AI_MODE_OUTPUT}" "must be AUTO, ON or OFF" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR
            "${_option}='${_input}' failed without naming the allowed modes:\n${_AI_MODE_OUTPUT}")
    endif()
endfunction()

foreach(_pair IN ITEMS
        "TRUE=ON" "YES=ON" "Y=ON" "1=ON" "ON=ON" "on=ON" "true=ON"
        "FALSE=OFF" "NO=OFF" "N=OFF" "0=OFF" "OFF=OFF" "off=OFF" "false=OFF"
        "AUTO=AUTO" "auto=AUTO")
    string(FIND "${_pair}" "=" _eq)
    string(SUBSTRING "${_pair}" 0 ${_eq} _input)
    math(EXPR _rest "${_eq} + 1")
    string(SUBSTRING "${_pair}" ${_rest} -1 _expected)
    _check_mode(LIGHTNING_AI_BERGAMOT "${_input}" "${_expected}")
endforeach()

foreach(_option IN ITEMS
        LIGHTNING_AI_WHISPER LIGHTNING_AI_TESSERACT LIGHTNING_AI_LLAMA)
    _check_mode(${_option} "TRUE" "ON")
    _check_mode(${_option} "FALSE" "OFF")
    _check_mode(${_option} "off" "OFF")
endforeach()

_check_mode_fatal(LIGHTNING_AI_BERGAMOT "maybe")
_check_mode_fatal(LIGHTNING_AI_TESSERACT "sometimes")

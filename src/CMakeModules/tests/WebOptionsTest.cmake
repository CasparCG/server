cmake_minimum_required(VERSION 3.16)

if (WEB_OPTIONS_TEST_CHILD)
    include("${WEB_OPTIONS_MODULE}")

    foreach (option IN ITEMS WEB HTML)
        if (NOT "${ENABLE_${option}}" STREQUAL "${EXPECTED_${option}}")
            message(FATAL_ERROR
                "${CASE_NAME}: expected ENABLE_${option}=${EXPECTED_${option}}, "
                "got ${ENABLE_${option}}")
        endif ()
    endforeach ()
    return()
endif ()

function(check_web_options case_name expected_web expected_html)
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            ${ARGN}
            "-DWEB_OPTIONS_TEST_CHILD=ON"
            "-DWEB_OPTIONS_MODULE=${WEB_OPTIONS_MODULE}"
            "-DCASE_NAME=${case_name}"
            "-DEXPECTED_WEB=${expected_web}"
            "-DEXPECTED_HTML=${expected_html}"
            -P "${CMAKE_CURRENT_LIST_FILE}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error)

    if (NOT result EQUAL 0)
        message(FATAL_ERROR
            "Build option case '${case_name}' failed.\n${output}${error}")
    endif ()
endfunction()

check_web_options(default ON ON)
check_web_options(legacy-html-off OFF OFF -DENABLE_HTML=OFF)
check_web_options(legacy-html-empty "" OFF -DENABLE_HTML=)
check_web_options(web-only ON OFF -DENABLE_WEB=ON -DENABLE_HTML=OFF)
check_web_options(web-disabled OFF OFF -DENABLE_WEB=OFF -DENABLE_HTML=ON)

set(reconfigure_source "${CMAKE_CURRENT_BINARY_DIR}/web-options-reconfigure")
file(MAKE_DIRECTORY "${reconfigure_source}")
file(WRITE "${reconfigure_source}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.16)\nproject(WebOptionReconfigure NONE)\n"
    "include(\"${CMAKE_CURRENT_LIST_FILE}\")\n")

function(check_reconfigure expected_web expected_html)
    execute_process(COMMAND "${CMAKE_COMMAND}"
        -S "${reconfigure_source}" -B "${reconfigure_source}/build"
        "-DWEB_OPTIONS_MODULE=${WEB_OPTIONS_MODULE}" -DWEB_OPTIONS_TEST_CHILD=ON
        "-DEXPECTED_WEB=${expected_web}" "-DEXPECTED_HTML=${expected_html}"
        ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if (NOT result EQUAL 0)
        message(FATAL_ERROR "Reconfiguring web options failed.\n${output}${error}")
    endif ()
endfunction()

check_reconfigure(ON ON -UENABLE_WEB -UENABLE_HTML)
check_reconfigure("" OFF -DENABLE_HTML=)
check_reconfigure(OFF OFF -DENABLE_HTML=OFF)
check_reconfigure(ON ON -DENABLE_HTML=ON)
check_reconfigure(ON ON -DENABLE_WEB=ON)
check_reconfigure(OFF OFF -DENABLE_WEB=OFF)
check_reconfigure(ON ON -DENABLE_WEB=ON)
check_reconfigure(ON OFF -DENABLE_HTML=OFF)
check_reconfigure(OFF OFF -DENABLE_WEB=OFF)
check_reconfigure(ON OFF -DENABLE_WEB=ON)

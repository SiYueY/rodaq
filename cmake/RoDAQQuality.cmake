option(RODAQ_WARNINGS_AS_ERRORS "Treat warnings in RoDAQ targets as errors" OFF)
option(RODAQ_ENABLE_CLANG_TIDY "Run clang-tidy 14 when compiling RoDAQ targets" OFF)
set(RODAQ_SANITIZER "none" CACHE STRING "Instrumentation for RoDAQ targets")
set_property(CACHE RODAQ_SANITIZER PROPERTY STRINGS none address-undefined thread)

if(RODAQ_ENABLE_CLANG_TIDY)
    find_program(RODAQ_CLANG_TIDY NAMES clang-tidy-14 REQUIRED)
    set(tidy_command "${RODAQ_CLANG_TIDY};--config-file=${PROJECT_SOURCE_DIR}/.clang-tidy")
endif()

if(NOT RODAQ_SANITIZER MATCHES "^(none|address-undefined|thread)$")
    message(FATAL_ERROR "Unsupported RODAQ_SANITIZER: ${RODAQ_SANITIZER}")
endif()

# Apply only to targets owned by this repository.
function(rodaq_enable_quality target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(RODAQ_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE -Werror)
    endif()

    if(RODAQ_ENABLE_CLANG_TIDY)
        set_target_properties(${target} PROPERTIES
            C_CLANG_TIDY "${tidy_command}"
            CXX_CLANG_TIDY "${tidy_command}")
    endif()

    if(RODAQ_SANITIZER STREQUAL "none")
        return()
    elseif(RODAQ_SANITIZER STREQUAL "address-undefined")
        set(flag -fsanitize=address,undefined)
        target_compile_options(${target} PRIVATE -fno-sanitize-recover=undefined)
    else()
        set(flag -fsanitize=thread)
    endif()

    target_compile_options(${target} PRIVATE ${flag} -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE ${flag})
endfunction()

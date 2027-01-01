find_package(Threads REQUIRED)

add_executable(rodaq_toolchain_test toolchain_test.cpp c_probe.c)
target_link_libraries(rodaq_toolchain_test PRIVATE Threads::Threads)
rodaq_enable_quality(rodaq_toolchain_test)

# Clang 14's TSan shadow region can collide with randomized Linux mappings.
# Limit the address-layout change to this test process.
if(RODAQ_SANITIZER STREQUAL "thread" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_program(SETARCH_EXECUTABLE NAMES setarch REQUIRED)
    set(test_launcher "${SETARCH_EXECUTABLE}" "${CMAKE_SYSTEM_PROCESSOR}" -R)
endif()

add_test(NAME toolchain.c11_cpp17 COMMAND ${test_launcher} $<TARGET_FILE:rodaq_toolchain_test>)
set_tests_properties(toolchain.c11_cpp17 PROPERTIES TIMEOUT 10)

if(TARGET plugin)
    add_subdirectory(plugin)
endif()

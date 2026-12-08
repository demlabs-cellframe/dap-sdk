project(server_io_test)

# Only compile the scheduler regression that the test runner invokes. The
# legacy network-monitor and traffic fixtures are not part of this test.
add_executable(${PROJECT_NAME} main.c)
target_link_libraries(${PROJECT_NAME} PRIVATE dap_io)

add_test(
    NAME server_io_test
    COMMAND server_io_test
)
set_tests_properties(server_io_test PROPERTIES TIMEOUT 20)

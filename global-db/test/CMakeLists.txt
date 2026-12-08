cmake_minimum_required(VERSION 3.10)

project(global_db_test)

add_executable(${PROJECT_NAME} dap_global_db_test.c)

target_link_libraries(${PROJECT_NAME} dap_core dap_test dap_global_db)
add_test(
		NAME global_db_test
		COMMAND global_db_test
)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/atomic")
add_test(NAME global_db_atomic_group
         COMMAND global_db_test --atomic-only
         WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/atomic")

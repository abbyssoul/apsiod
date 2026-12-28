set(TEST_SOURCE_FILES
        ci/teamcity_messages.cpp
        ci/teamcity_gtest.cpp
        main_gtest.cpp
        test_config.cpp
        test_memoryGuard.cpp
        test_metrics.cpp
        test_signals.cpp
        test_telemetry.cpp
        test_threadPool.cpp
    )

find_package(GTest REQUIRED)

add_executable(test_${PROJECT_NAME} EXCLUDE_FROM_ALL ${TEST_SOURCE_FILES})

target_link_libraries(test_${PROJECT_NAME}
    ${PROJECT_NAME}_core
    GTest::gtest
    )
target_compile_definitions(test_${PROJECT_NAME} PRIVATE
    APSIOD_EXAMPLES="${PROJECT_SOURCE_DIR}/docs/"
    )

add_test(
    NAME test_${PROJECT_NAME}
    COMMAND test_${PROJECT_NAME}
    )

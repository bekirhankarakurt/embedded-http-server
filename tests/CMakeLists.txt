add_executable(ehs_tests
    test_main.cpp
    test_fuzz.cpp
    test_json.cpp
    test_parser.cpp
    test_router.cpp
    test_server.cpp
    test_session.cpp
    test_sse.cpp
    test_static.cpp)
target_link_libraries(ehs_tests PRIVATE ehs ehs_options)
target_include_directories(ehs_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

foreach(suite parser fuzz json router auth static_files session sse server)
    add_test(NAME ${suite} COMMAND ehs_tests ${suite})
    set_tests_properties(${suite} PROPERTIES TIMEOUT 120)
endforeach()

if(EHS_BUILD_EXAMPLES)
    target_sources(ehs_tests PRIVATE test_panel.cpp)
    target_link_libraries(ehs_tests PRIVATE ehs_panel_core)
    add_test(NAME panel COMMAND ehs_tests panel)

    add_test(NAME panel_replay
        COMMAND ehs-panel --replay ${PROJECT_SOURCE_DIR}/examples/device_panel/replay/session.http --no-web)
    set_tests_properties(panel_replay PROPERTIES
        PASS_REGULAR_EXPRESSION "HTTP/1.1 202 Accepted.*\"hostname\":\"replayed-node\".*Connection: close")

    # Health stays public, missing and wrong tokens are refused, a listed token is accepted.
    add_test(NAME panel_token_auth
        COMMAND ehs-panel --replay ${CMAKE_CURRENT_SOURCE_DIR}/data/token_auth.http --no-web
                --token-file ${CMAKE_CURRENT_SOURCE_DIR}/data/tokens.txt)
    set_tests_properties(panel_token_auth PROPERTIES
        PASS_REGULAR_EXPRESSION "^HTTP/1.1 200 OK.*HTTP/1.1 401 Unauthorized.*HTTP/1.1 401 Unauthorized.*invalid_token.*HTTP/1.1 200 OK")
    add_test(NAME panel_token_file_malformed
        COMMAND ehs-panel --replay ${CMAKE_CURRENT_SOURCE_DIR}/data/token_auth.http --no-web
                --token-file ${CMAKE_CURRENT_SOURCE_DIR}/data/tokens_malformed.txt)
    set_tests_properties(panel_token_file_malformed PROPERTIES
        PASS_REGULAR_EXPRESSION "malformed bearer token on line 2"
        FAIL_REGULAR_EXPRESSION "HTTP/1.1")
    add_test(NAME panel_token_file_missing
        COMMAND ehs-panel --replay ${CMAKE_CURRENT_SOURCE_DIR}/data/token_auth.http --no-web
                --token-file ${CMAKE_CURRENT_SOURCE_DIR}/data/no-such-file.txt)
    set_tests_properties(panel_token_file_missing PROPERTIES
        PASS_REGULAR_EXPRESSION "cannot open token file"
        FAIL_REGULAR_EXPRESSION "HTTP/1.1")
    add_test(NAME panel_cli_help COMMAND ehs-panel --help)
    set_tests_properties(panel_cli_help PROPERTIES PASS_REGULAR_EXPRESSION "Usage: ehs-panel")
endif()

add_executable(ehs_fuzz_request fuzz_request.cpp)
target_link_libraries(ehs_fuzz_request PRIVATE ehs ehs_options)
target_link_options(ehs_fuzz_request PRIVATE -fsanitize=fuzzer)

cmake_minimum_required(VERSION 3.31...4.4.2)
project(discusy_tests LANGUAGES C CXX)

include(FetchContent)

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/catch2.git
    GIT_TAG        "${DISCUSY_CATCH2_VERSION}"
    EXCLUDE_FROM_ALL
    SYSTEM
)
FetchContent_MakeAvailable(Catch2)

set(TEST_SOURCES
    unit/test_logging.cpp
    unit/test_rate_limiter.cpp
    unit/test_timers_and_http.cpp
    unit/test_cache.cpp
    unit/test_callbacks.cpp
    unit/test_multipart.cpp
    unit/test_snowflake.cpp
    unit/test_zstd.cpp
    unit/test_component_parsing.cpp
    unit/test_voice_receive.cpp
    unit/test_bot_lifecycle.cpp
)

if(DISCUSY_USE_ETF)
    list(APPEND TEST_SOURCES unit/test_etf.cpp)
endif()

add_executable(discusy_unit_tests ${TEST_SOURCES})

target_link_libraries(discusy_unit_tests PRIVATE
    discusy::discusy
    discusy_exe_options
    Catch2::Catch2WithMain
)

if(DEFINED DISCUSY_SHARED_PCH_TARGET)
    target_precompile_headers(discusy_unit_tests REUSE_FROM ${DISCUSY_SHARED_PCH_TARGET})
endif()

if(WIN32 AND DISCUSY_OPENSSL_DLLS)
    file(COPY ${DISCUSY_OPENSSL_DLLS} DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
    discusy_copy_openssl_dlls(discusy_unit_tests)
endif()

include(Catch)
catch_discover_tests(discusy_unit_tests)

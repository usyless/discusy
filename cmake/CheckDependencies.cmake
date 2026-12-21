# Checks whether the dependency versions pinned in CMakeLists.txt match the
# latest available upstream releases/commits.
#
# Usage:
#   cmake -P cmake/CheckDependencies.cmake
#   cmake -DFAIL_ON_OUTDATED=ON -P cmake/CheckDependencies.cmake

cmake_minimum_required(VERSION 3.31)

find_program(GIT_EXECUTABLE NAMES git REQUIRED)

if(NOT DEFINED CMAKELISTS_PATH)
    get_filename_component(CMAKELISTS_PATH "${CMAKE_CURRENT_LIST_DIR}/../CMakeLists.txt" ABSOLUTE)
endif()

if(NOT EXISTS "${CMAKELISTS_PATH}")
    message(FATAL_ERROR "CMakeLists.txt not found at: ${CMAKELISTS_PATH}")
endif()

file(READ "${CMAKELISTS_PATH}" _cmakelists_content)

set(_outdated_count 0)
set(_error_count 0)
set(_checked_count 0)

function(_pad_right TEXT WIDTH OUT_VAR)
    string(LENGTH "${TEXT}" _len)
    set(_result "${TEXT}")
    while(_len LESS WIDTH)
        string(APPEND _result " ")
        math(EXPR _len "${_len} + 1")
    endwhile()
    set(${OUT_VAR} "${_result}" PARENT_SCOPE)
endfunction()

function(_get_current_version VAR_NAME OUT_VAR)
    if(_cmakelists_content MATCHES "set_tracked_cache_version\\(${VAR_NAME}[ \t\r\n]+\"([^\"]+)\"")
        set(${OUT_VAR} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    else()
        set(${OUT_VAR} "" PARENT_SCOPE)
    endif()
endfunction()

function(_check_git_tag NAME VAR_NAME REPO TAG_REGEX VALUE_MODE)
    _get_current_version("${VAR_NAME}" _current)
    _pad_right("${NAME}" 15 _padded_name)

    if(_current STREQUAL "")
        message(STATUS "[ERROR]    ${_padded_name} Could not find ${VAR_NAME} in CMakeLists.txt")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" ls-remote --tags --refs "${REPO}"
        OUTPUT_VARIABLE _ls_out
        ERROR_VARIABLE _ls_err
        RESULT_VARIABLE _ls_res
    )

    if(NOT _ls_res EQUAL 0)
        string(STRIP "${_ls_err}" _ls_err)
        message(STATUS "[ERROR]    ${_padded_name} git ls-remote failed: ${_ls_err}")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    string(REPLACE "\r\n" "\n" _ls_out "${_ls_out}")
    string(REPLACE "\n" ";" _lines "${_ls_out}")

    set(_best_ver "")
    set(_best_val "")

    foreach(_line IN LISTS _lines)
        if(_line MATCHES "refs/tags/(.+)$")
            set(_tag "${CMAKE_MATCH_1}")
            if(_tag MATCHES "^${TAG_REGEX}$")
                set(_ver "${CMAKE_MATCH_1}")
                if(VALUE_MODE STREQUAL "MATCH")
                    set(_val "${_ver}")
                else()
                    set(_val "${_tag}")
                endif()

                if(_best_ver STREQUAL "" OR _ver VERSION_GREATER _best_ver)
                    set(_best_ver "${_ver}")
                    set(_best_val "${_val}")
                endif()
            endif()
        endif()
    endforeach()

    if(_best_val STREQUAL "")
        message(STATUS "[ERROR]    ${_padded_name} No matching tags found in ${REPO}")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    math(EXPR _cc "${_checked_count} + 1")
    set(_checked_count "${_cc}" PARENT_SCOPE)

    if(_current STREQUAL _best_val)
        message(STATUS "[OK]       ${_padded_name} ${_current}")
    else()
        message(STATUS "[OUTDATED] ${_padded_name} ${_current} -> ${_best_val}  (${VAR_NAME})")
        math(EXPR _oc "${_outdated_count} + 1")
        set(_outdated_count "${_oc}" PARENT_SCOPE)
    endif()
endfunction()

function(_check_git_head NAME VAR_NAME REPO REF)
    _get_current_version("${VAR_NAME}" _current)
    _pad_right("${NAME}" 15 _padded_name)

    if(_current STREQUAL "")
        message(STATUS "[ERROR]    ${_padded_name} Could not find ${VAR_NAME} in CMakeLists.txt")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" ls-remote "${REPO}" "${REF}"
        OUTPUT_VARIABLE _ls_out
        ERROR_VARIABLE _ls_err
        RESULT_VARIABLE _ls_res
    )

    if(NOT _ls_res EQUAL 0)
        string(STRIP "${_ls_err}" _ls_err)
        message(STATUS "[ERROR]    ${_padded_name} git ls-remote failed: ${_ls_err}")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    if(NOT _ls_out MATCHES "^([0-9a-fA-F]+)[ \t]")
        message(STATUS "[ERROR]    ${_padded_name} Could not resolve ${REF} in ${REPO}")
        math(EXPR _ec "${_error_count} + 1")
        set(_error_count "${_ec}" PARENT_SCOPE)
        return()
    endif()

    set(_latest_sha "${CMAKE_MATCH_1}")
    string(SUBSTRING "${_latest_sha}" 0 12 _latest_short)

    math(EXPR _cc "${_checked_count} + 1")
    set(_checked_count "${_cc}" PARENT_SCOPE)

    string(LENGTH "${_current}" _cur_len)
    if(_current MATCHES "^[0-9a-fA-F]+$" AND _cur_len GREATER_EQUAL 7 AND _cur_len LESS_EQUAL 40)
        string(TOLOWER "${_current}" _cur_lower)
        string(TOLOWER "${_latest_sha}" _lat_lower)
        string(FIND "${_lat_lower}" "${_cur_lower}" _sha_pos)
        if(_cur_len GREATER 12)
            string(SUBSTRING "${_current}" 0 12 _cur_short)
        else()
            set(_cur_short "${_current}")
        endif()
        if(_sha_pos EQUAL 0)
            message(STATUS "[OK]       ${_padded_name} ${_cur_short}")
        else()
            message(STATUS "[OUTDATED] ${_padded_name} ${_cur_short} -> ${_latest_sha}  (${VAR_NAME})")
            math(EXPR _oc "${_outdated_count} + 1")
            set(_outdated_count "${_oc}" PARENT_SCOPE)
        endif()
    else()
        message(STATUS "[BRANCH]   ${_padded_name} ${_current} (HEAD is ${_latest_short})")
    endif()
endfunction()

message(STATUS "Checking dependency versions in ${CMAKELISTS_PATH}...")
message(STATUS "")

_check_git_head("usylibpp"      "DISCUSY_USYLIBPP_VERSION"      "https://github.com/usyless/usylibpp.git"  "HEAD")
_check_git_tag ("zstd"          "DISCUSY_ZSTD_VERSION"          "https://github.com/facebook/zstd.git"     "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "MATCH")
_check_git_tag ("Boost"         "DISCUSY_BOOST_VERSION"         "https://github.com/boostorg/boost.git"    "boost-([0-9]+\\.[0-9]+\\.[0-9]+)"     "TAG")
_check_git_tag ("OpenSSL"       "DISCUSY_OPENSSL_VERSION"       "https://github.com/openssl/openssl.git"   "openssl-([0-9]+\\.[0-9]+\\.[0-9]+)"   "MATCH")
_check_git_tag ("libsodium"     "DISCUSY_LIBSODIUM_VERSION"     "https://github.com/jedisct1/libsodium.git" "([0-9]+\\.[0-9]+\\.[0-9]+)-RELEASE"  "TAG")
_check_git_tag ("nlohmann_json" "DISCUSY_NLOHMANN_JSON_VERSION" "https://github.com/nlohmann/json.git"     "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "TAG")
_check_git_head("mlspp"         "DISCUSY_MLSPP_VERSION"         "https://github.com/cisco/mlspp.git"       "HEAD")
_check_git_tag ("libdave"       "DISCUSY_LIBDAVE_VERSION"       "https://github.com/discord/libdave.git"   "v([0-9]+\\.[0-9]+\\.[0-9]+)/cpp"      "TAG")
_check_git_tag ("opus"          "DISCUSY_OPUS_VERSION"          "https://github.com/xiph/opus.git"         "v([0-9]+\\.[0-9]+(\\.[0-9]+)?)"       "TAG")
_check_git_tag ("Catch2"        "DISCUSY_CATCH2_VERSION"        "https://github.com/catchorg/Catch2.git"   "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "TAG")

message(STATUS "")
if(_error_count GREATER 0)
    message(STATUS "Summary: ${_checked_count} checked, ${_outdated_count} outdated, ${_error_count} error(s).")
elseif(_outdated_count GREATER 0)
    message(STATUS "Summary: ${_checked_count} checked, ${_outdated_count} update(s) available.")
else()
    message(STATUS "Summary: All ${_checked_count} dependencies are up to date.")
endif()

if(FAIL_ON_OUTDATED AND (_outdated_count GREATER 0 OR _error_count GREATER 0))
    message(FATAL_ERROR "Dependency check failed (${_outdated_count} outdated, ${_error_count} errors).")
endif()

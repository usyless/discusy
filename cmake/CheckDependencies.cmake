# Checks whether the dependency versions pinned in CMakeLists.txt match the
# latest available upstream releases/commits.
#
# Usage:
#   cmake -P cmake/CheckDependencies.cmake
#   cmake -DFAIL_ON_OUTDATED=ON -P cmake/CheckDependencies.cmake

cmake_minimum_required(VERSION 3.31)

if(NOT DEFINED CMAKELISTS_PATH)
    get_filename_component(CMAKELISTS_PATH "${CMAKE_CURRENT_LIST_DIR}/../CMakeLists.txt" ABSOLUTE)
endif()

# Locate shared DepCheckHelpers.cmake from usylibpp (local checkout, FetchContent
# cache, or downloaded from GitHub as a fallback when run without a build tree).
set(_helpers_path "")
set(_helpers_candidates)
if(DEFINED USYLIBPP_DIR)
    list(APPEND _helpers_candidates "${USYLIBPP_DIR}/cmake/DepCheckHelpers.cmake")
endif()
list(APPEND _helpers_candidates
    "${CMAKE_CURRENT_LIST_DIR}/../build/_deps/usylibpp-src/cmake/DepCheckHelpers.cmake"
    "${CMAKE_CURRENT_LIST_DIR}/../../usylibpp/cmake/DepCheckHelpers.cmake"
)
foreach(_candidate IN LISTS _helpers_candidates)
    if(EXISTS "${_candidate}")
        set(_helpers_path "${_candidate}")
        break()
    endif()
endforeach()

set(_downloaded_helpers "")
if(_helpers_path STREQUAL "")
    set(_usylibpp_ref "main")
    if(EXISTS "${CMAKELISTS_PATH}")
        file(READ "${CMAKELISTS_PATH}" _tmp_cmakelists)
        if(_tmp_cmakelists MATCHES "set_tracked_cache_version\\(DISCUSY_USYLIBPP_VERSION[ \t\r\n]+\"([^\"]+)\"")
            set(_usylibpp_ref "${CMAKE_MATCH_1}")
        endif()
    endif()

    if(DEFINED ENV{TEMP} AND NOT "$ENV{TEMP}" STREQUAL "")
        set(_dl_dir "$ENV{TEMP}")
    elseif(DEFINED ENV{TMP} AND NOT "$ENV{TMP}" STREQUAL "")
        set(_dl_dir "$ENV{TMP}")
    elseif(DEFINED ENV{TMPDIR} AND NOT "$ENV{TMPDIR}" STREQUAL "")
        set(_dl_dir "$ENV{TMPDIR}")
    else()
        set(_dl_dir "/tmp")
    endif()

    set(_downloaded_helpers "${_dl_dir}/discusy_DepCheckHelpers.cmake")
    set(_helpers_url "https://raw.githubusercontent.com/usyless/usylibpp/${_usylibpp_ref}/cmake/DepCheckHelpers.cmake")
    file(DOWNLOAD "${_helpers_url}" "${_downloaded_helpers}" STATUS _dl_status TIMEOUT 30)
    list(GET _dl_status 0 _dl_code)
    list(GET _dl_status 1 _dl_msg)
    if(NOT _dl_code EQUAL 0)
        file(REMOVE "${_downloaded_helpers}")
        message(FATAL_ERROR "Failed to download DepCheckHelpers.cmake from ${_helpers_url} (${_dl_code}): ${_dl_msg}")
    endif()
    set(_helpers_path "${_downloaded_helpers}")
endif()

include("${_helpers_path}")
if(NOT _downloaded_helpers STREQUAL "")
    file(REMOVE "${_downloaded_helpers}")
endif()

depcheck_begin("${CMAKELISTS_PATH}" 15)

depcheck_git_head("usylibpp"      "DISCUSY_USYLIBPP_VERSION"      "https://github.com/usyless/usylibpp.git"  "HEAD")
depcheck_git_tag ("zstd"          "DISCUSY_ZSTD_VERSION"          "https://github.com/facebook/zstd.git"     "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "MATCH")
depcheck_git_tag ("Boost"         "DISCUSY_BOOST_VERSION"         "https://github.com/boostorg/boost.git"    "boost-([0-9]+\\.[0-9]+\\.[0-9]+)"     "TAG")
depcheck_git_tag ("OpenSSL"       "DISCUSY_OPENSSL_VERSION"       "https://github.com/openssl/openssl.git"   "openssl-([0-9]+\\.[0-9]+\\.[0-9]+)"   "MATCH")
depcheck_git_tag ("libsodium"     "DISCUSY_LIBSODIUM_VERSION"     "https://github.com/jedisct1/libsodium.git" "([0-9]+\\.[0-9]+\\.[0-9]+)-RELEASE"  "TAG")
depcheck_git_tag ("nlohmann_json" "DISCUSY_NLOHMANN_JSON_VERSION" "https://github.com/nlohmann/json.git"     "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "TAG")
depcheck_git_head("mlspp"         "DISCUSY_MLSPP_VERSION"         "https://github.com/cisco/mlspp.git"       "HEAD")
depcheck_git_tag ("libdave"       "DISCUSY_LIBDAVE_VERSION"       "https://github.com/discord/libdave.git"   "v([0-9]+\\.[0-9]+\\.[0-9]+)/cpp"      "TAG")
depcheck_git_tag ("opus"          "DISCUSY_OPUS_VERSION"          "https://github.com/xiph/opus.git"         "v([0-9]+\\.[0-9]+(\\.[0-9]+)?)"       "TAG")
depcheck_git_tag ("Catch2"        "DISCUSY_CATCH2_VERSION"        "https://github.com/catchorg/Catch2.git"   "v([0-9]+\\.[0-9]+\\.[0-9]+)"          "TAG")

depcheck_finish()

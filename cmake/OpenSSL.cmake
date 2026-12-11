# Automatic OpenSSL download & build for Windows (MSVC)
# Falls back to bundled 3rdparty/openssl or user-provided OPENSSL_ROOT_DIR.

set(DISCUSY_STRAWBERRY_PERL_URL
    "https://github.com/StrawberryPerl/Perl-Dist-Strawberry/releases/download/SP_54231_64bit/strawberry-perl-5.42.3.1-64bit-portable.zip"
    CACHE STRING "URL for portable Strawberry Perl (Windows OpenSSL build)"
)
set(DISCUSY_NASM_URL
    "https://www.nasm.us/pub/nasm/releasebuilds/3.02/win64/nasm-3.02-win64.zip"
    CACHE STRING "URL for portable NASM (Windows OpenSSL build)"
)

function(_discusy_find_or_download_strawberry_perl OUT_VAR)
    find_program(_perl_exe NAMES perl)
    if(_perl_exe)
        # Verify it is native Windows Perl (MSWin32), not MSYS/Cygwin perl which breaks OpenSSL VC-WIN64A builds
        execute_process(
            COMMAND "${_perl_exe}" -e "print $^O"
            OUTPUT_VARIABLE _perl_os
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(_perl_os STREQUAL "MSWin32")
            set(${OUT_VAR} "${_perl_exe}" PARENT_SCOPE)
            return()
        else()
            message(STATUS "[${PROJECT_NAME}] Found perl at ${_perl_exe} (os=${_perl_os}), but OpenSSL MSVC builds require native MSWin32 Strawberry Perl. Downloading portable Strawberry Perl...")
        endif()
    endif()

    set(_perl_dir "${DISCUSY_DEPS_DIR}/tools/strawberry-perl")
    set(_perl_zip "${DISCUSY_DEPS_DIR}/tools/strawberry-perl-portable.zip")
    set(_perl_portable_exe "${_perl_dir}/perl/bin/perl.exe")

    if(NOT EXISTS "${_perl_portable_exe}")
        file(MAKE_DIRECTORY "${_perl_dir}")
        if(NOT EXISTS "${_perl_zip}")
            message(STATUS "[${PROJECT_NAME}] Downloading portable Strawberry Perl from ${DISCUSY_STRAWBERRY_PERL_URL}...")
            file(DOWNLOAD
                "${DISCUSY_STRAWBERRY_PERL_URL}"
                "${_perl_zip}"
                SHOW_PROGRESS
                STATUS _dl_status
            )
            list(GET _dl_status 0 _dl_code)
            if(NOT _dl_code EQUAL 0)
                list(GET _dl_status 1 _dl_msg)
                file(REMOVE "${_perl_zip}")
                message(FATAL_ERROR "[${PROJECT_NAME}] Failed to download Strawberry Perl: ${_dl_msg}")
            endif()
        endif()

        message(STATUS "[${PROJECT_NAME}] Extracting portable Strawberry Perl to ${_perl_dir}...")
        file(ARCHIVE_EXTRACT
            INPUT "${_perl_zip}"
            DESTINATION "${_perl_dir}"
        )
    endif()

    find_program(_found_perl
        NAMES perl
        PATHS "${_perl_dir}/perl/bin" "${_perl_dir}"
        NO_DEFAULT_PATH
    )
    if(NOT _found_perl)
        message(FATAL_ERROR "[${PROJECT_NAME}] Portable Strawberry Perl extracted to ${_perl_dir}, but perl.exe was not found.")
    endif()

    set(${OUT_VAR} "${_found_perl}" PARENT_SCOPE)
endfunction()

function(_discusy_find_or_download_nasm OUT_VAR)
    find_program(_nasm_exe NAMES nasm)
    if(_nasm_exe)
        set(${OUT_VAR} "${_nasm_exe}" PARENT_SCOPE)
        return()
    endif()

    set(_nasm_dir "${DISCUSY_DEPS_DIR}/tools/nasm")
    set(_nasm_zip "${DISCUSY_DEPS_DIR}/tools/nasm-portable.zip")

    find_program(_existing_nasm
        NAMES nasm
        PATHS "${_nasm_dir}"
        PATH_SUFFIXES "nasm-3.02" "bin"
        NO_DEFAULT_PATH
    )
    if(NOT _existing_nasm)
        file(MAKE_DIRECTORY "${_nasm_dir}")
        if(NOT EXISTS "${_nasm_zip}")
            message(STATUS "[${PROJECT_NAME}] Downloading portable NASM from ${DISCUSY_NASM_URL}...")
            file(DOWNLOAD
                "${DISCUSY_NASM_URL}"
                "${_nasm_zip}"
                SHOW_PROGRESS
                STATUS _dl_status
            )
            list(GET _dl_status 0 _dl_code)
            if(NOT _dl_code EQUAL 0)
                list(GET _dl_status 1 _dl_msg)
                file(REMOVE "${_nasm_zip}")
                message(FATAL_ERROR "[${PROJECT_NAME}] Failed to download NASM: ${_dl_msg}")
            endif()
        endif()

        message(STATUS "[${PROJECT_NAME}] Extracting portable NASM to ${_nasm_dir}...")
        file(ARCHIVE_EXTRACT
            INPUT "${_nasm_zip}"
            DESTINATION "${_nasm_dir}"
        )

        find_program(_existing_nasm
            NAMES nasm
            PATHS "${_nasm_dir}"
            PATH_SUFFIXES "nasm-3.02" "bin"
            NO_DEFAULT_PATH
        )
    endif()

    if(NOT _existing_nasm)
        message(FATAL_ERROR "[${PROJECT_NAME}] Portable NASM extracted to ${_nasm_dir}, but nasm.exe was not found.")
    endif()

    set(${OUT_VAR} "${_existing_nasm}" PARENT_SCOPE)
endfunction()

function(discusy_copy_openssl_dlls TARGET_NAME)
    if(WIN32 AND DISCUSY_OPENSSL_DLLS)
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${DISCUSY_OPENSSL_DLLS}
                "$<TARGET_FILE_DIR:${TARGET_NAME}>"
            COMMENT "[${PROJECT_NAME}] Copying OpenSSL runtime DLLs to ${TARGET_NAME} output dir..."
        )
    endif()
endfunction()

function(_discusy_set_managed_openssl_root ROOT_DIR)
    set(DISCUSY_OPENSSL_MANAGED_ROOT "${ROOT_DIR}" CACHE INTERNAL "Managed OpenSSL root")
    set(OPENSSL_ROOT_DIR "${ROOT_DIR}" CACHE PATH "Root directory of OpenSSL" FORCE)
    # Clear any stale FindOpenSSL cache entries (e.g. from a prior configure against a different OpenSSL root)
    if(DEFINED OPENSSL_INCLUDE_DIR)
        string(FIND "${OPENSSL_INCLUDE_DIR}" "${ROOT_DIR}" _ossl_inc_pos)
        if(NOT _ossl_inc_pos EQUAL 0)
            foreach(_ossl_var IN ITEMS
                OPENSSL_INCLUDE_DIR
                OPENSSL_CRYPTO_LIBRARY
                OPENSSL_SSL_LIBRARY
                LIB_EAY
                LIB_EAY_RELEASE
                LIB_EAY_DEBUG
                SSL_EAY
                SSL_EAY_RELEASE
                SSL_EAY_DEBUG
            )
                unset(${_ossl_var} CACHE)
            endforeach()
        endif()
    endif()
endfunction()

set(_discusy_bundled_openssl_dir "${PROJECT_SOURCE_DIR}/3rdparty/openssl")
set(_discusy_bundled_openssl_version "")
if(EXISTS "${_discusy_bundled_openssl_dir}/include/openssl/opensslv.h")
    file(STRINGS "${_discusy_bundled_openssl_dir}/include/openssl/opensslv.h" _openssl_ver_line
        REGEX "^#[ \t]*define[ \t]+OPENSSL_VERSION_STR[ \t]+\"[^\"]+\""
    )
    if(_openssl_ver_line MATCHES "\"([^\"]+)\"")
        set(_discusy_bundled_openssl_version "${CMAKE_MATCH_1}")
    endif()
endif()

set(_discusy_user_openssl_root FALSE)
if(DEFINED OPENSSL_ROOT_DIR AND NOT OPENSSL_ROOT_DIR STREQUAL "")
    if(NOT DEFINED DISCUSY_OPENSSL_MANAGED_ROOT OR NOT OPENSSL_ROOT_DIR STREQUAL "${DISCUSY_OPENSSL_MANAGED_ROOT}")
        set(_discusy_user_openssl_root TRUE)
    endif()
endif()

if(MSVC AND DISCUSY_BUILD_OPENSSL AND NOT _discusy_user_openssl_root)
    if(NOT _discusy_bundled_openssl_version STREQUAL "" AND DISCUSY_OPENSSL_VERSION STREQUAL "${_discusy_bundled_openssl_version}")
        message(STATUS "[${PROJECT_NAME}] Requested OpenSSL version ${DISCUSY_OPENSSL_VERSION} matches bundled OpenSSL; using ${_discusy_bundled_openssl_dir} instead of rebuilding.")
        _discusy_set_managed_openssl_root("${_discusy_bundled_openssl_dir}")
    else()
        find_program(DISCUSY_NMAKE_EXECUTABLE NAMES nmake)
        if(NOT DISCUSY_NMAKE_EXECUTABLE)
            message(WARNING "[${PROJECT_NAME}] nmake not found on PATH; falling back to bundled 3rdparty/openssl.")
        else()
            message(STATUS "[${PROJECT_NAME}] Using OpenSSL version: ${DISCUSY_OPENSSL_VERSION} (DISCUSY_OPENSSL_VERSION)")

            set(DISCUSY_OPENSSL_NAME "openssl-${DISCUSY_OPENSSL_VERSION}")
            set(DISCUSY_OPENSSL_URL "https://github.com/openssl/openssl/releases/download/${DISCUSY_OPENSSL_NAME}/${DISCUSY_OPENSSL_NAME}.tar.gz")
            set(DISCUSY_OPENSSL_ARCHIVE "${DISCUSY_DEPS_DIR}/openssl/${DISCUSY_OPENSSL_NAME}.tar.gz")
            set(DISCUSY_OPENSSL_SRC_DIR "${DISCUSY_DEPS_DIR}/openssl/${DISCUSY_OPENSSL_NAME}")
            set(DISCUSY_OPENSSL_BUILD_DIR "${DISCUSY_DEPS_DIR}/openssl/${DISCUSY_OPENSSL_NAME}-install")
            set(DISCUSY_OPENSSL_SENTINEL "${DISCUSY_OPENSSL_BUILD_DIR}/openssl_build_complete.marker")

            if(NOT EXISTS "${DISCUSY_OPENSSL_SENTINEL}")
                _discusy_find_or_download_strawberry_perl(DISCUSY_PERL_EXECUTABLE)
                _discusy_find_or_download_nasm(DISCUSY_NASM_EXECUTABLE)

                message(STATUS "[${PROJECT_NAME}] OpenSSL build tools: Perl=${DISCUSY_PERL_EXECUTABLE}, NASM=${DISCUSY_NASM_EXECUTABLE}")

                if(NOT EXISTS "${DISCUSY_OPENSSL_SRC_DIR}/Configure")
                    file(MAKE_DIRECTORY "${DISCUSY_DEPS_DIR}/openssl")
                    if(NOT EXISTS "${DISCUSY_OPENSSL_ARCHIVE}")
                        message(STATUS "[${PROJECT_NAME}] Downloading OpenSSL ${DISCUSY_OPENSSL_VERSION} from ${DISCUSY_OPENSSL_URL}...")
                        file(DOWNLOAD
                            "${DISCUSY_OPENSSL_URL}"
                            "${DISCUSY_OPENSSL_ARCHIVE}"
                            SHOW_PROGRESS
                            STATUS _openssl_dl_status
                        )
                        list(GET _openssl_dl_status 0 _openssl_dl_code)
                        if(NOT _openssl_dl_code EQUAL 0)
                            list(GET _openssl_dl_status 1 _openssl_dl_msg)
                            file(REMOVE "${DISCUSY_OPENSSL_ARCHIVE}")
                            message(FATAL_ERROR "[${PROJECT_NAME}] Failed to download OpenSSL: ${_openssl_dl_msg}")
                        endif()
                    endif()

                    message(STATUS "[${PROJECT_NAME}] Extracting OpenSSL ${DISCUSY_OPENSSL_VERSION}...")
                    file(ARCHIVE_EXTRACT
                        INPUT "${DISCUSY_OPENSSL_ARCHIVE}"
                        DESTINATION "${DISCUSY_DEPS_DIR}/openssl"
                    )
                endif()

                file(MAKE_DIRECTORY "${DISCUSY_OPENSSL_BUILD_DIR}")

                get_filename_component(_perl_bin_dir "${DISCUSY_PERL_EXECUTABLE}" DIRECTORY)
                get_filename_component(_nasm_bin_dir "${DISCUSY_NASM_EXECUTABLE}" DIRECTORY)
                file(TO_NATIVE_PATH "${_perl_bin_dir}" _perl_bin_dir_native)
                file(TO_NATIVE_PATH "${_nasm_bin_dir}" _nasm_bin_dir_native)
                file(TO_NATIVE_PATH "${DISCUSY_OPENSSL_BUILD_DIR}" _openssl_prefix_native)
                file(TO_NATIVE_PATH "${DISCUSY_OPENSSL_BUILD_DIR}/ssl" _openssl_dir_native)

                if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
                    set(_openssl_target "VC-WIN64-ARM")
                else()
                    set(_openssl_target "VC-WIN64A")
                endif()

                set(_saved_path "$ENV{PATH}")
                set(_saved_cl "$ENV{CL}")
                set(ENV{PATH} "${_perl_bin_dir_native};${_nasm_bin_dir_native};${_saved_path}")
                # Enable multi-processor compilation for cl.exe during nmake
                if(DEFINED ENV{CL} AND NOT "$ENV{CL}" STREQUAL "")
                    set(ENV{CL} "$ENV{CL} /MP")
                else()
                    set(ENV{CL} "/MP")
                endif()

                message(STATUS "[${PROJECT_NAME}] Configuring OpenSSL (${_openssl_target})...")
                execute_process(
                    COMMAND "${DISCUSY_PERL_EXECUTABLE}" Configure
                        "${_openssl_target}"
                        enable-static-vcruntime
                        no-comp
                        no-apps
                        no-legacy
                        no-tests
                        no-docs
                        no-makedepend
                        "--prefix=${_openssl_prefix_native}"
                        "--openssldir=${_openssl_dir_native}"
                    WORKING_DIRECTORY "${DISCUSY_OPENSSL_SRC_DIR}"
                    RESULT_VARIABLE _openssl_cfg_res
                )
                if(NOT _openssl_cfg_res EQUAL 0)
                    set(ENV{PATH} "${_saved_path}")
                    set(ENV{CL} "${_saved_cl}")
                    message(FATAL_ERROR "[${PROJECT_NAME}] OpenSSL Configure failed with exit code ${_openssl_cfg_res}")
                endif()

                message(STATUS "[${PROJECT_NAME}] Building OpenSSL (this may take a few minutes on the first build)...")
                execute_process(
                    COMMAND "${DISCUSY_NMAKE_EXECUTABLE}"
                    WORKING_DIRECTORY "${DISCUSY_OPENSSL_SRC_DIR}"
                    RESULT_VARIABLE _openssl_build_res
                )
                if(NOT _openssl_build_res EQUAL 0)
                    set(ENV{PATH} "${_saved_path}")
                    set(ENV{CL} "${_saved_cl}")
                    message(FATAL_ERROR "[${PROJECT_NAME}] OpenSSL nmake build failed with exit code ${_openssl_build_res}")
                endif()

                message(STATUS "[${PROJECT_NAME}] Installing OpenSSL to ${DISCUSY_OPENSSL_BUILD_DIR}...")
                execute_process(
                    COMMAND "${DISCUSY_NMAKE_EXECUTABLE}" install_sw
                    WORKING_DIRECTORY "${DISCUSY_OPENSSL_SRC_DIR}"
                    RESULT_VARIABLE _openssl_install_res
                )

                set(ENV{PATH} "${_saved_path}")
                set(ENV{CL} "${_saved_cl}")

                if(NOT _openssl_install_res EQUAL 0)
                    message(FATAL_ERROR "[${PROJECT_NAME}] OpenSSL nmake install_sw failed with exit code ${_openssl_install_res}")
                endif()

                file(WRITE "${DISCUSY_OPENSSL_SENTINEL}" "${DISCUSY_OPENSSL_VERSION}\n")
            else()
                message(STATUS "[${PROJECT_NAME}] Using cached OpenSSL ${DISCUSY_OPENSSL_VERSION} build from ${DISCUSY_OPENSSL_BUILD_DIR}")
            endif()

            _discusy_set_managed_openssl_root("${DISCUSY_OPENSSL_BUILD_DIR}")
        endif()
    endif()
elseif(NOT MSVC)
    message(STATUS "[${PROJECT_NAME}] Not using MSVC; OpenSSL will be resolved via find_package(OpenSSL).")
endif()

if(WIN32 AND (NOT DEFINED OPENSSL_ROOT_DIR OR OPENSSL_ROOT_DIR STREQUAL ""))
    message(STATUS "[${PROJECT_NAME}] Using bundled OpenSSL from ${_discusy_bundled_openssl_dir}")
    set(OPENSSL_ROOT_DIR "${_discusy_bundled_openssl_dir}")
endif()

find_package(OpenSSL REQUIRED)

target_link_libraries(${LIBRARY_NAME} ${DISCUSY_VISIBILITY}
    OpenSSL::SSL
    OpenSSL::Crypto
)

if(WIN32)
    file(GLOB DISCUSY_OPENSSL_DLLS "${OPENSSL_ROOT_DIR}/bin/*.dll")
    if(DISCUSY_OPENSSL_DLLS)
        file(COPY ${DISCUSY_OPENSSL_DLLS} DESTINATION "${CMAKE_BINARY_DIR}")
    endif()
endif()

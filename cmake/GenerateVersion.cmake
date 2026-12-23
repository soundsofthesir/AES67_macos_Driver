# Writes Version.h with the version from VERSION.txt, the git commit and, for a
# release, its tag.
# Runs on every build, so the commit is current; configure_file leaves the
# file untouched when nothing changed, so nothing recompiles needlessly.
#
# Inputs: SOURCE_DIR, OUTPUT, VERSION, BUILD

set(COMMIT "unknown")
set(RELEASE "")  # ", v0.1.0-alpha.7", or empty if this commit is no release
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${SOURCE_DIR}" OUTPUT_VARIABLE head
        RESULT_VARIABLE result OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(result EQUAL 0)
        set(COMMIT "${head}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=no
            WORKING_DIRECTORY "${SOURCE_DIR}" OUTPUT_VARIABLE changes ERROR_QUIET)
        if(NOT changes STREQUAL "")
            string(APPEND COMMIT "-modified")
        else()
            # Only tags that check-release-tag.sh takes for this version. With
            # two on one commit the match fails, as nothing says which was built.
            execute_process(COMMAND "${GIT_EXECUTABLE}" for-each-ref --points-at HEAD "--format=%(refname:strip=2)"
                    "refs/tags/v${VERSION}" "refs/tags/v${VERSION}-*"
                WORKING_DIRECTORY "${SOURCE_DIR}" OUTPUT_VARIABLE tag
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(tag MATCHES "^v[0-9A-Za-z._+-]+$")
                set(RELEASE ", ${tag}")
            endif()
        endif()
    endif()
endif()

configure_file("${SOURCE_DIR}/Shared/Version.h.in" "${OUTPUT}" @ONLY)

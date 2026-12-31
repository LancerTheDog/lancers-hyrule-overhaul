# Set -DDUSKLIGHT_DIR=<path> to use a local checkout; otherwise it is downloaded.
if (NOT DUSKLIGHT_DIR)
    include(FetchContent)
    FetchContent_Declare(dusklight
            GIT_REPOSITORY https://github.com/TwilitRealm/dusklight.git
            GIT_TAG ${DUSKLIGHT_VERSION}
            GIT_SHALLOW TRUE
            SOURCE_SUBDIR sdk-not-added-here)
    FetchContent_MakeAvailable(dusklight)
    set(DUSKLIGHT_DIR "${dusklight_SOURCE_DIR}")
endif ()

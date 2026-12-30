# The artifact store: dftracer-utils' key-value store, through its C API
# (libdftracer_utils_store). dftracer-utils installs no CMake package for it in
# its wheels, so it is found here, in the Python environment or next to the
# dftracer moirai builds on:
#
#   MOIRAI_DFTRACER_UTILS_PREFIX  an install prefix, or the package directory of
#                                 the dftracer-utils-native wheel, which
#                                 dftracer-utils installs (default: searched)
#
# Without it moirai still builds: artifacts are addressed, not stored.
option(MOIRAI_ARTIFACTS "Store artifacts (needs dftracer-utils)" ON)
set(MOIRAI_DFTRACER_UTILS_PREFIX "" CACHE PATH "dftracer-utils install prefix")

set(_hints ${MOIRAI_DFTRACER_UTILS_PREFIX})
find_package(Python COMPONENTS Interpreter QUIET)
if(Python_EXECUTABLE)
    execute_process(
        COMMAND ${Python_EXECUTABLE} -c
                "import importlib.util as u; s = u.find_spec('dftracer_utils_native'); print(list(s.submodule_search_locations)[0] if s else '')"
        OUTPUT_VARIABLE _native OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_native)
        list(APPEND _hints ${_native})
    endif()
endif()
if(dftracer_DIR)
    get_filename_component(_dft_prefix "${dftracer_DIR}/../../.." ABSOLUTE)
    list(APPEND _hints ${_dft_prefix})
endif()

set(MOIRAI_HAS_ARTIFACT_STORE 0)
if(MOIRAI_ARTIFACTS)
    # A wheel has no symbolic links, so its library has only its full name.
    set(_names dftracer_utils_store)
    foreach(_hint IN LISTS _hints)
        file(GLOB _found ${_hint}/lib/libdftracer_utils_store.so.*
                         ${_hint}/lib64/libdftracer_utils_store.so.*)
        foreach(_f IN LISTS _found)
            get_filename_component(_f ${_f} NAME)
            list(APPEND _names ${_f})
        endforeach()
    endforeach()
    find_library(MOIRAI_ARTIFACT_STORE_LIBRARY NAMES ${_names} NAMES_PER_DIR
                 HINTS ${_hints} PATH_SUFFIXES lib lib64)
    find_path(MOIRAI_ARTIFACT_STORE_INCLUDE_DIR dftracer/utils/store/c_api.h
              HINTS ${_hints} PATH_SUFFIXES include)
    if(MOIRAI_ARTIFACT_STORE_LIBRARY AND MOIRAI_ARTIFACT_STORE_INCLUDE_DIR)
        set(MOIRAI_HAS_ARTIFACT_STORE 1)
        message(STATUS "[moirai] artifact store: ${MOIRAI_ARTIFACT_STORE_LIBRARY}")
    else()
        message(WARNING "[moirai] no dftracer-utils with the key-value store "
                        "(0.1.2 or later): artifacts are addressed, not stored. "
                        "Install it (pip install dftracer-utils) or set "
                        "MOIRAI_DFTRACER_UTILS_PREFIX.")
    endif()
endif()

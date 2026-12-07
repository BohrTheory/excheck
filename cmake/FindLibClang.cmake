# Excheck uses the C API. A libclang development package is sufficient even
# when the LLVM/Clang C++ CMake packages are not installed.
find_program(LibClang_LLVM_CONFIG NAMES llvm-config-19 llvm-config19 llvm-config
    HINTS ${LibClang_ROOT} PATH_SUFFIXES bin)
if(LibClang_LLVM_CONFIG)
    execute_process(COMMAND "${LibClang_LLVM_CONFIG}" --version
        OUTPUT_VARIABLE _libclang_version OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_libclang_version MATCHES "^19\\.")
        execute_process(COMMAND "${LibClang_LLVM_CONFIG}" --includedir
            OUTPUT_VARIABLE _libclang_include OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND "${LibClang_LLVM_CONFIG}" --libdir
            OUTPUT_VARIABLE _libclang_lib OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
endif()

set(_libclang_prefixes ${LibClang_ROOT} /usr/lib/llvm-19 /usr/local/llvm19
    /opt/homebrew/opt/llvm@19 /usr/local/opt/llvm@19)
find_path(LibClang_INCLUDE_DIR NAMES clang-c/Index.h
    HINTS ${_libclang_include} ${_libclang_prefixes} PATH_SUFFIXES include)
find_library(LibClang_LIBRARY NAMES clang-19 clang libclang NAMES_PER_DIR
    HINTS ${_libclang_lib} ${_libclang_prefixes} PATH_SUFFIXES lib lib64)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(LibClang
    REQUIRED_VARS LibClang_INCLUDE_DIR LibClang_LIBRARY
    REASON_FAILURE_MESSAGE "Install the libclang 19 development package (libclang-19-dev on Debian/Ubuntu), set LibClang_ROOT, or supply LibClang_INCLUDE_DIR and LibClang_LIBRARY.")
mark_as_advanced(LibClang_LLVM_CONFIG LibClang_INCLUDE_DIR LibClang_LIBRARY)
if(LibClang_FOUND AND NOT TARGET LibClang::LibClang)
    add_library(LibClang::LibClang UNKNOWN IMPORTED)
    set_target_properties(LibClang::LibClang PROPERTIES
        IMPORTED_LOCATION "${LibClang_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${LibClang_INCLUDE_DIR}")
endif()

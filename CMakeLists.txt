cmake_minimum_required(VERSION 3.21)
project(excheck LANGUAGES CXX)

include(GNUInstallDirs)
option(EXCHECK_BUILD_ANALYZER "Build the analysis library and the excheck executable" ${PROJECT_IS_TOP_LEVEL})

add_library(excheck_contracts INTERFACE)
add_library(excheck::contracts ALIAS excheck_contracts)
set_target_properties(excheck_contracts PROPERTIES EXPORT_NAME contracts)
target_compile_features(excheck_contracts INTERFACE cxx_std_20)
target_include_directories(excheck_contracts INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/excheck_include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")

install(TARGETS excheck_contracts EXPORT excheckTargets)
install(DIRECTORY excheck_include/excheck DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

if(EXCHECK_BUILD_ANALYZER)
    if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build configuration" FORCE)
    endif()
    list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(LibClang REQUIRED)
    find_package(Threads REQUIRED)

    add_library(excheck_analysis STATIC
        src/checker.cpp
        src/types.cpp
        src/frontend.cpp
        src/analysis.cpp
        src/merge.cpp
        src/suppression.cpp)
    add_library(excheck::analysis ALIAS excheck_analysis)
    target_compile_features(excheck_analysis PUBLIC cxx_std_20)
    target_include_directories(excheck_analysis PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(excheck_analysis PUBLIC LibClang::LibClang PRIVATE Threads::Threads)

    add_executable(excheck app/main.cpp)
    add_executable(excheck::excheck ALIAS excheck)
    target_link_libraries(excheck PRIVATE excheck::analysis Threads::Threads)
    set_target_properties(excheck_analysis excheck PROPERTIES CXX_EXTENSIONS OFF)
    set_target_properties(excheck PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
        target_compile_options(excheck_analysis PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_options(excheck PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    install(TARGETS excheck EXPORT excheckTargets RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

# Both exported targets are usable without finding the analyzer's build dependencies.
install(EXPORT excheckTargets NAMESPACE excheck:: FILE excheckConfig.cmake
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/excheck")

if(PROJECT_IS_TOP_LEVEL AND EXCHECK_BUILD_ANALYZER)
    include(CTest)
    if(BUILD_TESTING)
        find_package(GTest QUIET)
        if(GTest_FOUND)
            add_executable(excheck_analysis_tests tests/analysis_test.cpp)
            target_link_libraries(excheck_analysis_tests PRIVATE excheck::analysis GTest::gtest_main)
            set_target_properties(excheck_analysis_tests PROPERTIES CXX_EXTENSIONS OFF)
            include(GoogleTest)
            gtest_discover_tests(excheck_analysis_tests TEST_PREFIX "excheck.analysis." DISCOVERY_MODE PRE_TEST)
        else()
            message(STATUS "GoogleTest was not found. Excheck library tests will be skipped.")
        endif()

        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME excheck.cli COMMAND "${CMAKE_COMMAND}" -E env
                "EXCHECK_BIN=$<TARGET_FILE:excheck>"
                "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test.py")
            add_test(NAME excheck.install COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/install_consumer.py"
                "${CMAKE_COMMAND}" "${CMAKE_BINARY_DIR}" "$<CONFIG>" "${CMAKE_CXX_COMPILER}")
            find_program(EXCHECK_CLANGD NAMES clangd-19 clangd HINTS "${LibClang_ROOT}" PATH_SUFFIXES bin)
            if(EXCHECK_CLANGD)
                add_test(NAME excheck.clangd COMMAND "${CMAKE_COMMAND}" -E env
                    "CLANGD=${EXCHECK_CLANGD}"
                    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/clangd_completion.py")
            endif()
        else()
            message(STATUS "Python 3 was not found. Excheck integration tests will be skipped.")
        endif()
    endif()
endif()

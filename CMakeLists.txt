cmake_minimum_required(VERSION 3.28)

project(GIS-K
    VERSION 0.1.0
    DESCRIPTION "GIS-K — Geographic Information System Kernel"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(GISK_BUILD_TESTS "Build GIS-K unit and integration tests" ON)
option(GISK_BUILD_CLI "Build GIS-K CLI executable" ON)

find_package(GDAL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(SQLite3 REQUIRED)

add_library(gisk_core STATIC
    src/core/catalog.cpp
    src/core/integrity.cpp
    src/core/provenance.cpp
    src/core/spatial_ref.cpp
    src/ops/classify.cpp
    src/ops/features.cpp
    src/ops/inspect.cpp
    src/ops/geometry.cpp
    src/ops/polygonize.cpp
    src/ops/surface.cpp
    src/server/artifact_store.cpp
    src/server/job_manager.cpp
    src/server/preview.cpp
    src/server/http_server.cpp
    src/server/mcp_server.cpp
)

add_library(gisk::core ALIAS gisk_core)

target_include_directories(gisk_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(gisk_core
    PUBLIC
        GDAL::GDAL
        nlohmann_json::nlohmann_json
    PRIVATE
        OpenSSL::Crypto
        SQLite3::SQLite3
)

target_compile_definitions(gisk_core
    PUBLIC
        GISK_VERSION_STRING="${PROJECT_VERSION}"
)

target_compile_options(gisk_core
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
)

if(GISK_BUILD_CLI)
    add_executable(gisk cli/main.cpp)
    target_link_libraries(gisk PRIVATE gisk::core)
    target_compile_options(gisk PRIVATE -Wall -Wextra -Wpedantic)
    install(TARGETS gisk RUNTIME DESTINATION bin)
endif()

install(DIRECTORY include/gisk DESTINATION include)

if(GISK_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(gisk_tests
        tests/test_core.cpp
        tests/test_inspect.cpp
        tests/test_polygonize.cpp
        tests/test_server_and_classify.cpp
    )
    target_link_libraries(gisk_tests
        PRIVATE
            gisk::core
            GTest::gtest_main
    )
    target_compile_options(gisk_tests PRIVATE -Wall -Wextra -Wpedantic)
    gtest_discover_tests(gisk_tests)
endif()

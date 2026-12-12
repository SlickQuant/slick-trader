cmake_minimum_required(VERSION 3.28)

project(SlickTrader 
    VERSION 0.13.0
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Strategy plugins are shared libraries that link slick-trader-core - a static library -
# and the dependencies it brings, slick-orderbook among them. On Linux and macOS a shared
# library can only take in position-independent code, so all of it is built that way.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Sanitizers, for GCC and Clang: "address,undefined" (ASan with UBSan) or "thread" (TSan,
# which cannot be combined with ASan). Applied to every target from here on - fetched
# dependencies included, and the strategy plugins, which share the engine's runtime - and
# in every build type, so a configure never quietly produces a build without them.
set(SLICK_TRADER_SANITIZER "" CACHE STRING "Sanitizers to build with: address,undefined or thread")
if(SLICK_TRADER_SANITIZER)
    if(MSVC)
        message(FATAL_ERROR "SLICK_TRADER_SANITIZER is for GCC and Clang")
    endif()
    message(STATUS "Building with -fsanitize=${SLICK_TRADER_SANITIZER}")
    add_compile_options(-fsanitize=${SLICK_TRADER_SANITIZER} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${SLICK_TRADER_SANITIZER})
endif()

option(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN "Disable C++ module dependency scanning for faster MSVC builds" ON)
option(SLICK_TRADER_FAST_FETCHCONTENT "Avoid FetchContent update checks on every configure" ON)
# Example strategy plugins are for developing against this repo, not for consuming it. Default them
# off when SlickTrader is pulled in as a subproject, so a dependent neither builds them nor pays for
# the dependencies only they need (slick-stacker, declared in strategies/CMakeLists.txt).
option(SLICK_TRADER_BUILD_STRATEGIES "Build the example strategy plugins" ${PROJECT_IS_TOP_LEVEL})
option(SLICK_TRADER_SUPPRESS_VS_REGEN "Disable ZERO_CHECK auto-regeneration for Visual Studio generators" ON)
option(SLICK_TRADER_ENABLE_LUA_STRATEGY "Enable Lua strategy support auto-detection" OFF)
option(SLICK_TRADER_ENABLE_PYTHON_STRATEGY "Build the Python strategy module when Python 3.10+ is found" ON)
option(SLICK_TRADER_BUILD_TESTS "Build the unit/regression tests" ${PROJECT_IS_TOP_LEVEL})
# Disable an in-tree broker to skip building it and looking up or fetching its SDK.
option(SLICK_TRADER_ENABLE_COINBASE "Build the Coinbase broker" ON)
option(SLICK_TRADER_ENABLE_HYPERLIQUID "Build the Hyperliquid broker" ON)

if(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN)
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
endif()

# Windows version definition
if(MSVC)
    add_definitions(-D_WIN32_WINNT=0x0601)

    if(SLICK_TRADER_SUPPRESS_VS_REGEN AND CMAKE_GENERATOR MATCHES "Visual Studio")
        # Avoid expensive CMake re-check on each build invocation.
        set(CMAKE_SUPPRESS_REGENERATION ON)
    endif()
endif()

if (CMAKE_BUILD_TYPE MATCHES Debug)
    add_definitions(-DDEBUG)
endif()

if (CMAKE_BUILD_TYPE MATCHES Release)
    add_definitions(-DNDEBUG)
endif()

include(FetchContent)

if(SLICK_TRADER_FAST_FETCHCONTENT)
    # Keep already-fetched dependency sources but skip remote update checks on each configure.
    set(FETCHCONTENT_UPDATES_DISCONNECTED ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_SLICK-LOGGER ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_SLICK-NET ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_SLICK-ORDERBOOK ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_SLICK-STACKER ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_COINBASE-ADVANCED-CPP ON CACHE BOOL "" FORCE)
    set(FETCHCONTENT_UPDATES_DISCONNECTED_PYBIND11 ON CACHE BOOL "" FORCE)
endif()

set(SLICK_LOGGER_MIN_VERSION 2.4.1)
set(SLICK_ORDERBOOK_MIN_VERSION 1.1.0)
set(SLICK_STACKER_MIN_VERSION 0.3.0)
set(COINBASE_ADVANCED_CPP_MIN_VERSION 2.2.0)
set(HYPERLIQUID_MIN_VERSION 0.5.0)

set(SLICK_LOGGER_ENABLE_SOURCE_LOCATION OFF CACHE BOOL "" FORCE)
find_package(slick-logger ${SLICK_LOGGER_MIN_VERSION} CONFIG QUIET)
if (NOT slick-logger_FOUND)
    message(STATUS "Fetching slick-logger...")
    # Disable examples, tests, and benchmarks for slick_logger
    set(BUILD_SLICK_LOGGER_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_BENCHMARKS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-logger
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-logger.git
        GIT_TAG v${SLICK_LOGGER_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-logger)
else()
    message(STATUS "Found slick-logger ${slick-logger_VERSION}: ${slick-logger_DIR}")
endif()

# Add slick-orderbook dependency
find_package(slick-orderbook ${SLICK_ORDERBOOK_MIN_VERSION} CONFIG QUIET)
if (NOT slick-orderbook_FOUND)
    message(STATUS "Fetching slick-orderbook...")
    set(BUILD_SLICK_ORDERBOOK_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_ORDERBOOK_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_ORDERBOOK_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-orderbook
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-orderbook.git
        GIT_TAG v${SLICK_ORDERBOOK_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-orderbook)
else()
    message(STATUS "Found slick-orderbook ${slick-orderbook_VERSION}: ${slick-orderbook_DIR}")
endif()

# NOTE: slick-stacker is NOT declared here. It is needed only by the order_stacker strategy
# plugin, so it is declared in strategies/CMakeLists.txt and fetched only when
# SLICK_TRADER_BUILD_STRATEGIES is ON.

# Enabled brokers resolve their SDKs (coinbase-advanced-cpp, hyperliquid-cpp)
# and slick-net in their own directories under src/brokers/.

find_package(slick-shm CONFIG QUIET)
if (slick-shm_FOUND)
    message(STATUS "Found slick-shm ${slick-shm_VERSION}: ${slick-shm_DIR}")
endif()

find_package(slick-queue CONFIG QUIET)
if (slick-queue_FOUND)
    message(STATUS "Found slick-queue ${slick-queue_VERSION}: ${slick-queue_DIR}")
endif()

find_package(slick-stream-buffer CONFIG QUIET)
if (slick-stream-buffer_FOUND)
    message(STATUS "Found slick-stream-buffer ${slick-stream-buffer_VERSION}: ${slick-stream-buffer_DIR}")
endif()

find_package(slick-stream-buffer-multiplexer CONFIG QUIET)
if (slick-stream-buffer-multiplexer_FOUND)
    message(STATUS "Found slick-stream-buffer-multiplexer ${slick-stream-buffer-multiplexer_VERSION}: ${slick-stream-buffer-multiplexer_DIR}")
endif()

find_package(slick-dynamic_buffer CONFIG QUIET)
if (slick-dynamic_buffer_FOUND)
    message(STATUS "Found slick-dynamic_buffer ${slick-dynamic_buffer_VERSION}: ${slick-dynamic_buffer_DIR}")
endif()

# Add Alpaca SDK (assuming GitHub repo exists)
# Note: If alpaca SDK is not available via FetchContent, it can be integrated manually
# find_package(alpaca-cpp CONFIG QUIET)
# if (NOT alpaca-cpp_FOUND)
#     message(STATUS "Fetching alpaca-cpp...")
#     FetchContent_Declare(
#         alpaca-cpp
#         GIT_REPOSITORY https://github.com/alpacahq/alpaca-trade-api-cpp.git
#         GIT_TAG master
#     )
#     FetchContent_MakeAvailable(alpaca-cpp)
# endif()

# Required dependencies (prefer vcpkg installation)
find_package(unofficial-uwebsockets CONFIG REQUIRED)
find_package(nlohmann_json REQUIRED)

# Optional Lua support for script-based strategies
if(SLICK_TRADER_ENABLE_LUA_STRATEGY)
    find_package(Lua 5.4 QUIET)
    if(Lua_FOUND)
        message(STATUS "Lua found - enabling Lua strategy support")
        add_definitions(-DSLICK_TRADER_LUA_SUPPORT)
    else()
        message(STATUS "Lua strategy detection enabled, but Lua not found - Lua strategy support disabled")
    endif()
else()
    message(STATUS "Lua strategy detection disabled")
endif()

# Python strategies: slick_trader_python (src/python), the module that embeds the interpreter. The
# engine and core never link Python. A release binary needs the Python minor version it was built with.
set(SLICK_TRADER_PYTHON_AVAILABLE OFF)
if(SLICK_TRADER_ENABLE_PYTHON_STRATEGY)
    find_package(Python 3.10 COMPONENTS Interpreter Development.Embed QUIET)
    if(Python_FOUND)
        find_package(pybind11 3.0 CONFIG QUIET)
        if(NOT pybind11_FOUND)
            message(STATUS "Fetching pybind11...")
            set(PYBIND11_FINDPYTHON ON)
            set(PYBIND11_TEST OFF CACHE BOOL "" FORCE)
            FetchContent_Declare(
                pybind11
                SYSTEM
                GIT_REPOSITORY https://github.com/pybind/pybind11.git
                GIT_TAG v3.0.1
            )
            FetchContent_MakeAvailable(pybind11)
        else()
            message(STATUS "Found pybind11 ${pybind11_VERSION}: ${pybind11_DIR}")
        endif()
        message(STATUS "Python ${Python_VERSION} found - building the Python strategy module")
        set(SLICK_TRADER_PYTHON_AVAILABLE ON)
    else()
        message(STATUS "Python 3.10+ with development files not found - Python strategy support disabled")
    endif()
else()
    message(STATUS "Python strategy support disabled")
endif()

# Dynamic loading support
if(UNIX AND NOT APPLE)
    set(CMAKE_DL_LIBS ${CMAKE_DL_LIBS} dl)
elseif(UNIX AND APPLE)
    # macOS handles dlopen without explicit linking
    set(CMAKE_DL_LIBS "")
endif()

# slick_trader_add_broker() / slick_trader_link_brokers()
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/slick_trader_broker.cmake)

# The control link to slick-sim. 1.4.0 or later, for its caller-driven TCP client.
slick_trader_require_slick_socket(1.4.0)

add_subdirectory(src)
if(SLICK_TRADER_BUILD_STRATEGIES)
    add_subdirectory(strategies)
else()
    message(STATUS "Strategy plugins disabled (SLICK_TRADER_BUILD_STRATEGIES=OFF)")
endif()
add_subdirectory(web)
# add_subdirectory(examples)

# Tests
if(SLICK_TRADER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
else()
    message(STATUS "Tests disabled (SLICK_TRADER_BUILD_TESTS=OFF)")
endif()

# Doxygen API documentation.
#
# Convenience target for local use: `cmake --build build --target docs`.
# CI does not use it: .github/workflows/documentation.yml runs doxygen
# directly so the docs build does not need the vcpkg/FetchContent configure.
# Output lands in doxygen-out/html (see Doxyfile.in).
find_package(Doxygen QUIET)
if(DOXYGEN_FOUND)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/Doxyfile.in
        ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
        @ONLY
    )
    add_custom_target(docs
        COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Generating API documentation with Doxygen (version ${PROJECT_VERSION})"
        VERBATIM
    )
else()
    message(STATUS "Doxygen not found - `docs` target unavailable")
endif()

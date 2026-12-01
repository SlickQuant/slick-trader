# Broker adapters, each built as its own OBJECT library.
#
#   slick_trader_add_broker(coinbase
#       SOURCES coinbase_broker.cpp coinbase_md_connector.cpp ...
#       DEPENDS slick::coinbase-advanced-cpp
#       TESTS   test_coinbase_something.cpp)
#
# DEPENDS is linked PUBLIC, so a broker's SDK reaches whatever links the broker
# (slick-trader and slick-trader-tests) without either naming it. TESTS are
# compiled into slick-trader-tests, so a broker's suite travels with the broker -
# which is what lets an out-of-tree broker (SLICK_TRADER_EXTERNAL_BROKERS) bring
# its tests along. Relative paths resolve against the calling directory.
#
# The target is an OBJECT library on purpose. Each broker registers itself with
# BrokerRegistry from a namespace-scope initialiser (SLICK_TRADER_REGISTER_BROKER)
# that nothing in the core ever names - out of a *static* library the linker drops
# that object as unreferenced, and the broker silently vanishes from the registry.
# Object files are handed to the linker individually, so the initialiser survives.
function(slick_trader_add_broker name)
    cmake_parse_arguments(STB "" "" "SOURCES;DEPENDS;TESTS" ${ARGN})
    set(target slick_trader_broker_${name})

    add_library(${target} OBJECT ${STB_SOURCES})
    target_link_libraries(${target} PUBLIC slick-trader-core ${STB_DEPENDS})

    if(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN)
        set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    endif()
    if(MSVC)
        # Synchronize PDB writes to avoid locking errors on parallel builds.
        target_compile_options(${target} PRIVATE /FS)
    endif()

    # Lets a consumer - chiefly the test binary - check for a broker only when it
    # is actually built.
    string(TOUPPER ${name} name_uc)
    target_compile_definitions(${target} INTERFACE SLICK_TRADER_HAS_${name_uc}=1)

    set_property(GLOBAL APPEND PROPERTY SLICK_TRADER_ENABLED_BROKERS ${name})

    foreach(test_source IN LISTS STB_TESTS)
        cmake_path(ABSOLUTE_PATH test_source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        set_property(GLOBAL APPEND PROPERTY SLICK_TRADER_BROKER_TESTS "${test_source}")
    endforeach()
endfunction()

# Brokers using slick-net call this to route its logs through the engine's logger.
# Find slick-net if the broker's SDK has not already provided it. With no caller,
# the build has no slick-net dependency.
macro(slick_trader_use_slick_net)
    get_property(_slick_trader_uses_slick_net GLOBAL PROPERTY SLICK_TRADER_USES_SLICK_NET)
    if(NOT _slick_trader_uses_slick_net)
        if(NOT TARGET slick::net)
            find_package(slick-net CONFIG REQUIRED GLOBAL)
            message(STATUS "Found slick-net ${slick-net_VERSION}: ${slick-net_DIR}")
        endif()
        # Link here so CMake can resolve SDK targets scoped to this broker's directory.
        target_link_libraries(slick-trader-core PRIVATE slick::net)
        set_property(GLOBAL PROPERTY SLICK_TRADER_USES_SLICK_NET ON)
    endif()
endmacro()

# Links every broker into `target`. One function for the executable and the test
# binary, so the two cannot end up with different broker sets.
function(slick_trader_link_brokers target)
    get_property(brokers GLOBAL PROPERTY SLICK_TRADER_ENABLED_BROKERS)
    foreach(broker IN LISTS brokers)
        target_link_libraries(${target} PRIVATE slick_trader_broker_${broker})
    endforeach()
endfunction()

# Finds a broker's codec library: an installed package first, then a source tree next to
# the broker's own (overridable through the cache variable DIR_VAR), then its repository.
# Brokers kept out of tree share their wire layouts with a simulator this way.
#
#   slick_trader_find_codec(cme-cpp TARGET cme-cpp::cme-cpp VERSION 0.1
#       DIR_VAR SLICK_TRADER_CME_CPP_DIR GIT_REPOSITORY git@github.com:SlickQuant/cme-cpp.git)
function(slick_trader_find_codec package)
    cmake_parse_arguments(SFC "" "TARGET;VERSION;DIR_VAR;GIT_REPOSITORY;GIT_TAG" "" ${ARGN})
    if(TARGET ${SFC_TARGET})
        return()
    endif()
    find_package(${package} ${SFC_VERSION} CONFIG QUIET GLOBAL)
    if(TARGET ${SFC_TARGET})
        message(STATUS "${package} ${${package}_VERSION}: ${${package}_DIR}")
        return()
    endif()
    set(${SFC_DIR_VAR} "${CMAKE_CURRENT_SOURCE_DIR}/../${package}" CACHE PATH
        "${package} source tree, used when no installed ${package} package is found")
    if(EXISTS "${${SFC_DIR_VAR}}/CMakeLists.txt")
        set(dir "${${SFC_DIR_VAR}}")
        add_subdirectory("${dir}" "${CMAKE_BINARY_DIR}/${package}")
    else()
        if(NOT SFC_GIT_TAG)
            set(SFC_GIT_TAG main)
        endif()
        message(STATUS "${package}: fetching ${SFC_GIT_REPOSITORY} (${SFC_GIT_TAG})")
        include(FetchContent)
        FetchContent_Declare(${package} GIT_REPOSITORY ${SFC_GIT_REPOSITORY} GIT_TAG ${SFC_GIT_TAG})
        FetchContent_MakeAvailable(${package})
        FetchContent_GetProperties(${package} SOURCE_DIR dir)
    endif()
    if(NOT TARGET ${SFC_TARGET})
        message(FATAL_ERROR "${package} provides no ${SFC_TARGET}")
    endif()
    slick_trader_subproject_version(version "${dir}")
    message(STATUS "${package}${version}: source tree ${dir}")
endfunction()

# Sets `out` to " <version>" from the project() that the already added `dir` declares,
# or to "" when it declares none: it then inherits its parent's, which says nothing about it.
function(slick_trader_subproject_version out dir)
    get_directory_property(name DIRECTORY "${dir}" DEFINITION PROJECT_NAME)
    get_directory_property(version DIRECTORY "${dir}" DEFINITION PROJECT_VERSION)
    if(name STREQUAL PROJECT_NAME OR NOT version)
        set(${out} "" PARENT_SCOPE)
    else()
        set(${out} " ${version}" PARENT_SCOPE)
    endif()
endfunction()

# slick-socket at `min_version` or later, for its caller-driven ("polled") sockets: an
# installed package first, then a source tree next to the caller's
# (SLICK_TRADER_SLICK_SOCKET_DIR), then its repository. The engine asks first, so a broker
# that needs a later one than it took is refused. GLOBAL: a broker's object library
# is linked from slick-trader's src/ and tests/ directories, which must see the target too.
function(slick_trader_require_slick_socket min_version)
    if(TARGET slick::socket)
        get_property(version GLOBAL PROPERTY SLICK_TRADER_SLICK_SOCKET_VERSION)
        if(version AND version VERSION_LESS min_version)
            message(FATAL_ERROR "slick-socket ${version} is in use, and ${CMAKE_CURRENT_SOURCE_DIR} needs "
                "${min_version} or later")
        endif()
        return()
    endif()
    find_package(slick-socket ${min_version} CONFIG QUIET GLOBAL)
    if(TARGET slick::socket)
        set_property(GLOBAL PROPERTY SLICK_TRADER_SLICK_SOCKET_VERSION "${slick-socket_VERSION}")
        message(STATUS "slick-socket ${slick-socket_VERSION}: ${slick-socket_DIR}")
        return()
    endif()
    set(SLICK_TRADER_SLICK_SOCKET_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../slick-socket" CACHE PATH
        "slick-socket source tree, used when no installed slick-socket ${min_version} or later is found")
    set(dir "${SLICK_TRADER_SLICK_SOCKET_DIR}")
    if(NOT EXISTS "${dir}/include/slick/socket/polled_tcp_client.h")
        include(FetchContent)
        set(SLICK_TRADER_SLICK_SOCKET_GIT_REPOSITORY "https://github.com/SlickQuant/slick-socket.git" CACHE STRING
            "slick-socket repository, used when neither a package nor a source tree is found")
        # Fetched only: SOURCE_SUBDIR names nothing, so it is not added here but below.
        FetchContent_Declare(slick_socket_source
            GIT_REPOSITORY ${SLICK_TRADER_SLICK_SOCKET_GIT_REPOSITORY}
            GIT_TAG v${min_version}
            SOURCE_SUBDIR not-a-directory
        )
        FetchContent_MakeAvailable(slick_socket_source)
        set(dir "${slick_socket_source_SOURCE_DIR}")
    endif()
    message(STATUS "slick-socket: source tree ${dir}")
    if(WIN32 AND NOT TARGET wepoll::wepoll)
        # Left to itself slick-socket finds wepoll as an imported target of its own
        # directory. Found here first and made global, it is one slick-trader's src/ and
        # tests/ can link too.
        include("${dir}/cmake/FindWepoll.cmake")
        if(TARGET wepoll::wepoll)
            set_target_properties(wepoll::wepoll PROPERTIES IMPORTED_GLOBAL TRUE)
        endif()
    endif()
    set(BUILD_SLICK_SOCKET_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_SOCKET_TESTING OFF CACHE BOOL "" FORCE)
    add_subdirectory("${dir}" "${CMAKE_BINARY_DIR}/slick-socket")
    slick_trader_subproject_version(version "${dir}")
    string(STRIP "${version}" version)
    set_property(GLOBAL PROPERTY SLICK_TRADER_SLICK_SOCKET_VERSION "${version}")
endfunction()

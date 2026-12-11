# SlickTrader - Tests
#
# Regression coverage for two bugs that only reproduce across a module boundary:
#   - a strategy plugin reading its own BrokerStatusRegistry instead of the host's
#   - a strategy adopting another strategy's orders off the shared event dispatch

find_package(GTest CONFIG REQUIRED)

# Built exactly like a real strategy plugin (SHARED, statically linked against
# slick-trader-core) so it reproduces the private-singleton problem under test.
# stale_plugin is one built before plugins named their API version.
foreach(plugin probe_plugin stale_plugin)
    add_library(${plugin} SHARED ${plugin}.cpp)

    if(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN)
        set_target_properties(${plugin} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    endif()

    target_include_directories(${plugin} PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(${plugin} PRIVATE slick-trader-core)
    set_target_properties(${plugin} PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
    )
    if(MSVC)
        target_compile_options(${plugin} PRIVATE /FS)
    endif()
endforeach()

add_executable(slick-trader-tests
    test_main.cpp
    test_broker_status_injection.cpp
    test_strategy_ownership.cpp
    test_script_strategy.cpp
    test_sha256.cpp
    # Includes strategies/market_maker.cpp directly — the plugin has no header, and its quote-slot
    # state machine is what the test drives.
    test_market_maker_quote_slots.cpp
    test_strategy_config_event.cpp
    test_broker_registry.cpp
    test_futures_accounting.cpp
    test_order_request_routing.cpp
    test_md_subscription.cpp
    test_level2_book.cpp
    test_fill_history.cpp
    test_workspace_store.cpp
    test_browser_policy.cpp
    test_web_setup_script.cpp
    test_web_icon_assets.cpp
    test_mbo_book.cpp
    test_instrument_status.cpp
    test_position_store.cpp
    test_spread_fills.cpp
    test_web_server_shutdown.cpp
    test_web_server_http.cpp
    test_environment.cpp
    test_sim_control.cpp
    # Building blocks under brokers/common, shared by out-of-tree brokers.
    test_broker_state_files.cpp
    test_level_book.cpp
    test_order_book_publisher.cpp
    test_order_entry.cpp
    test_polled_link.cpp
    test_price_scale.cpp
)

if(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN)
    set_target_properties(slick-trader-tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
endif()

target_include_directories(slick-trader-tests PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(slick-trader-tests PRIVATE
    slick-trader-core
    GTest::gtest
)
target_compile_definitions(slick-trader-tests PRIVATE
    SLICK_TRADER_TEST_PLUGIN_PATH="$<TARGET_FILE:probe_plugin>"
    SLICK_TRADER_TEST_STALE_PLUGIN_PATH="$<TARGET_FILE:stale_plugin>"
    SLICK_TRADER_WEB_SETUP_SCRIPT="${CMAKE_SOURCE_DIR}/scripts/slick-trader-web.bat"
    SLICK_TRADER_WEB_STATIC_DIR="${CMAKE_SOURCE_DIR}/web/static"
)

# Every broker the executable carries, so the registry test sees the same set - plus
# the suites brokers declared through slick_trader_add_broker(... TESTS ...), which
# is how an out-of-tree broker's tests get built.
slick_trader_link_brokers(slick-trader-tests)
get_property(_slick_trader_broker_tests GLOBAL PROPERTY SLICK_TRADER_BROKER_TESTS)
if(_slick_trader_broker_tests)
    target_sources(slick-trader-tests PRIVATE ${_slick_trader_broker_tests})
endif()

# Same trick again for strategies/order_stacker.cpp: applying a config update on the worker
# thread is what the test drives. That plugin is built on the header-only slick-stacker ladder
# engine, which only exists when the strategy plugins are part of this build.
if(TARGET slick::stacker)
    target_sources(slick-trader-tests PRIVATE test_order_stacker_config_apply.cpp)
    target_link_libraries(slick-trader-tests PRIVATE slick::stacker)
endif()
add_dependencies(slick-trader-tests probe_plugin stale_plugin)

# The Python strategy module, loaded as the engine does. Windows finds python3xx.dll in the folder
# the config names, as a deployed engine without Python on PATH would.
if(SLICK_TRADER_PYTHON_AVAILABLE)
    target_sources(slick-trader-tests PRIVATE test_python_strategy.cpp)
    target_compile_definitions(slick-trader-tests PRIVATE
        SLICK_TRADER_TEST_PYTHON_HOST="$<TARGET_FILE:slick_trader_python>"
        SLICK_TRADER_PYTHON_EXAMPLES="${CMAKE_SOURCE_DIR}/strategies/python"
    )
    if(WIN32 AND Python_RUNTIME_LIBRARY_DIRS)
        list(GET Python_RUNTIME_LIBRARY_DIRS 0 _slick_trader_python_dir)
        target_compile_definitions(slick-trader-tests PRIVATE
            SLICK_TRADER_TEST_PYTHON_DIR="${_slick_trader_python_dir}"
        )
    endif()
    add_dependencies(slick-trader-tests slick_trader_python)
endif()

if(MSVC)
    target_compile_options(slick-trader-tests PRIVATE /FS)
endif()

include(GoogleTest)
gtest_discover_tests(slick-trader-tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES TIMEOUT 60
)

# The dashboard's scripts, under node's own test runner against the vendored libraries. It needs node
# 18.1 or later for `node --test`. js/tools/package.json declares those scripts ES modules, so no
# module detection is needed. Skipped without such a node: nothing else in the build needs it.
find_program(SLICK_TRADER_NODE node)
set(_slick_trader_node_version "")
if(SLICK_TRADER_NODE)
    execute_process(COMMAND ${SLICK_TRADER_NODE} --version
        OUTPUT_VARIABLE _slick_trader_node_version OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _slick_trader_node_result ERROR_QUIET)
    if(_slick_trader_node_result EQUAL 0)
        string(REGEX REPLACE "^v" "" _slick_trader_node_version "${_slick_trader_node_version}")
    else()
        set(_slick_trader_node_version "")
    endif()
endif()
if(_slick_trader_node_version AND _slick_trader_node_version VERSION_GREATER_EQUAL 18.1)
    add_test(NAME web.ladder_columns
        COMMAND ${SLICK_TRADER_NODE} --test ${CMAKE_CURRENT_SOURCE_DIR}/web/ladder_columns.test.mjs)
    set_tests_properties(web.ladder_columns PROPERTIES TIMEOUT 60)
else()
    message(STATUS "node 18.1 or later not found (${SLICK_TRADER_NODE} ${_slick_trader_node_version}): "
                   "the dashboard's script tests are skipped")
endif()

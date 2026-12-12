# slick_trader_python: the module that runs Python strategies. The engine loads it only when an
# enabled strategy config names a script (StrategyLoader::load_script), so the engine and core do not
# link Python. Built into the executable's folder, where the loader looks for it.
add_library(slick_trader_python SHARED
    python_bindings.cpp
    python_exports.cpp
    python_runtime.cpp
)

if(SLICK_TRADER_DISABLE_CXX_MODULE_SCAN)
    set_target_properties(slick_trader_python PROPERTIES CXX_SCAN_FOR_MODULES OFF)
endif()

target_include_directories(slick_trader_python PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(slick_trader_python PRIVATE
    slick-trader-core
    pybind11::embed
    ${CMAKE_DL_LIBS}
)

# Hidden visibility, except on macOS: there ld64 reports the logger's inline thread_local
# (tls_thread_ring_exit) as a duplicate symbol once two of the module's files include it.
if(NOT APPLE)
    set_target_properties(slick_trader_python PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
endif()

set_target_properties(slick_trader_python PROPERTIES
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:slick-trader>"
    LIBRARY_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:slick-trader>"
)

# The executable alone does not need the module, but a build that has one should have both.
add_dependencies(slick-trader slick_trader_python)

if(MSVC)
    target_compile_options(slick_trader_python PRIVATE /FS /bigobj)
endif()

install(TARGETS slick_trader_python
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION bin
)

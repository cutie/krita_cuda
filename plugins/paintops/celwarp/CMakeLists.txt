set(kritacelwarppaintop_SOURCES
    celwarp_paintop_plugin.cpp
    kis_celwarp_paintop.cpp
    kis_celwarp_paintop_settings.cpp
    KisCelWarpOptionData.cpp
    KisCelWarpOptionWidget.cpp
    KisCelWarpSession.cpp
    KisCelTrace.cpp
    KisCelLines.cpp
    )

kis_add_library(kritacelwarppaintop MODULE ${kritacelwarppaintop_SOURCES})
target_link_libraries(kritacelwarppaintop kritaui kritalibpaintop)

# potrace (optional): the "traced" resampling modes; without it they act as Cel
find_path(POTRACE_INCLUDE_DIR potracelib.h)
find_library(POTRACE_LIBRARY potrace)
if (POTRACE_INCLUDE_DIR AND POTRACE_LIBRARY)
    set(CELWARP_POTRACE ${POTRACE_LIBRARY} PARENT_SCOPE)
    set(CELWARP_POTRACE ${POTRACE_LIBRARY})
    target_include_directories(kritacelwarppaintop PRIVATE ${POTRACE_INCLUDE_DIR})
    target_compile_definitions(kritacelwarppaintop PRIVATE HAVE_POTRACE)
    target_link_libraries(kritacelwarppaintop ${POTRACE_LIBRARY})
endif()
install(TARGETS kritacelwarppaintop DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

if (BUILD_TESTING)
    add_subdirectory(tests)
endif()

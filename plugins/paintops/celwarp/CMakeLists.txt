set(kritacelwarppaintop_SOURCES
    celwarp_paintop_plugin.cpp
    kis_celwarp_paintop.cpp
    kis_celwarp_paintop_settings.cpp
    KisCelWarpOptionData.cpp
    KisCelWarpOptionWidget.cpp
    KisCelWarpSession.cpp
    )

kis_add_library(kritacelwarppaintop MODULE ${kritacelwarppaintop_SOURCES})
target_link_libraries(kritacelwarppaintop kritaui kritalibpaintop)
install(TARGETS kritacelwarppaintop DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

if (BUILD_TESTING)
    add_subdirectory(tests)
endif()

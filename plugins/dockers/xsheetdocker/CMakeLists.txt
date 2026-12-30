set(KRITA_XSHEETDOCKER_SOURCES
    XsheetDocker.cpp
)

kis_add_library(kritaxsheetdocker MODULE ${KRITA_XSHEETDOCKER_SOURCES})
target_link_libraries(kritaxsheetdocker kritaui kritaimage)
install(TARGETS kritaxsheetdocker DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

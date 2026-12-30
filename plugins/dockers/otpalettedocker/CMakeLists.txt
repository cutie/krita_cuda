set(KRITA_OTPALETTEDOCKER_SOURCES
    OtPaletteDocker.cpp
)

kis_add_library(kritaotpalettedocker MODULE ${KRITA_OTPALETTEDOCKER_SOURCES})
target_link_libraries(kritaotpalettedocker kritaui)
install(TARGETS kritaotpalettedocker DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

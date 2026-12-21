set(kritacspbrushpaintop_SOURCES
    KisCspPaintOpPlugin.cpp
    KisCspBrushOptionData.cpp
    KisCspPaintOp.cpp
    KisCspPaintOpSettings.cpp
    KisCspPaintOpSettingsWidget.cpp
    KisCspDynamicsButton.cpp
)

kis_add_library(kritacspbrushpaintop MODULE ${kritacspbrushpaintop_SOURCES})
target_link_libraries(kritacspbrushpaintop
    kritaui
    kritalibpaintop
    kritalibbrush
    kritaresources
    kritaresourcewidgets
)
install(TARGETS kritacspbrushpaintop DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

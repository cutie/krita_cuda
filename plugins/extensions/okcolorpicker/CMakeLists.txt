set(kritaokcolorpicker_SOURCES
    OkColorSpace.cpp
    OkColorWheel.cpp
    OkColorSliders.cpp
    OkShopStroke.cpp
    OkColorPickerPopup.cpp
    OkColorPickerPlugin.cpp
)

kis_add_library(kritaokcolorpicker MODULE ${kritaokcolorpicker_SOURCES})
target_link_libraries(kritaokcolorpicker kritaimage kritaui)
install(TARGETS kritaokcolorpicker DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES okcolorpicker.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)

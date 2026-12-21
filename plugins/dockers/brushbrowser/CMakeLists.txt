set(kritabrushbrowser_SOURCES
    BrushEmblems.cpp
    BrushBrowserStore.cpp
    BrushPresetRegistry.cpp
    PresetDiffDialog.cpp
    BrushBrowserWidgets.cpp
    HotkeyGridWidget.cpp
    BrushBrowserController.cpp
    BrushBrowserWidget.cpp
    BrushBrowserDock.cpp
    BrushBrowserPlugin.cpp
)

kis_add_library(kritabrushbrowser MODULE ${kritabrushbrowser_SOURCES})
target_link_libraries(kritabrushbrowser kritaimage kritaui Qt6::Xml)
install(TARGETS kritabrushbrowser DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES brushbrowser.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

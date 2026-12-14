set(kritacutoutoverlay_SOURCES
    CutoutSyncClient.cpp
    CutoutDecoration.cpp
    CutoutPopover.cpp
    CutoutOverlayPlugin.cpp
)

kis_add_library(kritacutoutoverlay MODULE ${kritacutoutoverlay_SOURCES})
target_link_libraries(kritacutoutoverlay kritaimage kritaui Qt6::Network)
install(TARGETS kritacutoutoverlay DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES cutoutoverlay.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)

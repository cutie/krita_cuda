set(kritaanimtools_SOURCES
    AnimScrubber.cpp
    AnimShiftTrace.cpp
    AnimTimelineRuler.cpp
    AnimToolsPlugin.cpp
)

kis_add_library(kritaanimtools MODULE ${kritaanimtools_SOURCES})
target_link_libraries(kritaanimtools kritaimage kritaui)
install(TARGETS kritaanimtools DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES animtools.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)

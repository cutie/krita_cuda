kis_add_library(kritahoverpan MODULE HoverPanPlugin.cpp)
target_link_libraries(kritahoverpan kritaui)
install(TARGETS kritahoverpan DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})
install(FILES hoverpan.action DESTINATION ${KDE_INSTALL_DATADIR}/krita/actions)

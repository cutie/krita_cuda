kis_add_library(kritascratchpad MODULE ScratchpadDocker.cpp)
target_link_libraries(kritascratchpad kritaimage kritaui)
install(TARGETS kritascratchpad DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

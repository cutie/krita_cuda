kis_add_library(kritaspritedocker MODULE SpriteDocker.cpp)
target_link_libraries(kritaspritedocker kritaui)
install(TARGETS kritaspritedocker DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

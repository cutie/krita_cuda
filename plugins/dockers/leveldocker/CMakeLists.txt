set(KRITA_LEVELDOCKER_SOURCES
    LevelDocker.cpp
)

kis_add_library(kritaleveldocker MODULE ${KRITA_LEVELDOCKER_SOURCES})
target_link_libraries(kritaleveldocker kritaui kritaimage)
install(TARGETS kritaleveldocker DESTINATION ${KRITA_PLUGIN_INSTALL_DIR})

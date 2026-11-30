kis_add_tests(
    kis_kra_loader_test.cpp
    LINK_LIBRARIES kritaui kritalibkra kritatestsdk
    )


kis_add_test(
    kis_kra_saver_test.cpp
    LINK_LIBRARIES kritaui kritalibkra kritatransformmaskstubs
    )

kis_add_test(
    KisSpriteLayerTest.cpp
    TEST_NAME libkra-KisSpriteLayerTest
    LINK_LIBRARIES kritaui kritalibkra kritatestsdk
    )

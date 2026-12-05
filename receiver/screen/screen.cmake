# Status screen for the Corne receiver, included by HID Remapper's
# firmware-bluetooth/CMakeLists.txt when RECEIVER_SCREEN_DIR is set.
target_sources(app PRIVATE
    ${RECEIVER_SCREEN_DIR}/receiver_screen.c
    ${RECEIVER_SCREEN_DIR}/../../boards/shields/msp1503_screen/src/bongo_cat_images.c
    ${RECEIVER_SCREEN_DIR}/../../drivers/display/ssd1327_i2c.c
)

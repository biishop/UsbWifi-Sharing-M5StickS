# WHOLE_ARCHIVE : TinyUSB fournit des versions "weak" vides de ses callbacks.
# Sans cette option, l'editeur de liens garde ces versions vides au lieu des
# notres (mtp_ops.c, usb_descriptors.c), et l'appareil refuse toute commande MTP.
idf_component_register(
    SRCS "main.c" "pmic.c" "lcd.c" "font8x16.c" "buttons.c" "storage.c"
         "objstore.c" "mtp_ops.c" "usb_dev.c" "usb_descriptors.c" "fs_preerase.c"
         "link_wifi.c" "syncdb.c" "sync.c"
    INCLUDE_DIRS "." "usb"
    WHOLE_ARCHIVE)

# TinyUSB est utilise directement (sans esp_tinyusb) : il doit trouver notre tusb_config.h.
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/usb")

# Pre-effacement (fs_preerase.c) : interception des acces flash d'esp_littlefs,
# et acces a son en-tete prive pour le verrou et le handle LittleFS.
idf_component_get_property(lfs_dir joltwallet__littlefs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${lfs_dir}/src")
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=littlefs_esp_part_read"
    "-Wl,--wrap=littlefs_esp_part_write"
    "-Wl,--wrap=littlefs_esp_part_erase")

idf_component_register(
    SRCS "usb_hid.c"
        "xinput.c"
        "mmc.c"
        "jiggler.c"
        "usb_net.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        kvm_board
        kvm_config
        kvm_media
        esp_driver_gpio
        esp_tinyusb
        esp_timer
        kvm_timing
        kvm_usb_video
        kvm_net
        esp_netif
        esp_event
        espressif__mdns
)

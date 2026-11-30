idf_component_register(
    SRCS "kvm_atx.c" "kvmsw_remote.c" "kvmsw_expand.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_uart
        esp_timer
        lwip
        kvm_config
)

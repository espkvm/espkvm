idf_build_get_property(target IDF_TARGET)
set(IDF_VERSION "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")

set(srcs
    "descriptors_control.c"
    "tinyusb.c"
    "usb_descriptors.c"
    "tinyusb_task.c"
    )

set(priv_req "")

# USB-PHY driver
# For IDF 6.x and later, usb_phy driver is moved from usb to esp_hw_support
if(IDF_VERSION VERSION_LESS "6.0.0")
    list(APPEND priv_req usb)
else()
    list(APPEND priv_req esp_hw_support)
endif()

if(CONFIG_TINYUSB_CDC_ENABLED)
    list(APPEND srcs
        "cdc.c"
        "tinyusb_cdc_acm.c"
        )
    if(CONFIG_VFS_SUPPORT_IO)
        list(APPEND srcs
            "tinyusb_console.c"
            "vfs_tinyusb.c"
            )
    endif() # CONFIG_VFS_SUPPORT_IO
endif() # CONFIG_TINYUSB_CDC_ENABLED

# ESP-KVM fork: the MSC storage sources (tinyusb_msc.c, storage_*.c) are removed.
# They own tud_msc_*_cb as strong symbols tied to a whole-card/flash model; ESP-KVM
# supplies its own tud_msc_*_cb serving a selected image file. CFG_TUD_MSC is forced
# on in tusb_config.h so the underlying tinyusb MSC class driver still compiles, while
# CONFIG_TINYUSB_MSC_ENABLED stays off so none of this component's storage code does.


# ESP-KVM fork: tinyusb_net.c is removed. It owns tud_network_*_cb and puts the
# MAC address string at a fixed string index that ESP-KVM gives another
# interface; ESP-KVM's own glue (components/kvm_hid/usb_net.c) takes its place.

# Software VBUS monitoring is available only on esp32p4
if(${target} STREQUAL "esp32p4")
    list(APPEND srcs "tinyusb_vbus_monitor.c")

    # VBUS monitoring on ESP32-P4 requires GPIO driver
    if(IDF_VERSION VERSION_GREATER_EQUAL "5.3")
        list(APPEND priv_req esp_driver_gpio)
    else()
        list(APPEND priv_req driver)
    endif()
endif() # esp32p4

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "include_private"
                       PRIV_REQUIRES ${priv_req}
                       REQUIRES fatfs vfs
                       )

# Determine whether tinyusb is fetched from component registry or from local path
idf_build_get_property(build_components BUILD_COMPONENTS)
if(tinyusb IN_LIST build_components)
    set(tinyusb_name tinyusb) # Local component
else()
    set(tinyusb_name espressif__tinyusb) # Managed component
endif()

# Pass tusb_config.h from this component to TinyUSB
idf_component_get_property(tusb_lib ${tinyusb_name} COMPONENT_LIB)
target_include_directories(${tusb_lib} PRIVATE "include")

# ESP-KVM fork: the USB network's transfer buffers go to PSRAM (tusb_config.h,
# KVM_TUSB_NCM_PSRAM). They are 8 KB the device pays whether the network is on
# or not, and internal RAM is the tight one. Only this file: every other class
# keeps its buffers in internal RAM.
idf_component_get_property(tusb_dir ${tinyusb_name} COMPONENT_DIR)
set_source_files_properties("${tusb_dir}/src/class/net/ncm_device.c"
                            TARGET_DIRECTORY ${tusb_lib}
                            PROPERTIES COMPILE_DEFINITIONS "KVM_TUSB_NCM_PSRAM=1")

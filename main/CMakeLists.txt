idf_component_register(
    SRCS "main.c" "profile_auto.c" "boot_cores.c"
    INCLUDE_DIRS "."
    REQUIRES
        video_pipeline
        kvm_net
        kvm_web
        kvm_rtc
        kvm_hid
        kvm_runbook
        kvm_sched
        kvm_notify
        kvm_regions
        kvm_cec
        kvm_config
        kvm_log
        kvm_atx
        kvm_serial
        kvm_tools
        kvm_audio
        kvm_netlog
        kvm_vnc
        kvm_webrtc
        kvm_mqtt
        nvs_flash
        kvm_storage
        kvm_media
        kvm_record
        kvm_upload
        kvm_display
        kvm_speaker
        app_update
        esp_timer
        espcoredump
)

# boot_cores.c keeps core 1 stopped while core 0 creates the first tasks.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_startup_start_app"
                                                 "-Wl,--wrap=xPortStartScheduler"
                                                 "-u __wrap_esp_startup_start_app")

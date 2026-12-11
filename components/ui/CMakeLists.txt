idf_component_register(
    SRCS "ui.c"
    INCLUDE_DIRS "include"
    REQUIRES board epaper gfx qrcodegen wifi_manager esp_system esp_timer
             app_config battery net_client recorder web_server
)

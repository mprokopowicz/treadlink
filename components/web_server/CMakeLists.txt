# include/index_html.h is generated from web/index.html: after editing the page
# run tools/gen_index_html.py (CI checks it with --check).
idf_component_register(
    SRCS "web_server.c" "web_util.c" "ota_update.c" "release_update.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server cjson config_store ble_ftms_client data_bridge
             app_update esp_app_format bootloader_support wifi_manager
             esp_http_client mbedtls
)

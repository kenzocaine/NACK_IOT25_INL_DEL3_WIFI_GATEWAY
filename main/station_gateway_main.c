/*
 * ESP32 UART <-> HTTP gateway for IoT-passagesystem
 *
 * UART protocol:
 *   STX LEN PAYLOAD CHK ETX
 *   PAYLOAD: V1|SID|COMMAND|DATA
 *   CHK: XOR of all payload bytes
 *
 * Expected Arduino -> ESP32 commands:
 *   V1|0|UID|04A1B2C3
 *   V1|37848|PIN|1772
 *   V1|0|PING|
 *
 * ESP32 -> Arduino responses:
 *   V1|sid|REQ_PIN|
 *   V1|sid|OK|
 *   V1|sid|ERR|
 *   V1|sid|LOCKED|
 *   V1|sid|TIMEOUT|
 *   V1|sid|NACK|REASON
 */

 #include <stdio.h>
 #include <stdlib.h>
 #include <string.h>
 #include <stdbool.h>
 #include <stdint.h>
 
 #include "freertos/FreeRTOS.h"
 #include "freertos/task.h"
 #include "freertos/event_groups.h"
 
 #include "esp_system.h"
 #include "esp_wifi.h"
 #include "esp_event.h"
 #include "esp_log.h"
 #include "esp_err.h"
 #include "esp_http_client.h"
 #include "nvs_flash.h"
 
 #include "lwip/err.h"
 #include "lwip/sys.h"
 
 #include "driver/uart.h"
 #include "driver/gpio.h"
 #include "cJSON.h"
 
 /* ####################################################### */
 /*                          WIFI                           */
 /* ####################################################### */
 
 #define EXAMPLE_ESP_WIFI_SSID      CONFIG_ESP_WIFI_SSID
 #define EXAMPLE_ESP_WIFI_PASS      CONFIG_ESP_WIFI_PASSWORD
 #define EXAMPLE_ESP_MAXIMUM_RETRY  CONFIG_ESP_MAXIMUM_RETRY
 
 #ifndef CONFIG_ACCESS_API_BASE_URL
 #define CONFIG_ACCESS_API_BASE_URL "http://172.20.10.2:8000"
 #endif
 
 #define API_BASE_URL CONFIG_ACCESS_API_BASE_URL
 
 #if CONFIG_ESP_WPA3_SAE_PWE_HUNT_AND_PECK
 #define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
 #define EXAMPLE_H2E_IDENTIFIER ""
 #elif CONFIG_ESP_WPA3_SAE_PWE_HASH_TO_ELEMENT
 #define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
 #define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
 #elif CONFIG_ESP_WPA3_SAE_PWE_BOTH
 #define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
 #define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
 #else
 #define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
 #define EXAMPLE_H2E_IDENTIFIER ""
 #endif
 
 #if CONFIG_ESP_WIFI_AUTH_OPEN
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
 #elif CONFIG_ESP_WIFI_AUTH_WEP
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
 #elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
 #elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
 #elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
 #elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
 #elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
 #elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
 #else
 #define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
 #endif
 
 static EventGroupHandle_t s_wifi_event_group;
 #define WIFI_CONNECTED_BIT BIT0
 #define WIFI_FAIL_BIT      BIT1
 
 static const char *TAG = "access_gateway";
 static int s_retry_num = 0;
 
 static void event_handler(void *arg, esp_event_base_t event_base,
                           int32_t event_id, void *event_data)
 {
     if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
         esp_wifi_connect();
     } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
         if (s_retry_num < EXAMPLE_ESP_MAXIMUM_RETRY) {
             esp_wifi_connect();
             s_retry_num++;
             ESP_LOGI(TAG, "retry to connect to the AP");
         } else {
             xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
         }
         ESP_LOGI(TAG, "connect to the AP fail");
     } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
         ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
         ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
         s_retry_num = 0;
         xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
     }
 }
 
 static void wifi_init_sta(void)
 {
     s_wifi_event_group = xEventGroupCreate();
 
     ESP_ERROR_CHECK(esp_netif_init());
     ESP_ERROR_CHECK(esp_event_loop_create_default());
     esp_netif_create_default_wifi_sta();
 
     wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
     ESP_ERROR_CHECK(esp_wifi_init(&cfg));
 
     esp_event_handler_instance_t instance_any_id;
     esp_event_handler_instance_t instance_got_ip;
     ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                         &event_handler, NULL,
                                                         &instance_any_id));
     ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                         &event_handler, NULL,
                                                         &instance_got_ip));
 
     wifi_config_t wifi_config = {
         .sta = {
             .ssid = EXAMPLE_ESP_WIFI_SSID,
             .password = EXAMPLE_ESP_WIFI_PASS,
             .threshold.authmode = ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD,
             .sae_pwe_h2e = ESP_WIFI_SAE_MODE,
             .sae_h2e_identifier = EXAMPLE_H2E_IDENTIFIER,
         },
     };
 
     ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
     ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
     ESP_ERROR_CHECK(esp_wifi_start());
 
     EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                            pdFALSE,
                                            pdFALSE,
                                            portMAX_DELAY);
 
     if (bits & WIFI_CONNECTED_BIT) {
         ESP_LOGI(TAG, "connected to ap SSID:%s", EXAMPLE_ESP_WIFI_SSID);
     } else if (bits & WIFI_FAIL_BIT) {
         ESP_LOGE(TAG, "failed to connect to SSID:%s", EXAMPLE_ESP_WIFI_SSID);
     } else {
         ESP_LOGE(TAG, "unexpected wifi event");
     }
 }
 
 /* ####################################################### */
 /*                          UART                           */
 /* ####################################################### */
 
 #define UART_PORT       UART_NUM_1
 #define UART_RX_BUF_SIZE 1024
 #define UART_TX_BUF_SIZE 1024
 #define UART_TXD_PIN    GPIO_NUM_16
 #define UART_RXD_PIN    GPIO_NUM_17
 
 #define STX 0x02
 #define ETX 0x03
 #define MAX_PAYLOAD_LEN 255
 
 typedef struct {
     int sid;
     char command[16];
     char data[128];
 } access_message_t;
 
 typedef struct {
     char status[16];
     int sid;
     int ttl_seconds;
 } api_response_t;
 
 static uint8_t payload_checksum(const uint8_t *payload, uint8_t len)
 {
     uint8_t chk = 0;
     for (uint8_t i = 0; i < len; i++) {
         chk ^= payload[i];
     }
     return chk;
 }
 
 static esp_err_t uart_send_payload(const char *payload)
 {
     size_t payload_len = strlen(payload);
     if (payload_len > MAX_PAYLOAD_LEN) {
         ESP_LOGE(TAG, "payload too long: %u", (unsigned) payload_len);
         return ESP_ERR_INVALID_SIZE;
     }
 
     uint8_t frame[1 + 1 + MAX_PAYLOAD_LEN + 1 + 1];
     frame[0] = STX;
     frame[1] = (uint8_t) payload_len;
     memcpy(&frame[2], payload, payload_len);
     frame[2 + payload_len] = payload_checksum((const uint8_t *) payload, (uint8_t) payload_len);
     frame[3 + payload_len] = ETX;
 
     int written = uart_write_bytes(UART_PORT, frame, payload_len + 4);
     ESP_LOGI(TAG, "UART TX: %s", payload);
     return written == (int) payload_len + 4 ? ESP_OK : ESP_FAIL;
 }
 
 static void uart_send_command(int sid, const char *command, const char *data)
 {
     char payload[MAX_PAYLOAD_LEN + 1];
     snprintf(payload, sizeof(payload), "V1|%d|%s|%s", sid, command, data ? data : "");
     uart_send_payload(payload);
 }
 
 static void uart_send_nack(int sid, const char *reason)
 {
     uart_send_command(sid, "NACK", reason);
 }
 
 static bool is_hex_ascii_string(const char *s)
 {
     if (s == NULL || s[0] == '\0') return false;
     for (size_t i = 0; s[i] != '\0'; i++) {
         bool ok = (s[i] >= '0' && s[i] <= '9') ||
                   (s[i] >= 'A' && s[i] <= 'F') ||
                   (s[i] >= 'a' && s[i] <= 'f');
         if (!ok) return false;
     }
     return true;
 }
 
 static bool parse_payload(char *payload, access_message_t *msg)
 {
     // Expected: V1|SID|COMMAND|DATA
     char *saveptr = NULL;
     char *version = strtok_r(payload, "|", &saveptr);
     char *sid_str = strtok_r(NULL, "|", &saveptr);
     char *command = strtok_r(NULL, "|", &saveptr);
     char *data = strtok_r(NULL, "", &saveptr); // keep rest, may be empty
 
     if (version == NULL || sid_str == NULL || command == NULL || data == NULL) {
         return false;
     }
     if (strcmp(version, "V1") != 0) {
         return false;
     }
 
     char *endptr = NULL;
     long sid = strtol(sid_str, &endptr, 10);
     if (*endptr != '\0' || sid < 0 || sid > INT32_MAX) {
         return false;
     }
 
     msg->sid = (int) sid;
     strlcpy(msg->command, command, sizeof(msg->command));
     strlcpy(msg->data, data, sizeof(msg->data));
     return true;
 }
 
 static void init_uart(void)
 {
     const uart_config_t uart_config = {
         .baud_rate = 9600,
         .data_bits = UART_DATA_8_BITS,
         .parity = UART_PARITY_DISABLE,
         .stop_bits = UART_STOP_BITS_1,
         .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
         .source_clk = UART_SCLK_DEFAULT,
     };
 
     ESP_ERROR_CHECK(uart_driver_install(UART_PORT, UART_RX_BUF_SIZE, UART_TX_BUF_SIZE, 0, NULL, 0));
     ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uart_config));
     ESP_ERROR_CHECK(uart_set_pin(UART_PORT, UART_TXD_PIN, UART_RXD_PIN,
                                  UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
 }
 
 /* ####################################################### */
 /*                          HTTP                           */
 /* ####################################################### */
 
 typedef struct {
     char *buf;
     size_t size;
     size_t len;
 } http_response_buffer_t;
 
 static esp_err_t http_event_handler(esp_http_client_event_t *evt)
 {
     if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data && evt->data && evt->data_len > 0) {
         http_response_buffer_t *rb = (http_response_buffer_t *) evt->user_data;
         if (rb->len < rb->size - 1) {
             size_t copy_len = evt->data_len;
             size_t free_space = (rb->size - 1) - rb->len;
             if (copy_len > free_space) copy_len = free_space;
             memcpy(rb->buf + rb->len, evt->data, copy_len);
             rb->len += copy_len;
             rb->buf[rb->len] = '\0';
         }
     }
     return ESP_OK;
 }
 
 static esp_err_t http_post_json(const char *endpoint, const char *json_body,
                                 char *response_buf, size_t response_buf_size,
                                 int *status_code)
 {
     char url[160];
     snprintf(url, sizeof(url), "%s%s", API_BASE_URL, endpoint);
 
     if (response_buf_size > 0) response_buf[0] = '\0';
     http_response_buffer_t rb = {
         .buf = response_buf,
         .size = response_buf_size,
         .len = 0,
     };
 
     esp_http_client_config_t config = {
         .url = url,
         .method = HTTP_METHOD_POST,
         .timeout_ms = 5000,
         .event_handler = http_event_handler,
         .user_data = &rb,
     };
 
     esp_http_client_handle_t client = esp_http_client_init(&config);
     if (client == NULL) {
         return ESP_FAIL;
     }
 
     esp_http_client_set_header(client, "Content-Type", "application/json");
     esp_http_client_set_header(client, "Accept", "application/json");
     esp_http_client_set_post_field(client, json_body, strlen(json_body));
 
     ESP_LOGI(TAG, "HTTP POST %s body: %s", endpoint, json_body);
     esp_err_t err = esp_http_client_perform(client);
     if (err == ESP_OK) {
         int code = esp_http_client_get_status_code(client);
         int content_length = esp_http_client_get_content_length(client);
         if (status_code) *status_code = code;
         ESP_LOGI(TAG, "HTTP %s -> %d, content_length=%d, body_len=%d: %s",
                  endpoint, code, content_length, (int) rb.len, response_buf);
     } else {
         ESP_LOGE(TAG, "HTTP POST %s failed: %s", endpoint, esp_err_to_name(err));
     }
 
     esp_http_client_cleanup(client);
     return err;
 }
 
 static bool parse_api_response(const char *json, api_response_t *out)
 {
     cJSON *root = cJSON_Parse(json);
     if (root == NULL) {
         return false;
     }
 
     const cJSON *status =
         cJSON_GetObjectItemCaseSensitive(root, "status");
 
     const cJSON *sid =
         cJSON_GetObjectItemCaseSensitive(root, "sid");
 
     const cJSON *ttl =
         cJSON_GetObjectItemCaseSensitive(root, "ttl_seconds");
 
     if (!cJSON_IsString(status)) {
         cJSON_Delete(root);
         return false;
     }
 
     int sid_value = 0;
 
     if (cJSON_IsNumber(sid)) {
         sid_value = sid->valueint;
     }
     else if (cJSON_IsString(sid) && sid->valuestring != NULL) {
         sid_value = atoi(sid->valuestring);
     }
     else {
         cJSON_Delete(root);
         return false;
     }
 
     strlcpy(out->status,
             status->valuestring,
             sizeof(out->status));
 
     out->sid = sid_value;
 
     out->ttl_seconds =
         cJSON_IsNumber(ttl) ? ttl->valueint : 0;
 
     cJSON_Delete(root);
     return true;
 }
 
 static void handle_uid(const access_message_t *msg)
 {
     if (msg->sid != 0 || !is_hex_ascii_string(msg->data)) {
         uart_send_nack(msg->sid, "BAD_FORMAT");
         return;
     }
 
     char body[256];
     char response[256];
     int status_code = 0;
     snprintf(body, sizeof(body), "{\"uid\":\"%s\"}", msg->data);
 
     esp_err_t err = http_post_json("/auth/uid", body, response, sizeof(response), &status_code);
     if (err != ESP_OK || status_code != 200) {
         uart_send_nack(msg->sid, "HTTP_ERROR");
         return;
     }
 
     api_response_t api = {0};
     if (!parse_api_response(response, &api)) {
         uart_send_nack(msg->sid, "BAD_API_RESPONSE");
         return;
     }
 
     uart_send_command(api.sid, api.status, "");
 }
 
 static void handle_pin(const access_message_t *msg)
 {
     if (msg->sid <= 0 || msg->data[0] == '\0') {
         uart_send_nack(msg->sid, "BAD_FORMAT");
         return;
     }
 
     char body[256];
     char response[256];
     int status_code = 0;
     snprintf(body, sizeof(body), "{\"sid\":\"%d\",\"pin\":\"%s\"}", msg->sid, msg->data);
 
     esp_err_t err = http_post_json("/auth/pin", body, response, sizeof(response), &status_code);
     if (err != ESP_OK || status_code != 200) {
         uart_send_nack(msg->sid, "HTTP_ERROR");
         return;
     }
 
     api_response_t api = {0};
     if (!parse_api_response(response, &api)) {
         uart_send_nack(msg->sid, "BAD_API_RESPONSE");
         return;
     }
 
     uart_send_command(api.sid, api.status, "");
 }
 
 static void handle_access_message(const access_message_t *msg)
 {
     ESP_LOGI(TAG, "CMD=%s SID=%d DATA=%s", msg->command, msg->sid, msg->data);
 
     if (strcmp(msg->command, "UID") == 0) {
         handle_uid(msg);
     } else if (strcmp(msg->command, "PIN") == 0) {
         handle_pin(msg);
     } else if (strcmp(msg->command, "PING") == 0) {
         uart_send_command(msg->sid, "PONG", "");
     } else if (strcmp(msg->command, "RESET") == 0) {
         uart_send_command(msg->sid, "OK", "");
     } else {
         uart_send_nack(msg->sid, "UNKNOWN_COMMAND");
     }
 }
 
 /* Byte-wise frame parser: tolerates fragmented UART reads. */
 static void rx_task(void *arg)
 {
     uint8_t byte;
     uint8_t payload[MAX_PAYLOAD_LEN + 1];
     uint8_t len = 0;
     uint8_t pos = 0;
     uint8_t chk = 0;
 
     enum {
         WAIT_STX,
         WAIT_LEN,
         WAIT_PAYLOAD,
         WAIT_CHK,
         WAIT_ETX
     } state = WAIT_STX;
 
     while (1) {
         int n = uart_read_bytes(UART_PORT, &byte, 1, pdMS_TO_TICKS(1000));
         if (n <= 0) continue;
         //ESP_LOGI(TAG, "UART raw byte: 0x%02X ('%c')", byte, (byte >= 0x20 && byte < 0x7F) ? byte : '.');
 
         switch (state) {
         case WAIT_STX:
             if (byte == STX) state = WAIT_LEN;
             break;
 
         case WAIT_LEN:
             len = byte;
             if (len == 0 || len > MAX_PAYLOAD_LEN) {
                 uart_send_nack(0, "BAD_LENGTH");
                 state = WAIT_STX;
             } else {
                 pos = 0;
                 chk = 0;
                 state = WAIT_PAYLOAD;
             }
             break;
 
         case WAIT_PAYLOAD:
             payload[pos++] = byte;
             chk ^= byte;
             if (pos >= len) state = WAIT_CHK;
             break;
 
         case WAIT_CHK:
             if (byte != chk) {
                 uart_send_nack(0, "BAD_CHECKSUM");
                 state = WAIT_STX;
             } else {
                 state = WAIT_ETX;
             }
             break;
 
         case WAIT_ETX:
             if (byte != ETX) {
                 uart_send_nack(0, "BAD_FORMAT");
                 state = WAIT_STX;
                 break;
             }
 
             payload[len] = '\0';
             ESP_LOGI(TAG, "UART RX payload: %s", (char *) payload);
 
             access_message_t msg = {0};
             char payload_copy[MAX_PAYLOAD_LEN + 1];
             strlcpy(payload_copy, (char *) payload, sizeof(payload_copy));
 
             if (!parse_payload(payload_copy, &msg)) {
                 uart_send_nack(0, "BAD_FORMAT");
             } else {
                 handle_access_message(&msg);
             }
             state = WAIT_STX;
             break;
         }
     }
 }
 
 /* ####################################################### */
 
 void app_main(void)
 {
     esp_err_t ret = nvs_flash_init();
     if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
         ESP_ERROR_CHECK(nvs_flash_erase());
         ret = nvs_flash_init();
     }
     ESP_ERROR_CHECK(ret);
 
     ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
     wifi_init_sta();
 
     init_uart();
     xTaskCreate(rx_task, "uart_rx_task", 4096, NULL, configMAX_PRIORITIES - 1, NULL);
 }
 
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "rom/ets_sys.h"

#include "config_secrets.h"

static const char *TAG = "VEGA_NODE";

#define PIN_DHT11    GPIO_NUM_4
#define PIN_TRIG     GPIO_NUM_5
#define PIN_ECHO     GPIO_NUM_18
#define PIN_SERVO    GPIO_NUM_13
#define PIN_LED      GPIO_NUM_25
#define PIN_BUZZER   GPIO_NUM_26

extern const char ca_crt_start[]   asm("_binary_ca_crt_start");
extern const char node_crt_start[] asm("_binary_node_01_crt_start");
extern const char node_key_start[] asm("_binary_node_01_key_start");

RTC_DATA_ATTR static uint32_t s_boot_count = 0;

static EventGroupHandle_t s_net_events;
#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1
#define MQTT_CONNECTED_BIT  BIT2
#define OTA_REQUESTED_BIT   BIT3

static int s_wifi_retries = 0;
static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static char s_ota_url[256] = {0};
static portMUX_TYPE s_dht_mux = portMUX_INITIALIZER_UNLOCKED;

static void actuators_init(void) {
    gpio_config_t io_out = {
        .pin_bit_mask = (1ULL << PIN_LED) | (1ULL << PIN_BUZZER) | (1ULL << PIN_TRIG),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_out);
    gpio_set_level(PIN_LED, 0);
    gpio_set_level(PIN_BUZZER, 0);
    gpio_set_level(PIN_TRIG, 0);

    gpio_config_t io_in = {
        .pin_bit_mask = (1ULL << PIN_ECHO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_in);

    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_14_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 50,
        .clk_cfg = LEDC_AUTO_CLK
    };
    ledc_timer_config(&t);

    ledc_channel_config_t c = {
        .gpio_num = PIN_SERVO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0
    };
    ledc_channel_config(&c);
}

static void servo_set_angle(int angle_deg) {
    if (angle_deg < 0) angle_deg = 0;
    if (angle_deg > 180) angle_deg = 180;
    uint32_t pulse_us = 500 + (uint32_t)(angle_deg * 2000 / 180);
    uint32_t duty = (pulse_us * 16384) / 20000;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    ESP_LOGI(TAG, "Servo -> %d deg", angle_deg);
}

static void buzzer_beep(int duration_ms) {
    gpio_set_level(PIN_BUZZER, 1);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    gpio_set_level(PIN_BUZZER, 0);
}

static float hcsr04_read_cm(void) {
    int pre = gpio_get_level(PIN_ECHO);
    gpio_set_level(PIN_TRIG, 0);
    ets_delay_us(5);
    gpio_set_level(PIN_TRIG, 1);
    ets_delay_us(12);
    gpio_set_level(PIN_TRIG, 0);

    int64_t t_wait = esp_timer_get_time();
    while (gpio_get_level(PIN_ECHO) == 0) {
        if ((esp_timer_get_time() - t_wait) > 30000) {
            ESP_LOGW(TAG, "HCSR04 timeout wait_high (pre=%d)", pre);
            return -1.0f;
        }
    }
    int64_t t_start = esp_timer_get_time();
    while (gpio_get_level(PIN_ECHO) == 1) {
        if ((esp_timer_get_time() - t_start) > 30000) {
            ESP_LOGW(TAG, "HCSR04 timeout wait_low (pre=%d)", pre);
            return -1.0f;
        }
    }
    return (float)(esp_timer_get_time() - t_start) * 0.0343f / 2.0f;
}

static bool dht11_wait_level(int level, uint32_t timeout_us) {
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(PIN_DHT11) != level) {
        if ((uint32_t)(esp_timer_get_time() - t0) > timeout_us) return false;
    }
    return true;
}

static bool dht11_read_once(int *temp_c, int *hum_pct) {
    uint8_t data[5] = {0};

    gpio_set_pull_mode(PIN_DHT11, GPIO_PULLUP_ONLY);
    gpio_set_direction(PIN_DHT11, GPIO_MODE_INPUT);
    ets_delay_us(100);
    int idle = gpio_get_level(PIN_DHT11);

    gpio_set_direction(PIN_DHT11, GPIO_MODE_OUTPUT_OD);
    gpio_set_level(PIN_DHT11, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_DHT11, 1);
    ets_delay_us(30);
    gpio_set_direction(PIN_DHT11, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_DHT11, GPIO_PULLUP_ONLY);

    taskENTER_CRITICAL(&s_dht_mux);
    if (!dht11_wait_level(0, 200)) { taskEXIT_CRITICAL(&s_dht_mux); ESP_LOGW(TAG, "DHT fail: resp_low (idle=%d)", idle); return false; }
    if (!dht11_wait_level(1, 200)) { taskEXIT_CRITICAL(&s_dht_mux); ESP_LOGW(TAG, "DHT fail: resp_high (idle=%d)", idle); return false; }
    if (!dht11_wait_level(0, 200)) { taskEXIT_CRITICAL(&s_dht_mux); ESP_LOGW(TAG, "DHT fail: resp_start (idle=%d)", idle); return false; }

    for (int i = 0; i < 40; i++) {
        if (!dht11_wait_level(1, 150)) { taskEXIT_CRITICAL(&s_dht_mux); ESP_LOGW(TAG, "DHT fail: bit%d_hi", i); return false; }
        int64_t t0 = esp_timer_get_time();
        if (!dht11_wait_level(0, 150)) { taskEXIT_CRITICAL(&s_dht_mux); ESP_LOGW(TAG, "DHT fail: bit%d_lo", i); return false; }
        if ((esp_timer_get_time() - t0) > 45) {
            data[i / 8] |= (1 << (7 - (i % 8)));
        }
    }
    taskEXIT_CRITICAL(&s_dht_mux);

    uint8_t sum = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
    if (sum != data[4]) {
        ESP_LOGW(TAG, "DHT fail: cksum %02X %02X %02X %02X != %02X", data[0], data[1], data[2], data[3], data[4]);
        return false;
    }

    *hum_pct = data[0];
    *temp_c  = data[2];
    return true;
}

static bool dht11_read(int *temp_c, int *hum_pct) {
    if (s_boot_count <= 1) {
        gpio_set_level(PIN_LED, 1);
        vTaskDelay(pdMS_TO_TICKS(200));
        gpio_set_level(PIN_LED, 0);
        vTaskDelay(pdMS_TO_TICKS(1300));
    } else {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    for (int attempt = 1; attempt <= 2; attempt++) {
        if (dht11_read_once(temp_c, hum_pct)) return true;
        if (attempt == 1) vTaskDelay(pdMS_TO_TICKS(1200));
    }
    return false;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wifi_retries < 5) {
            s_wifi_retries++;
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_net_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_wifi_retries = 0;
        xEventGroupSetBits(s_net_events, WIFI_CONNECTED_BIT);
    }
}

static bool wifi_connect(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wcfg = {0};
    strncpy((char *)wcfg.sta.ssid, WIFI_SSID, sizeof(wcfg.sta.ssid));
    strncpy((char *)wcfg.sta.password, WIFI_PASSWORD, sizeof(wcfg.sta.password));
    wcfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        s_net_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

static void handle_cmd_json(const char *payload, int len) {
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (!root) return;

    cJSON *servo = cJSON_GetObjectItem(root, "servo_angle");
    if (cJSON_IsNumber(servo)) servo_set_angle(servo->valueint);

    cJSON *led = cJSON_GetObjectItem(root, "led");
    if (cJSON_IsBool(led)) gpio_set_level(PIN_LED, cJSON_IsTrue(led) ? 1 : 0);

    cJSON *buz = cJSON_GetObjectItem(root, "buzzer_ms");
    if (cJSON_IsNumber(buz) && buz->valueint > 0 && buz->valueint <= 2000) {
        buzzer_beep(buz->valueint);
    }
    cJSON_Delete(root);
}

static void handle_ota_json(const char *payload, int len) {
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (!root) return;

    cJSON *url = cJSON_GetObjectItem(root, "url");
    cJSON *ver = cJSON_GetObjectItem(root, "version");
    if (cJSON_IsString(url) && cJSON_IsString(ver) && strcmp(ver->valuestring, FW_VERSION) != 0) {
        strncpy(s_ota_url, url->valuestring, sizeof(s_ota_url) - 1);
        s_ota_url[sizeof(s_ota_url) - 1] = '\0';
        ESP_LOGW(TAG, "OTA demandee vers v%s (%s)", ver->valuestring, s_ota_url);
        xEventGroupSetBits(s_net_events, OTA_REQUESTED_BIT);
    }
    cJSON_Delete(root);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
    char topic_cmd[64], topic_ota[64];
    snprintf(topic_cmd, sizeof(topic_cmd), "vega/%s/cmd", DEVICE_ID);
    snprintf(topic_ota, sizeof(topic_ota), "vega/%s/ota", DEVICE_ID);

    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT mTLS connecte");
            esp_mqtt_client_subscribe(ev->client, topic_cmd, 1);
            esp_mqtt_client_subscribe(ev->client, topic_ota, 1);
            xEventGroupSetBits(s_net_events, MQTT_CONNECTED_BIT);
            break;
        case MQTT_EVENT_DATA:
            if (ev->topic_len == (int)strlen(topic_cmd) &&
                strncmp(ev->topic, topic_cmd, ev->topic_len) == 0) {
                handle_cmd_json(ev->data, ev->data_len);
            } else if (ev->topic_len == (int)strlen(topic_ota) &&
                       strncmp(ev->topic, topic_ota, ev->topic_len) == 0) {
                handle_ota_json(ev->data, ev->data_len);
            }
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "Erreur MQTT/TLS");
            break;
        default:
            break;
    }
}

static bool mqtt_start_mtls(void) {
    esp_mqtt_client_config_t cfg = {
        .broker = {
            .address.uri = MQTT_BROKER_URI,
            .verification.certificate = ca_crt_start,
        },
        .credentials = {
            .client_id = DEVICE_ID,
            .authentication = {
                .certificate = node_crt_start,
                .key = node_key_start,
            },
        },
    };
    s_mqtt_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt_client);

    EventBits_t bits = xEventGroupWaitBits(
        s_net_events, MQTT_CONNECTED_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    return (bits & MQTT_CONNECTED_BIT) != 0;
}

static void perform_signed_ota(const char *url) {
    ESP_LOGW(TAG, "Telechargement OTA securise : %s", url);
    esp_http_client_config_t http_cfg = {
        .url = url,
        .cert_pem = ca_crt_start,
        .timeout_ms = 15000,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };
    esp_err_t ret = esp_https_ota(&ota_cfg);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA verifiee (signature OK). Redemarrage...");
        buzzer_beep(150);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else {
        ESP_LOGE(TAG, "Echec OTA (%s) - firmware actuel conserve", esp_err_to_name(ret));
    }
}

static void go_to_deep_sleep(void) {
    ESP_LOGI(TAG, "Deep Sleep %d s (boot #%lu)", SLEEP_DURATION_SEC, (unsigned long)s_boot_count);
    if (s_mqtt_client) {
        esp_mqtt_client_disconnect(s_mqtt_client);
        esp_mqtt_client_stop(s_mqtt_client);
    }
    esp_wifi_stop();
    esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_DURATION_SEC * 1000000ULL);
    esp_deep_sleep_start();
}

void app_main(void) {
    s_boot_count++;
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    s_net_events = xEventGroupCreate();
    actuators_init();

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    bool pending_verify = (esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
                           ota_state == ESP_OTA_IMG_PENDING_VERIFY);

    int temp_c = 0, hum_pct = 0;
    bool dht_ok = dht11_read(&temp_c, &hum_pct);
    float dist_cm = hcsr04_read_cm();
    ESP_LOGI(TAG, "v%s | boot=%lu | DHT=%s (%dC/%d%%) | dist=%.1fcm",
             FW_VERSION, (unsigned long)s_boot_count,
             dht_ok ? "OK" : "ERR", temp_c, hum_pct, dist_cm);

    if (dist_cm > 0 && dist_cm < 15.0f) {
        gpio_set_level(PIN_LED, 1);
        buzzer_beep(120);
    }

    if (wifi_connect() && mqtt_start_mtls()) {
        if (pending_verify) {
            ESP_LOGI(TAG, "Self-test OK -> validation OTA (annulation rollback)");
            esp_ota_mark_app_valid_cancel_rollback();
        }

        char topic[64];
        snprintf(topic, sizeof(topic), "vega/%s/telemetry", DEVICE_ID);

        cJSON *doc = cJSON_CreateObject();
        cJSON_AddStringToObject(doc, "device_id", DEVICE_ID);
        cJSON_AddStringToObject(doc, "fw_version", FW_VERSION);
        cJSON_AddNumberToObject(doc, "boot_count", s_boot_count);
        cJSON_AddBoolToObject(doc, "dht_ok", dht_ok);
        cJSON_AddNumberToObject(doc, "temp_c", temp_c);
        cJSON_AddNumberToObject(doc, "humidity_pct", hum_pct);
        cJSON_AddNumberToObject(doc, "distance_cm", dist_cm);
        char *json = cJSON_PrintUnformatted(doc);
        cJSON_Delete(doc);

        esp_mqtt_client_publish(s_mqtt_client, topic, json, 0, 1, 0);
        free(json);

        EventBits_t bits = xEventGroupWaitBits(
            s_net_events, OTA_REQUESTED_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(CMD_WINDOW_MS));
        if (bits & OTA_REQUESTED_BIT) {
            perform_signed_ota(s_ota_url);
        }
    } else if (pending_verify) {
        ESP_LOGE(TAG, "Self-test KO apres OTA -> rollback automatique !");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }

    go_to_deep_sleep();
}

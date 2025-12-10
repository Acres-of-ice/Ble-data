#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_nimble_hci.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "sdkconfig.h"

#include "esp_spiffs.h"
#include <sys/unistd.h>
#include <sys/stat.h>
#include <dirent.h>


char *TAG = "BLE-Server";
uint8_t ble_addr_type;
static bool download_in_progress = false;
static FILE *download_file = NULL;
static uint16_t download_conn_handle = 0;
static uint16_t download_attr_handle = 0;   // char handle you use for notifications

#define CSV_CHUNK_SIZE  100   // adjust based on negotiated MTU

void ble_app_advertise(void);

extern uint16_t download_conn_handle;
uint16_t notify_attr_handle;   // characteristic handle with NOTIFY flag

void send_file_chunks(void)
{
    FILE *f = fopen("/spiffs/data.csv", "r");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open /spiffs/data.csv");
        return;
    }

    char buf[CSV_CHUNK_SIZE];
    size_t n;
    size_t total = 0;

    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        // 1) Print this chunk to serial
        printf("CSV chunk (%u bytes): %.*s\n", (unsigned)n, (int)n, buf);

        // 2) Send this chunk via BLE notify
        struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, n);
        int rc = ble_gattc_notify_custom(download_conn_handle,
                                         notify_attr_handle, om);
        if (rc != 0) {
            ESP_LOGE(TAG, "notify failed rc=%d", rc);
            break;
        }

        total += n;
        vTaskDelay(pdMS_TO_TICKS(20));  // small delay to avoid flooding
    }

    fclose(f);
    ESP_LOGI(TAG, "CSV download finished, total %u bytes", (unsigned)total);
}


void log_to_csv(const char *line)
{
    FILE *f = fopen("/spiffs/data.csv", "a");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open data.csv for append");
        return;
    }
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
}


// Write data to ESP32 defined as server

static int device_write(uint16_t conn_handle, uint16_t attr_handle,
                        struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    char cmd[32];
    int len = ctxt->om->om_len;
    if (len >= sizeof(cmd)) len = sizeof(cmd) - 1;
    memcpy(cmd, ctxt->om->om_data, len);
    cmd[len] = 0;

    if (strcmp(cmd, "DOWNLOAD") == 0) {
        download_conn_handle = conn_handle;

        if (notify_attr_handle == 0) {
            ESP_LOGE(TAG, "notify_attr_handle not set yet (do a READ or NOTIFY first)");
            return 0;
        }

        ESP_LOGI(TAG, "Starting CSV download");
        send_file_chunks();   // uses download_conn_handle + notify_attr_handle
        return 0;
    }

    // other commands...
    return 0;
}


// Read data from ESP32 defined as server

static int device_read(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    // Cache the value handle for later notifications
    notify_attr_handle = attr_handle;

    os_mbuf_append(ctxt->om, "Data from the server", strlen("Data from the server"));
    return 0;
}

// Array of pointers to other service definitions
// UUID - Universal Unique Identifier
static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180),
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = BLE_UUID16_DECLARE(0xFEF4),
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
              .access_cb = device_read },
            { .uuid = BLE_UUID16_DECLARE(0xDEAD),
              .flags = BLE_GATT_CHR_F_WRITE,
              .access_cb = device_write },
            { 0 }
        }
    },
    { 0 }
};


// BLE event handling
static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type)
    {
    // Advertise if connected
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI("GAP", "BLE GAP EVENT CONNECT %s", event->connect.status == 0 ? "OK!" : "FAILED!");
        if (event->connect.status != 0)
        {
            ble_app_advertise();
        }
        break;
    // Advertise again after completion of the event
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI("GAP", "BLE GAP EVENT DISCONNECTED");
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        ESP_LOGI("GAP", "BLE GAP EVENT");
        ble_app_advertise();
        break;
    default:
        break;
    }
    return 0;
}

// Define the BLE connection
void ble_app_advertise(void)
{
    // GAP - device name definition
    struct ble_hs_adv_fields fields;
    const char *device_name;
    memset(&fields, 0, sizeof(fields));
    device_name = ble_svc_gap_device_name(); // Read the BLE device name
    fields.name = (uint8_t *)device_name;
    fields.name_len = strlen(device_name);
    fields.name_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    // GAP - device connectivity definition
    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND; // connectable or non-connectable
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN; // discoverable or non-discoverable
    ble_gap_adv_start(ble_addr_type, NULL, BLE_HS_FOREVER, &adv_params, ble_gap_event, NULL);
}

// The application
void ble_app_on_sync(void)
{
    ble_hs_id_infer_auto(0, &ble_addr_type); // Determines the best address type automatically
    ble_app_advertise();                     // Define the BLE connection
}

// The infinite task
void host_task(void *param)
{
    nimble_port_run(); // This function will return only when nimble_port_stop() is executed
}

static void send_next_chunk(void)
{
    if (!download_in_progress || !download_file) return;

    static uint8_t buf[CSV_CHUNK_SIZE];
    size_t n = fread(buf, 1, CSV_CHUNK_SIZE, download_file);

    if (n > 0) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, n);
        int rc = ble_gattc_notify_custom(download_conn_handle,
                                         download_attr_handle, om);
        if (rc != 0) {
            ESP_LOGE(TAG, "notify failed rc=%d", rc);
        }
    }

    if (n < CSV_CHUNK_SIZE) {
        // EOF or error
        ESP_LOGI(TAG, "CSV download finished");
        fclose(download_file);
        download_file = NULL;
        download_in_progress = false;
    }
}

void csv_send_task(void *pv)
{
    while (1) {
        if (download_in_progress) {
            send_next_chunk();
            vTaskDelay(pdMS_TO_TICKS(50));  // throttle a bit
        } else {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
}



static void spiffs_init(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 5,
        .format_if_mount_failed = true,
    };
    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed (%s)", esp_err_to_name(ret));
        return;
    }

    // Always create/overwrite data.csv with the test line
    FILE *f = fopen("/spiffs/data.csv", "w");
    if (!f) {
        ESP_LOGE(TAG, "Failed to create /spiffs/data.csv");
        return;
    }
    fprintf(f, "AUTO AIR BLE DATA DWNLD CHECK\n");
    fclose(f);
}


static void list_spiffs_root(void)
{
    DIR *dir = opendir("/spiffs");
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open /spiffs");
        return;
    }
    struct dirent *ent;
    ESP_LOGI(TAG, "Listing /spiffs:");
    while ((ent = readdir(dir)) != NULL) {
        ESP_LOGI(TAG, "  %s", ent->d_name);
    }
    closedir(dir);
}


void app_main()
{
    nvs_flash_init();                          // 1 - Initialize NVS flash using
    // esp_nimble_hci_and_controller_init();      // 2 - Initialize ESP controller

    spiffs_init();
    list_spiffs_root();
    nimble_port_init();                        // 3 - Initialize the host stack
    ble_svc_gap_device_name_set("BLE-Server"); // 4 - Initialize NimBLE configuration - server name
    ble_svc_gap_init();                        // 4 - Initialize NimBLE configuration - gap service
    ble_svc_gatt_init();                       // 4 - Initialize NimBLE configuration - gatt service
    ble_gatts_count_cfg(gatt_svcs);            // 4 - Initialize NimBLE configuration - config gatt services
    ble_gatts_add_svcs(gatt_svcs);             // 4 - Initialize NimBLE configuration - queues gatt services.
    ble_hs_cfg.sync_cb = ble_app_on_sync;      // 5 - Initialize application
    nimble_port_freertos_init(host_task);      // 6 - Run the thread

    xTaskCreate(csv_send_task, "csv_send_task", 4096, NULL, 5, NULL);

}
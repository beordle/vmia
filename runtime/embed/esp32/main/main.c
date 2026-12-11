#include "worker/esp32_x86_64.h"
#include "host/esp32/memory.h"

#include "esp_eth.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static size_t esp32_uart_read(void *ctx, void *buf, size_t max_bytes) {
    (void)ctx;
    ssize_t n = read(STDIN_FILENO, buf, max_bytes);
    return n > 0 ? (size_t)n : 0;
}

#ifndef VMIA_COS_SNAPSHOT_URL
#ifdef CONFIG_VMIA_COS_SNAPSHOT_URL
#define VMIA_COS_SNAPSHOT_URL CONFIG_VMIA_COS_SNAPSHOT_URL
#else
#define VMIA_COS_SNAPSHOT_URL "http://10.0.2.2:18080/bucket/rosetta.snap"
#endif
#endif

#ifndef VMIA_COS_SNAPSHOT_PUT_URL
#ifdef CONFIG_VMIA_COS_SNAPSHOT_PUT_URL
#define VMIA_COS_SNAPSHOT_PUT_URL CONFIG_VMIA_COS_SNAPSHOT_PUT_URL
#else
#define VMIA_COS_SNAPSHOT_PUT_URL "http://10.0.2.2:18080/bucket/esp32_out.snap"
#endif
#endif

#ifndef VMIA_COS_SNAPSHOT_TRIGGER
#ifdef CONFIG_VMIA_COS_SNAPSHOT_TRIGGER
#define VMIA_COS_SNAPSHOT_TRIGGER CONFIG_VMIA_COS_SNAPSHOT_TRIGGER
#else
#define VMIA_COS_SNAPSHOT_TRIGGER "ESP32_MIGRATE_OUT"
#endif
#endif

#ifndef VMIA_WIFI_SSID
#ifdef CONFIG_VMIA_WIFI_SSID
#define VMIA_WIFI_SSID CONFIG_VMIA_WIFI_SSID
#else
#define VMIA_WIFI_SSID ""
#endif
#endif

#ifndef VMIA_WIFI_PASSWORD
#ifdef CONFIG_VMIA_WIFI_PASSWORD
#define VMIA_WIFI_PASSWORD CONFIG_VMIA_WIFI_PASSWORD
#else
#define VMIA_WIFI_PASSWORD ""
#endif
#endif

#ifndef VMIA_SNTP_ENABLE
#define VMIA_SNTP_ENABLE 1
#endif
#ifndef VMIA_SNTP_SERVER
#define VMIA_SNTP_SERVER "pool.ntp.org"
#endif

static EventGroupHandle_t net_events;
enum { NET_GOT_IP_BIT = 1 << 0 };

static void start_sntp_async(void) {
#if VMIA_SNTP_ENABLE
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(VMIA_SNTP_SERVER);
#if CONFIG_LWIP_DHCP_GET_NTP_SRV
    cfg.server_from_dhcp = true;
    cfg.index_of_first_server = 1;
#endif
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        printf("[vmia-esp32] sntp started async (%s)\n", VMIA_SNTP_SERVER);
        fflush(stdout);
    }
#endif
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)id;
    ip_event_got_ip_t *ev = data;
    printf("[vmia-esp32] net got IP: " IPSTR "\n", IP2STR(&ev->ip_info.ip));
    fflush(stdout);
    start_sntp_async();
    xEventGroupSetBits(net_events, NET_GOT_IP_BIT);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    }
}

static int start_wifi_sta(const char *ssid, const char *pass) {
    if (!ssid || !ssid[0]) return 0;
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (nvs_flash_erase() != ESP_OK || nvs_flash_init() != ESP_OK) return 0;
    } else if (ret != ESP_OK) {
        return 0;
    }
    net_events = xEventGroupCreate();
    if (esp_netif_init() != ESP_OK) return 0;
    if (esp_event_loop_create_default() != ESP_OK) return 0;
    if (!esp_netif_create_default_wifi_sta()) return 0;

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init_cfg) != ESP_OK) return 0;
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL);

    wifi_config_t wifi_cfg = {0};
    snprintf((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), "%s", ssid);
    if (pass && pass[0]) snprintf((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), "%s", pass);
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) return 0;
    if (esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK) return 0;
    if (esp_wifi_start() != ESP_OK) return 0;

    printf("[vmia-esp32] connecting Wi-Fi STA ssid=%s ...\n", ssid);
    fflush(stdout);
    EventBits_t bits = xEventGroupWaitBits(net_events, NET_GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(15000));
    return (bits & NET_GOT_IP_BIT) != 0;
}

static int start_network(void) {
    if (VMIA_WIFI_SSID[0] != '\0') return start_wifi_sta(VMIA_WIFI_SSID, VMIA_WIFI_PASSWORD);
#if CONFIG_ETH_USE_OPENETH
    net_events = xEventGroupCreate();
    if (esp_netif_init() != ESP_OK) return 0;
    if (esp_event_loop_create_default() != ESP_OK) return 0;
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&cfg);
    if (!eth_netif) return 0;

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_cfg);
    if (!mac || !phy) return 0;

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth_handle = NULL;
    if (esp_eth_driver_install(&eth_cfg, &eth_handle) != ESP_OK) return 0;
    if (esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth_handle)) != ESP_OK) return 0;
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL);
    if (esp_eth_start(eth_handle) != ESP_OK) return 0;

    EventBits_t bits = xEventGroupWaitBits(net_events, NET_GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(5000));
    return (bits & NET_GOT_IP_BIT) != 0;
#else
    return 0;
#endif
}

static void print_mem(const char *tag) {
    size_t sram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    printf("[vmia-esp32] %s: SRAM free=%u KiB, PSRAM free=%u / %u KiB (guest chunks=%u = %u KiB)\n",
           tag,
           (unsigned)(sram_free / 1024),
           (unsigned)(psram_free / 1024),
           (unsigned)(psram_total / 1024),
           (unsigned)esp32_memory_active_chunks(),
           (unsigned)(esp32_memory_active_chunks() * 4));
    fflush(stdout);
}

void app_main(void) {
    int in_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (in_flags >= 0) (void)fcntl(STDIN_FILENO, F_SETFL, in_flags | O_NONBLOCK);
    vmia_esp32_set_input(esp32_uart_read, NULL);
    printf("\n=== VMIA on ESP32-S3 (8 MiB PSRAM + Flash XIP ELFROOT3) ===\n");
    print_mem("boot");

    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "rootfs");
    if (!part) {
        printf("[vmia-esp32] ERROR: rootfs partition not found\n");
        return;
    }

    const void *rootfs = NULL;
    esp_partition_mmap_handle_t handle = 0;
    esp_err_t err = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &rootfs, &handle);
    if (err != ESP_OK || !rootfs) {
        printf("[vmia-esp32] ERROR: esp_partition_mmap failed (%d)\n", (int)err);
        return;
    }
    printf("[vmia-esp32] rootfs mapped via Flash XIP at %p (%u KiB)\n", rootfs, (unsigned)(part->size / 1024));
    fflush(stdout);

    int has_net = start_network();
    int64_t t0 = esp_timer_get_time();
    int status = 125;

    if (has_net && VMIA_COS_SNAPSHOT_PUT_URL[0] && VMIA_COS_SNAPSHOT_TRIGGER[0]) {
        vmia_esp32_set_snapshot_out(VMIA_COS_SNAPSHOT_PUT_URL, VMIA_COS_SNAPSHOT_TRIGGER);
    }

    if (has_net) {
        printf("[vmia-esp32] trying COS lazy restore from %s\n", VMIA_COS_SNAPSHOT_URL);
        fflush(stdout);
        status = vmia_esp32_restore_url(rootfs, part->size, VMIA_COS_SNAPSHOT_URL, 1);
    }

    if (!has_net || status == 125) {
        printf("[vmia-esp32] running local Alpine busybox\n");
        fflush(stdout);
        const char *argv[] = {
            "/bin/busybox",
            "sh",
            "-c",
            "echo '--- ALPINE LINUX x86-64 RUNNING ON ESP32-S3 ---'; "
            "echo -n 'alpine-release: '; cat /etc/alpine-release; "
            "echo -n 'uname: '; uname -a; "
            "echo -n 'date: '; date -u; "
            "echo -n 'root entries: '; ls / | wc -l; "
            "echo -n 'net(http://example.com): '; "
            "wget -T 8 -S -O - http://example.com/ 2>&1 | head -n 6; "
            "echo -n 'net(http://1.1.1.1): '; "
            "wget -T 8 -S -O /dev/null http://1.1.1.1/ 2>&1 | head -n 6; "
            "i=1; sum=0; while [ $i -le 10 ]; do sum=$((sum + i)); i=$((i + 1)); done; "
            "echo \"sum(1..10)=$sum\"; "
            "echo 'VMIA_ESP32_S3_PASS'",
            NULL,
        };
        t0 = esp_timer_get_time();
        status = vmia_esp32_run(rootfs, part->size, 4, argv);
    }

    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
    print_mem("done");
    printf("[vmia-esp32] guest exited with status=%d in %lld ms\n", status, (long long)dt_ms);
    fflush(stdout);
    esp_partition_munmap(handle);
}

#include "rg_system.h"
#include "gui.h"

#ifdef RG_ENABLE_NETWORKING

#include <esp_http_server.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include <cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "webui.h"

#define SETTING_WIFI_ENABLE "Enable"
#define SETTING_WIFI_SLOT   "Slot"

#define WIFI_SLOT_ACCESS_POINT 99
#define MAX_NETWORKS           5
#define MAX_LIST_ENTRIES       300

extern const uint8_t webui_html_start[] asm("_binary_webui_html_start");
extern const uint8_t webui_html_end[] asm("_binary_webui_html_end");

static httpd_handle_t server;
static SemaphoreHandle_t web_mutex;
static SemaphoreHandle_t settings_mutex;

static bool web_lock(void)
{
    if (web_mutex && xSemaphoreTake(web_mutex, pdMS_TO_TICKS(2000)) != pdTRUE)
        return false;
    gui.http_lock = true;
    return true;
}

static void web_unlock(void)
{
    gui.http_lock = false;
    if (web_mutex)
        xSemaphoreGive(web_mutex);
}

/* Protects the cJSON settings tree, which is also read by the GUI task. */
static bool settings_lock(void)
{
    return !settings_mutex || xSemaphoreTake(settings_mutex, pdMS_TO_TICKS(1000)) == pdTRUE;
}

static void settings_unlock(void)
{
    if (settings_mutex)
        xSemaphoreGive(settings_mutex);
}

static void copy_string(char *dest, size_t dest_len, const char *src)
{
    if (!dest || dest_len == 0)
        return;
    if (!src)
        src = "";
    size_t len = strlen(src);
    if (len >= dest_len)
        len = dest_len - 1;
    memcpy(dest, src, len);
    dest[len] = '\0';
}

static void url_decode(const char *in, char *out, size_t out_len)
{
    size_t pos = 0;
    if (!out_len)
        return;
    for (const char *p = in; *p && pos + 1 < out_len; ++p)
    {
        if (*p == '%' && p[1] && p[2])
        {
            char hex[3] = {p[1], p[2], 0};
            out[pos++] = (char)strtol(hex, NULL, 16);
            p += 2;
        }
        else if (*p == '+')
        {
            out[pos++] = ' ';
        }
        else
        {
            out[pos++] = *p;
        }
    }
    out[pos] = '\0';
}

static bool query_value(httpd_req_t *req, const char *key, char *out, size_t out_len)
{
    char query[512];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK)
        return false;
    return httpd_query_key_value(query, key, out, out_len) == ESP_OK;
}

/* Turn a request-relative path into the display form (always starting with '/'). */
static void relative_path(const char *in, char *out, size_t out_len)
{
    if (!in || !in[0])
        snprintf(out, out_len, "/");
    else if (in[0] == '/')
        snprintf(out, out_len, "%s", in);
    else
        snprintf(out, out_len, "/%s", in);

    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/')
        out[--len] = '\0';
}

/* Map a web path to an absolute SD path, rejecting any ".." component. */
static bool path_normalize(const char *rel, char *out, size_t out_len)
{
    if (!rg_storage_ready() || !out || !out_len)
        return false;

    int len = snprintf(out, out_len, "%s", RG_STORAGE_ROOT);
    if (len < 0 || (size_t)len >= out_len)
        return false;

    size_t pos = (size_t)len;
    const char *p = rel ? rel : "/";

    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;

        const char *end = p;
        while (*end && *end != '/')
            end++;

        size_t seg = (size_t)(end - p);
        if (seg == 2 && p[0] == '.' && p[1] == '.')
            return false;
        if (seg == 1 && p[0] == '.')
        {
            p = end;
            continue;
        }
        if (pos + 1 + seg >= out_len)
            return false;

        out[pos++] = '/';
        memcpy(out + pos, p, seg);
        pos += seg;
        out[pos] = '\0';
        p = end;
    }

    return true;
}

static bool valid_name(const char *name)
{
    if (!name || !name[0] || strlen(name) > 128)
        return false;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    for (const char *p = name; *p; ++p)
    {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            return false;
    }
    return true;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    cJSON_free(text);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message ? message : "error");
    httpd_resp_set_status(req, status);
    return send_json(req, root);
}

static const char *wifi_state_name(int state)
{
    switch (state)
    {
    case RG_NETWORK_DISABLED: return "disabled";
    case RG_NETWORK_DISCONNECTED: return "disconnected";
    case RG_NETWORK_CONNECTING: return "connecting";
    case RG_NETWORK_CONNECTED: return "connected";
    default: return "unknown";
    }
}

/* -------------------------------------------------------------------------- */
/* Network                                                                    */
/* -------------------------------------------------------------------------- */

static bool config_save_allowed(void)
{
    /* WiFi profiles are stored in retro-go's JSON config on the SD card. */
    return rg_storage_ready();
}

static cJSON *wifi_config_to_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(root, "wifi_list");

    bool settings_locked = settings_lock();

    for (int slot = 0; slot < MAX_NETWORKS; ++slot)
    {
        rg_wifi_config_t config = {0};
        if (rg_network_wifi_read_config(slot, &config) && !config.ap_mode)
        {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "ssid", config.ssid);
            cJSON_AddStringToObject(item, "pass", config.password);
            cJSON_AddNumberToObject(item, "slot", slot);
            cJSON_AddItemToArray(list, item);
        }
    }

    rg_wifi_config_t ap = {0};
    bool has_ap = rg_network_wifi_read_config(WIFI_SLOT_ACCESS_POINT, &ap) && ap.ap_mode;

    cJSON_AddStringToObject(root, "ap_ssid", (has_ap && ap.ssid[0]) ? ap.ssid : "retro-go");
    cJSON_AddStringToObject(root, "ap_pass", has_ap ? ap.password : "retro-go");

    bool enabled = rg_settings_get_boolean(NS_WIFI, SETTING_WIFI_ENABLE, false);
    int slot = (int)rg_settings_get_number(NS_WIFI, SETTING_WIFI_SLOT, 0);
    rg_network_t info = rg_network_get_info();
    bool running_ap = (info.state == RG_NETWORK_CONNECTED) && rg_network_wifi_is_ap_mode();
    bool ap_only = (slot == WIFI_SLOT_ACCESS_POINT) || running_ap;

    if (settings_locked)
        settings_unlock();

    cJSON_AddBoolToObject(root, "ap_only", ap_only);
    cJSON_AddBoolToObject(root, "enabled", enabled);
    cJSON_AddNumberToObject(root, "slot", slot);
    cJSON_AddStringToObject(root, "device", RG_TARGET_NAME);
    cJSON_AddStringToObject(root, "ip", info.ip_addr);

    return root;
}

static esp_err_t config_get(httpd_req_t *req)
{
    return send_json(req, wifi_config_to_json());
}

static esp_err_t config_post(httpd_req_t *req)
{
    if (!config_save_allowed())
        return send_error(req, "409 Conflict", "SD 卡未就绪，无法保存配置");

    size_t total = req->content_len;
    if (total == 0)
        return send_error(req, "400 Bad Request", "请求内容为空");
    if (total > 4096)
        return send_error(req, "413 Payload Too Large", "请求内容过大");

    char *body = malloc(total + 1);
    if (!body)
        return send_error(req, "500 Internal Server Error", "内存不足");

    size_t received = 0;
    int timeouts = 0;
    while (received < total)
    {
        int ret = httpd_req_recv(req, body + received, total - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (++timeouts > 10)
                break;
            continue;
        }
        if (ret <= 0)
            break;
        timeouts = 0;
        received += (size_t)ret;
    }
    body[received] = '\0';

    if (received != total)
    {
        free(body);
        return send_error(req, "400 Bad Request", "请求内容读取失败");
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root)
        return send_error(req, "400 Bad Request", "JSON 解析失败");

    char ssids[MAX_NETWORKS][33];
    char passwords[MAX_NETWORKS][65];
    int count = 0;
    bool invalid = false;

    cJSON *list = cJSON_GetObjectItem(root, "wifi_list");
    if (cJSON_IsArray(list))
    {
        int list_count = cJSON_GetArraySize(list);
        for (int i = 0; i < list_count; ++i)
        {
            cJSON *item = cJSON_GetArrayItem(list, i);
            const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(item, "ssid"));
            const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(item, "pass"));

            if (!ssid || !ssid[0])
                continue;
            if (strlen(ssid) > 32 || (pass && strlen(pass) > 64) || count >= MAX_NETWORKS)
            {
                invalid = true;
                break;
            }
            copy_string(ssids[count], sizeof(ssids[count]), ssid);
            copy_string(passwords[count], sizeof(passwords[count]), pass ? pass : "");
            count++;
        }
    }

    const char *ap_ssid_json = cJSON_GetStringValue(cJSON_GetObjectItem(root, "ap_ssid"));
    const char *ap_pass_json = cJSON_GetStringValue(cJSON_GetObjectItem(root, "ap_pass"));
    bool ap_only = cJSON_IsTrue(cJSON_GetObjectItem(root, "ap_only"));

    char ap_ssid[33];
    char ap_pass[65];
    bool ap_too_long = (ap_ssid_json && strlen(ap_ssid_json) > 32) ||
                       (ap_pass_json && strlen(ap_pass_json) > 64);
    copy_string(ap_ssid, sizeof(ap_ssid), (ap_ssid_json && ap_ssid_json[0]) ? ap_ssid_json : "retro-go");
    copy_string(ap_pass, sizeof(ap_pass), ap_pass_json ? ap_pass_json : "");

    size_t ap_pass_len = strlen(ap_pass);

    if (invalid)
    {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "Wi-Fi 信息过长或超过 5 个网络");
    }
    if (ap_too_long)
    {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "热点名称或密码过长");
    }
    if (ap_pass_len > 0 && ap_pass_len < 8)
    {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "热点密码需为 8-64 位，或留空表示开放热点");
    }
    if (!ap_only && count == 0)
    {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "请至少填写一个 Wi-Fi");
    }

    cJSON_Delete(root);

    if (!web_lock())
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");
    if (!settings_lock())
    {
        web_unlock();
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");
    }

    for (int slot = 0; slot < MAX_NETWORKS; ++slot)
    {
        if (slot < count)
        {
            rg_wifi_config_t config = {0};
            copy_string(config.ssid, sizeof(config.ssid), ssids[slot]);
            copy_string(config.password, sizeof(config.password), passwords[slot]);
            config.channel = 0;
            config.ap_mode = false;
            rg_network_wifi_write_config(slot, &config);
        }
        else
        {
            rg_network_wifi_delete_config(slot);
        }
    }

    rg_wifi_config_t ap = {0};
    copy_string(ap.ssid, sizeof(ap.ssid), ap_ssid);
    copy_string(ap.password, sizeof(ap.password), ap_pass);
    ap.channel = 6;
    ap.ap_mode = true;
    rg_network_wifi_write_config(WIFI_SLOT_ACCESS_POINT, &ap);

    rg_settings_set_boolean(NS_WIFI, SETTING_WIFI_ENABLE, true);
    rg_settings_set_number(NS_WIFI, SETTING_WIFI_SLOT, ap_only ? WIFI_SLOT_ACCESS_POINT : 0);
    rg_settings_commit();

    settings_unlock();
    web_unlock();

    cJSON *response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "ok", true);
    cJSON_AddBoolToObject(response, "reboot", true);
    cJSON_AddItemToObject(response, "config", wifi_config_to_json());
    return send_json(req, response);
}

static int rssi_compare(const void *a, const void *b)
{
    const wifi_ap_record_t *ra = a;
    const wifi_ap_record_t *rb = b;
    return rb->rssi - ra->rssi;
}

static const char *auth_mode_name(wifi_auth_mode_t mode)
{
    switch (mode)
    {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    default: return "WPA";
    }
}

static esp_err_t scan_get(httpd_req_t *req)
{
    rg_network_t info = rg_network_get_info();

    if (info.state == RG_NETWORK_DISABLED)
        return send_error(req, "409 Conflict", "Wi-Fi 未启用，请先在设备上开启 Wi-Fi");
    if (rg_network_wifi_is_ap_mode())
        return send_error(req, "409 Conflict", "热点模式下无法扫描，请先切换到路由器模式");

    wifi_scan_config_t scan = {0};
    scan.show_hidden = false;

    esp_err_t err = esp_wifi_scan_start(&scan, true);
    if (err != ESP_OK)
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));

    uint16_t num = 16;
    wifi_ap_record_t records[16];
    if (esp_wifi_scan_get_ap_records(&num, records) != ESP_OK)
        num = 0;

    /* Collapse multiple BSSIDs of the same SSID, keeping the strongest one. */
    wifi_ap_record_t best[16];
    uint16_t best_count = 0;
    for (uint16_t i = 0; i < num; ++i)
    {
        if (!records[i].ssid[0])
            continue;
        int found = -1;
        for (uint16_t j = 0; j < best_count; ++j)
        {
            if (!strcmp((const char *)best[j].ssid, (const char *)records[i].ssid))
            {
                found = j;
                break;
            }
        }
        if (found >= 0)
        {
            if (records[i].rssi > best[found].rssi)
                best[found] = records[i];
        }
        else if (best_count < 16)
        {
            best[best_count++] = records[i];
        }
    }

    qsort(best, best_count, sizeof(best[0]), rssi_compare);

    cJSON *array = cJSON_CreateArray();
    for (uint16_t i = 0; i < best_count; ++i)
    {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", (const char *)best[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", best[i].rssi);
        cJSON_AddNumberToObject(item, "channel", best[i].primary);
        cJSON_AddStringToObject(item, "auth", auth_mode_name(best[i].authmode));
        cJSON_AddItemToArray(array, item);
    }

    return send_json(req, array);
}

static esp_err_t status_get(httpd_req_t *req)
{
    rg_network_t info = rg_network_get_info();
    rg_battery_t battery = rg_input_read_battery();
    rg_stats_t stats = rg_system_get_stats();
    const rg_app_t *app = rg_system_get_app();
    bool sdcard = rg_storage_ready();

    bool wifi_enabled = false;
    if (settings_lock())
    {
        wifi_enabled = rg_settings_get_boolean(NS_WIFI, SETTING_WIFI_ENABLE, false);
        settings_unlock();
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", RG_TARGET_NAME);
    cJSON_AddStringToObject(root, "fw", app ? app->version : "");
    cJSON_AddStringToObject(root, "build", app ? app->buildInfo : "");
    cJSON_AddStringToObject(root, "ip", info.ip_addr);
    cJSON_AddStringToObject(root, "wifi_state", wifi_state_name(info.state));
    cJSON_AddStringToObject(root, "wifi_ssid", info.name);
    cJSON_AddBoolToObject(root, "wifi_enabled", wifi_enabled);
    cJSON_AddBoolToObject(root, "ap_mode",
                          info.state == RG_NETWORK_CONNECTED && rg_network_wifi_is_ap_mode());
    cJSON_AddNumberToObject(root, "rssi", info.rssi);
    cJSON_AddNumberToObject(root, "channel", info.channel);
    cJSON_AddBoolToObject(root, "sdcard", sdcard);
    cJSON_AddNumberToObject(root, "battery", (double)(int)(battery.level + 0.5f));
    cJSON_AddNumberToObject(root, "battery_volts", battery.volts);
    cJSON_AddBoolToObject(root, "charging", battery.charging);
    cJSON_AddBoolToObject(root, "battery_present", battery.present);
    cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "uptime", stats.uptime);
    return send_json(req, root);
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    rg_system_restart();
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    esp_err_t err = send_json(req, root);
    xTaskCreate(reboot_task, "web_reboot", 2048, NULL, 3, NULL);
    return err;
}

/* -------------------------------------------------------------------------- */
/* File manager                                                               */
/* -------------------------------------------------------------------------- */

typedef struct
{
    cJSON *array;
    int count;
    bool truncated;
} list_context_t;

static int list_callback(const rg_scandir_t *entry, void *arg)
{
    list_context_t *ctx = (list_context_t *)arg;

    if (ctx->count >= MAX_LIST_ENTRIES)
    {
        ctx->truncated = true;
        return RG_SCANDIR_STOP;
    }

    cJSON *item = cJSON_CreateObject();
    if (!item)
        return RG_SCANDIR_STOP;

    cJSON_AddStringToObject(item, "name", entry->basename ? entry->basename : "");
    cJSON_AddBoolToObject(item, "dir", entry->is_dir);
    cJSON_AddNumberToObject(item, "size", (double)entry->size);
    cJSON_AddNumberToObject(item, "mtime", (double)entry->mtime);
    cJSON_AddItemToArray(ctx->array, item);
    ctx->count++;

    return RG_SCANDIR_CONTINUE;
}

static const char *mime_type(const char *path)
{
    const char *ext = rg_extension(path);

    if (!ext)
        return "application/octet-stream";
    if (!strcasecmp(ext, "html") || !strcasecmp(ext, "htm"))
        return "text/html; charset=utf-8";
    if (!strcasecmp(ext, "css"))
        return "text/css; charset=utf-8";
    if (!strcasecmp(ext, "js"))
        return "application/javascript; charset=utf-8";
    if (!strcasecmp(ext, "json"))
        return "application/json; charset=utf-8";
    if (!strcasecmp(ext, "txt") || !strcasecmp(ext, "log"))
        return "text/plain; charset=utf-8";
    if (!strcasecmp(ext, "png"))
        return "image/png";
    if (!strcasecmp(ext, "jpg") || !strcasecmp(ext, "jpeg"))
        return "image/jpeg";
    if (!strcasecmp(ext, "gif"))
        return "image/gif";
    if (!strcasecmp(ext, "svg"))
        return "image/svg+xml";
    if (!strcasecmp(ext, "ico"))
        return "image/x-icon";

    return "application/octet-stream";
}

static esp_err_t files_get(httpd_req_t *req)
{
    char raw[384] = "/", decoded[256], path[256];
    char full[RG_PATH_MAX + 1];

    query_value(req, "path", raw, sizeof(raw));
    url_decode(raw, decoded, sizeof(decoded));
    relative_path(decoded, path, sizeof(path));

    if (!path_normalize(path, full, sizeof(full)))
        return send_error(req, "400 Bad Request", "路径无效或 SD 卡未就绪");

    cJSON *root = cJSON_CreateObject();
    if (!root)
        return send_error(req, "500 Internal Server Error", "内存不足");

    list_context_t ctx = {0};
    ctx.array = cJSON_AddArrayToObject(root, "files");
    if (!ctx.array)
    {
        cJSON_Delete(root);
        return send_error(req, "500 Internal Server Error", "内存不足");
    }

    if (!web_lock())
    {
        cJSON_Delete(root);
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");
    }
    bool ok = rg_storage_scandir(full, list_callback, &ctx, RG_SCANDIR_SORT | RG_SCANDIR_STAT);
    web_unlock();

    if (!ok)
    {
        cJSON_Delete(root);
        return send_error(req, "404 Not Found", "无法读取目录");
    }

    cJSON_AddStringToObject(root, "path", path);
    cJSON_AddBoolToObject(root, "truncated", ctx.truncated);
    return send_json(req, root);
}

static esp_err_t files_download(httpd_req_t *req)
{
    char raw[384] = "/", decoded[256], path[256];
    char full[RG_PATH_MAX + 1];

    query_value(req, "path", raw, sizeof(raw));
    url_decode(raw, decoded, sizeof(decoded));
    relative_path(decoded, path, sizeof(path));

    if (!path_normalize(path, full, sizeof(full)))
        return send_error(req, "400 Bad Request", "路径无效或 SD 卡未就绪");

    if (!web_lock())
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");

    rg_stat_t file_stat = rg_storage_stat(full);
    if (!file_stat.exists || file_stat.is_dir)
    {
        web_unlock();
        return send_error(req, "404 Not Found", "文件不存在");
    }

    FILE *fp = fopen(full, "rb");
    if (!fp)
    {
        web_unlock();
        return send_error(req, "500 Internal Server Error", "无法打开文件");
    }

    const char *base = rg_basename(full);
    char filename[160];
    copy_string(filename, sizeof(filename), base ? base : "download");
    for (char *p = filename; *p; ++p)
    {
        if (*p == '"' || *p == '\\' || (unsigned char)*p < 32)
            *p = '_';
    }

    char disposition[220];
    snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", filename);
    httpd_resp_set_type(req, mime_type(full));
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);

    char buffer[4096];
    size_t len;
    esp_err_t err = ESP_OK;
    while ((len = fread(buffer, 1, sizeof(buffer), fp)) > 0)
    {
        err = httpd_resp_send_chunk(req, buffer, len);
        if (err != ESP_OK)
            break;
        rg_task_yield();
    }

    fclose(fp);
    web_unlock();

    if (err == ESP_OK)
        err = httpd_resp_send_chunk(req, NULL, 0);

    return err;
}

static esp_err_t files_upload(httpd_req_t *req)
{
    char raw_path[384] = "/", raw_name[192];
    char decoded_path[256], path[256], name[128];
    char dir[RG_PATH_MAX + 1], full[RG_PATH_MAX + 1];

    if (!query_value(req, "name", raw_name, sizeof(raw_name)))
        return send_error(req, "400 Bad Request", "缺少文件名");

    query_value(req, "path", raw_path, sizeof(raw_path));
    url_decode(raw_path, decoded_path, sizeof(decoded_path));
    relative_path(decoded_path, path, sizeof(path));
    url_decode(raw_name, name, sizeof(name));

    if (!valid_name(name))
        return send_error(req, "400 Bad Request", "文件名无效");
    if (!path_normalize(path, dir, sizeof(dir)))
        return send_error(req, "400 Bad Request", "路径无效或 SD 卡未就绪");
    if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full))
        return send_error(req, "400 Bad Request", "路径过长");

    size_t total = req->content_len;
    if (total == 0)
        return send_error(req, "400 Bad Request", "文件内容为空");

    if (!web_lock())
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");

    rg_task_delay(50);

    int64_t free_space = rg_storage_get_free_space(dir);
    if (free_space >= 0 && (int64_t)total > free_space)
    {
        web_unlock();
        return send_error(req, "507 Insufficient Storage", "SD 卡空间不足");
    }

    FILE *fp = fopen(full, "wb");
    if (!fp)
    {
        web_unlock();
        return send_error(req, "500 Internal Server Error", "无法创建文件");
    }

    char buffer[4096];
    size_t received = 0;
    int timeouts = 0;
    bool write_error = false;

    while (received < total)
    {
        size_t want = total - received;
        if (want > sizeof(buffer))
            want = sizeof(buffer);

        int ret = httpd_req_recv(req, buffer, want);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (++timeouts > 20)
            {
                write_error = true;
                break;
            }
            continue;
        }
        if (ret <= 0)
        {
            write_error = true;
            break;
        }
        timeouts = 0;

        if (fwrite(buffer, 1, (size_t)ret, fp) != (size_t)ret)
        {
            write_error = true;
            break;
        }
        received += (size_t)ret;
        rg_task_yield();
    }

    fclose(fp);

    if (write_error || received != total)
        remove(full);
    else
        rg_storage_commit();

    web_unlock();

    if (write_error || received != total)
        return send_error(req, "500 Internal Server Error", "文件写入失败");

    cJSON *response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "ok", true);
    cJSON_AddNumberToObject(response, "size", (double)received);
    return send_json(req, response);
}

static esp_err_t files_mkdir(httpd_req_t *req)
{
    char raw_path[384] = "/", raw_name[192];
    char decoded_path[256], path[256], name[128];
    char dir[RG_PATH_MAX + 1], full[RG_PATH_MAX + 1];

    if (!query_value(req, "name", raw_name, sizeof(raw_name)))
        return send_error(req, "400 Bad Request", "缺少文件夹名称");

    query_value(req, "path", raw_path, sizeof(raw_path));
    url_decode(raw_path, decoded_path, sizeof(decoded_path));
    relative_path(decoded_path, path, sizeof(path));
    url_decode(raw_name, name, sizeof(name));

    if (!valid_name(name))
        return send_error(req, "400 Bad Request", "文件夹名称无效");
    if (!path_normalize(path, dir, sizeof(dir)))
        return send_error(req, "400 Bad Request", "路径无效或 SD 卡未就绪");
    if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full))
        return send_error(req, "400 Bad Request", "路径过长");

    if (!web_lock())
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");

    bool ok = rg_storage_mkdir(full);
    if (ok)
        rg_storage_commit();
    web_unlock();

    if (!ok)
        return send_error(req, "500 Internal Server Error", "创建文件夹失败");

    cJSON *response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "ok", true);
    return send_json(req, response);
}

static esp_err_t files_delete(httpd_req_t *req)
{
    char raw[384] = "/", decoded[256], path[256];
    char full[RG_PATH_MAX + 1];

    query_value(req, "path", raw, sizeof(raw));
    url_decode(raw, decoded, sizeof(decoded));
    relative_path(decoded, path, sizeof(path));

    if (!strcmp(path, "/"))
        return send_error(req, "400 Bad Request", "不能删除根目录");
    if (!path_normalize(path, full, sizeof(full)))
        return send_error(req, "400 Bad Request", "路径无效或 SD 卡未就绪");

    if (!web_lock())
        return send_error(req, "503 Service Unavailable", "设备正忙，请稍后重试");

    bool ok = rg_storage_delete(full);
    if (ok)
        rg_storage_commit();
    web_unlock();

    if (!ok)
        return send_error(req, "500 Internal Server Error", "删除失败（目录可能非空）");

    cJSON *response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "ok", true);
    return send_json(req, response);
}

/* -------------------------------------------------------------------------- */
/* Server                                                                     */
/* -------------------------------------------------------------------------- */

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)webui_html_start, webui_html_end - webui_html_start);
}

void webui_stop(void)
{
    if (!server) // Already stopped
        return;

    httpd_stop(server);
    server = NULL;
}

void webui_start(void)
{
    if (server) // Already started
        return;

    if (!web_mutex)
        web_mutex = xSemaphoreCreateMutex();
    if (!settings_mutex)
        settings_mutex = xSemaphoreCreateMutex();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 10240;
    config.max_uri_handlers = 16;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 20;
    config.send_wait_timeout = 20;

    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK)
    {
        RG_LOGE("Failed to start webserver: 0x%03X", err);
        server = NULL;
        return;
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/config", .method = HTTP_GET, .handler = config_get},
        {.uri = "/api/config", .method = HTTP_POST, .handler = config_post},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post},
        {.uri = "/api/files", .method = HTTP_GET, .handler = files_get},
        {.uri = "/api/files/download", .method = HTTP_GET, .handler = files_download},
        {.uri = "/api/files/upload", .method = HTTP_POST, .handler = files_upload},
        {.uri = "/api/files/mkdir", .method = HTTP_POST, .handler = files_mkdir},
        {.uri = "/api/files/delete", .method = HTTP_POST, .handler = files_delete},
    };

    for (size_t i = 0; i < RG_COUNT(uris); ++i)
        httpd_register_uri_handler(server, &uris[i]);

    RG_LOGI("Web server started");
}

#endif

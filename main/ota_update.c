/*
 * OTA 固件升级
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "yos_sys.h"

#define OTA_RECV_BUF_SIZE 4096

// OTA 固件升级：POST 裸固件(.bin)到 /api/update，写入 ota 分区成功后自动重启生效
int32_t ota_update_handler(void* req_)
{
    httpd_req_t* req = (httpd_req_t*)req_;
    if (req->method != HTTP_POST) {
        httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "POST firmware binary only");
        return ESP_OK;
    }
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty firmware");
        return ESP_OK;
    }

    const esp_partition_t* update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        // 分区表中没有 ota 分区时无法升级
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no ota partition");
        return ESP_OK;
    }

    esp_ota_handle_t ota_handle = 0;
    if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
        return ESP_OK;
    }

    // 固件有 MB 级，不能用 yos_httpd_req_recv_body 一次性接收，必须分块流式写入 flash
    uint8_t* buf = (uint8_t*)malloc(OTA_RECV_BUF_SIZE);
    if (buf == NULL) {
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }

    size_t remaining = req->content_len;
    bool first_chunk = true;
    const char* err_msg = NULL;
    while (remaining > 0) {
        size_t want = (remaining < OTA_RECV_BUF_SIZE) ? remaining : OTA_RECV_BUF_SIZE;
        int recv_len = httpd_req_recv(req, (char*)buf, want);
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (recv_len <= 0) { // 对端提前断开或 socket 错误
            err_msg = "recv failed";
            break;
        }
        if (first_chunk) {
            first_chunk = false;
            // 固件镜像首字节为 0xE9(ESP_IMAGE_HEADER_MAGIC)，过滤掉错误页等无效内容
            if (buf[0] != 0xE9) {
                err_msg = "invalid firmware image";
                break;
            }
        }
        if (esp_ota_write(ota_handle, buf, recv_len) != ESP_OK) {
            err_msg = "ota write failed";
            break;
        }
        remaining -= (size_t)recv_len;
    }
    free(buf);

    if (err_msg != NULL) {
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, err_msg);
        return ESP_OK;
    }
    if (esp_ota_end(ota_handle) != ESP_OK ||
        esp_ota_set_boot_partition(update_partition) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota verify failed");
        return ESP_OK;
    }

    printf("ota success, %u bytes written to %s\n", req->content_len, update_partition->label);
    httpd_resp_sendstr(req, "OK, rebooting");
    vTaskDelay(pdMS_TO_TICKS(500)); // 等响应发出去再重启
    yos_sys_restart();
    return ESP_OK;
}

#include "sd_csv_logger.h"
#include "ff.h"
#include "telemetry_uart.h"
#include "usbd_cdc_if.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

static FATFS s_fatfs;
static FIL s_logfile;
static bool s_is_logging = false;
static uint32_t s_record_count = 0;
static char s_current_filename[16] = {0};

bool SD_CSV_Logger_Init(void)
{
    // Try mounting the SD card (drive "0:")
    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res == FR_OK) {
        // Unmount until next session
        f_mount(NULL, "", 0);
        return true;
    }
    return false;
}

bool SD_CSV_Logger_Start(char *out_filename, size_t filename_size, uint16_t *out_log_num)
{
    if (s_is_logging) {
        return false;
    }

    // 1. Mount FAT32 filesystem
    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res != FR_OK) {
        return false;
    }

    // 2. Find next available LOGxxxx.CSV and create it atomically
    uint16_t log_num = 1;
    char fname[16];
    res = FR_EXIST;

    while (log_num < 10000) {
        snprintf(fname, sizeof(fname), "LOG%04u.CSV", log_num);
        res = f_open(&s_logfile, fname, FA_CREATE_NEW | FA_WRITE);
        if (res == FR_OK) {
            // Successfully created new incremental file and opened for writing
            break;
        } else if (res == FR_EXIST) {
            // File already exists, advance to next number
            log_num++;
        } else {
            // Filesystem or disk I/O error
            f_mount(NULL, "", 0);
            return false;
        }
    }

    if (log_num >= 10000) {
        // Rolled over 9999 files
        f_mount(NULL, "", 0);
        return false;
    }

    strncpy(s_current_filename, fname, sizeof(s_current_filename) - 1);
    s_current_filename[sizeof(s_current_filename) - 1] = '\0';

    // 4. Write CSV header line: IMU + Mag + Baro + Kobuki AGV SE(2) Pose + 5x AP (FTM/RSSI/RTT)
    const char *header =
        "timestamp_ms,ax,ay,az,gx,gy,gz,mx,my,mz,temp_c,press_hpa,alt_m,"
        "agv_valid,agv_age_ms,ref_x_m,ref_y_m,ref_theta_rad,act_x_m,act_y_m,act_theta_rad,uav_id,"
        "a1_dist_cm,a1_rssi,a1_rtt_ps,"
        "a2_dist_cm,a2_rssi,a2_rtt_ps,"
        "a3_dist_cm,a3_rssi,a3_rtt_ps,"
        "a4_dist_cm,a4_rssi,a4_rtt_ps,"
        "a5_dist_cm,a5_rssi,a5_rtt_ps\r\n";
    UINT bw = 0;
    res = f_write(&s_logfile, header, (UINT)strlen(header), &bw);
    if (res != FR_OK || bw != (UINT)strlen(header)) {
        f_close(&s_logfile);
        f_mount(NULL, "", 0);
        return false;
    }

    f_sync(&s_logfile);

    s_is_logging = true;
    s_record_count = 0;

    if (out_filename && filename_size > 0) {
        strncpy(out_filename, s_current_filename, filename_size - 1);
        out_filename[filename_size - 1] = '\0';
    }
    if (out_log_num) {
        *out_log_num = log_num;
    }

    return true;
}

bool SD_CSV_Logger_WriteRecord(const char *record)
{
    if (!s_is_logging || record == NULL) {
        return false;
    }

    UINT bw = 0;
    UINT len = (UINT)strlen(record);
    FRESULT res = f_write(&s_logfile, record, len, &bw);
    if (res != FR_OK) {
        return false;
    }

    s_record_count++;

    // Periodically commit data every 20 records (every 2 seconds at 10 Hz)
    if (s_record_count % 20 == 0) {
        f_sync(&s_logfile);
    }

    return true;
}

bool SD_CSV_Logger_Stop(uint32_t *out_records)
{
    if (!s_is_logging) {
        return false;
    }

    // Flush and commit directory entry & final file size
    f_close(&s_logfile);
    f_mount(NULL, "", 0);

    s_is_logging = false;

    if (out_records) {
        *out_records = s_record_count;
    }

    return true;
}

bool SD_CSV_Logger_IsActive(void)
{
    return s_is_logging;
}

bool SD_CSV_ListFiles(void)
{
    if (s_is_logging) {
        const char *busy = "[BUSY_RECORDING]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)busy, (uint16_t)strlen(busy), 100);
        return false;
    }

    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res != FR_OK) {
        const char *err = "[ERR_MOUNT_FAILED]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)err, (uint16_t)strlen(err), 100);
        return false;
    }

    FF_DIR dir;
    res = f_opendir(&dir, "");
    if (res != FR_OK) {
        const char *err = "[ERR_OPEN_DIR]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)err, (uint16_t)strlen(err), 100);
        f_mount(NULL, "", 0);
        return false;
    }

    const char *start = "[LIST_BEGIN]\r\n";
    CDC_Transmit_FS_Blocking((const uint8_t *)start, (uint16_t)strlen(start), 100);

    FILINFO fno;
    char line[64];
    while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
        if (!(fno.fattrib & AM_DIR)) {
            // Check for .CSV extension
            char *dot = strrchr(fno.fname, '.');
            if (dot && (strcasecmp(dot, ".CSV") == 0)) {
                int n = snprintf(line, sizeof(line), "FILE:%s,%lu\r\n", fno.fname, (unsigned long)fno.fsize);
                CDC_Transmit_FS_Blocking((const uint8_t *)line, (uint16_t)n, 100);
            }
        }
    }

    f_closedir(&dir);
    f_mount(NULL, "", 0);

    const char *end = "[LIST_END]\r\n";
    CDC_Transmit_FS_Blocking((const uint8_t *)end, (uint16_t)strlen(end), 100);
    return true;
}

bool SD_CSV_DownloadFile(const char *filename)
{
    if (s_is_logging) {
        const char *busy = "[BUSY_RECORDING]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)busy, (uint16_t)strlen(busy), 100);
        return false;
    }

    if (!filename || filename[0] == '\0') {
        const char *err = "[ERR_INVALID_NAME]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)err, (uint16_t)strlen(err), 100);
        return false;
    }

    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res != FR_OK) {
        const char *err = "[ERR_MOUNT_FAILED]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)err, (uint16_t)strlen(err), 100);
        return false;
    }

    FIL fil;
    res = f_open(&fil, filename, FA_READ);
    if (res != FR_OK) {
        char err[64];
        snprintf(err, sizeof(err), "[ERR_NOT_FOUND:%s]\r\n", filename);
        CDC_Transmit_FS_Blocking((const uint8_t *)err, (uint16_t)strlen(err), 100);
        f_mount(NULL, "", 0);
        return false;
    }

    uint32_t fsize = (uint32_t)f_size(&fil);
    char hdr[80] __attribute__((aligned(4)));
    int hlen = snprintf(hdr, sizeof(hdr), "[START_FILE:%s,%lu]\r\n", filename, (unsigned long)fsize);
    CDC_Transmit_FS_Blocking((const uint8_t *)hdr, (uint16_t)hlen, 500);

    // 64-byte chunks match USB CDC FS endpoint packet size with 4-byte hardware alignment
    static uint8_t chunk[64] __attribute__((aligned(4)));
    UINT br = 0;
    while (!f_eof(&fil)) {
        res = f_read(&fil, chunk, sizeof(chunk), &br);
        if (res != FR_OK || br == 0) {
            break;
        }
        CDC_Transmit_FS_Blocking(chunk, (uint16_t)br, 500);
    }

    f_close(&fil);
    f_mount(NULL, "", 0);

    char foot[80] __attribute__((aligned(4)));
    int flen = snprintf(foot, sizeof(foot), "\r\n[END_FILE:%s]\r\n", filename);
    CDC_Transmit_FS_Blocking((const uint8_t *)foot, (uint16_t)flen, 500);

    return true;
}

bool SD_CSV_DeleteFile(const char *filename)
{
    if (s_is_logging) {
        const char *busy = "[BUSY_RECORDING]\r\n";
        CDC_Transmit_FS_Blocking((const uint8_t *)busy, (uint16_t)strlen(busy), 100);
        return false;
    }

    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res != FR_OK) return false;

    res = f_unlink(filename);
    f_mount(NULL, "", 0);

    char resp[80];
    if (res == FR_OK) {
        snprintf(resp, sizeof(resp), "[OK_DELETED:%s]\r\n", filename);
    } else {
        snprintf(resp, sizeof(resp), "[ERR_DELETE:%s]\r\n", filename);
    }
    CDC_Transmit_FS_Blocking((const uint8_t *)resp, (uint16_t)strlen(resp), 100);
    return (res == FR_OK);
}

/* ================= Wireless (UART4 -> HiveLink Wi-Fi) SD Transfer ================= */

static bool s_wifi_cache_open = false;
static FIL s_wifi_fil;
static char s_wifi_fname[32] = {0};
static uint32_t s_wifi_fsize = 0;

void SD_CSV_WirelessCloseCache(void)
{
    if (s_wifi_cache_open) {
        f_close(&s_wifi_fil);
        f_mount(NULL, "", 0);
        s_wifi_cache_open = false;
        s_wifi_fname[0] = '\0';
        s_wifi_fsize = 0;
    }
}

static size_t b64_encode(const uint8_t *in, size_t len, char *out)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, j = 0;
    while (i < len) {
        uint32_t a = in[i++];
        uint32_t b = (i < len) ? in[i++] : 0;
        uint32_t c = (i < len) ? in[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = tbl[(triple >> 6) & 0x3F];
        out[j++] = tbl[triple & 0x3F];
    }
    size_t mod = len % 3;
    if (mod == 1) {
        out[j - 2] = '=';
        out[j - 1] = '=';
    } else if (mod == 2) {
        out[j - 1] = '=';
    }
    out[j] = '\0';
    return j;
}

bool SD_CSV_WirelessListFiles(void)
{
    SD_CSV_WirelessCloseCache();
    if (s_is_logging) {
        Telemetry_UART_SendString("$FC_SD,ERR,BUSY_RECORDING\r\n");
        return false;
    }

    FRESULT res = f_mount(&s_fatfs, "", 1);
    if (res != FR_OK) {
        Telemetry_UART_SendString("$FC_SD,ERR,MOUNT_FAILED\r\n");
        return false;
    }

    FF_DIR dir;
    res = f_opendir(&dir, "");
    if (res != FR_OK) {
        f_mount(NULL, "", 0);
        Telemetry_UART_SendString("$FC_SD,ERR,OPEN_DIR\r\n");
        return false;
    }

    Telemetry_UART_SendString("$FC_SD,LIST_BEGIN\r\n");
    vTaskDelay(pdMS_TO_TICKS(15));

    FILINFO fno;
    char line[96];
    while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
        if (!(fno.fattrib & AM_DIR)) {
            char *dot = strrchr(fno.fname, '.');
            if (dot && (strcasecmp(dot, ".CSV") == 0)) {
                snprintf(line, sizeof(line), "$FC_SD,FILE,%s,%lu\r\n",
                         fno.fname, (unsigned long)fno.fsize);
                Telemetry_UART_SendString(line);
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
    }

    f_closedir(&dir);
    f_mount(NULL, "", 0);
    Telemetry_UART_SendString("$FC_SD,LIST_END\r\n");
    return true;
}

bool SD_CSV_WirelessReadBlock(const char *filename, uint32_t offset)
{
    if (s_is_logging) {
        SD_CSV_WirelessCloseCache();
        Telemetry_UART_SendString("$FC_SD,ERR,BUSY_RECORDING\r\n");
        return false;
    }
    if (!filename || filename[0] == '\0') {
        Telemetry_UART_SendString("$FC_SD,ERR,INVALID_NAME\r\n");
        return false;
    }

    if (!s_wifi_cache_open || strcasecmp(s_wifi_fname, filename) != 0) {
        SD_CSV_WirelessCloseCache();
        if (f_mount(&s_fatfs, "", 1) != FR_OK) {
            Telemetry_UART_SendString("$FC_SD,ERR,MOUNT_FAILED\r\n");
            return false;
        }
        if (f_open(&s_wifi_fil, filename, FA_READ) != FR_OK) {
            f_mount(NULL, "", 0);
            Telemetry_UART_SendString("$FC_SD,ERR,NOT_FOUND\r\n");
            return false;
        }
        strncpy(s_wifi_fname, filename, sizeof(s_wifi_fname) - 1);
        s_wifi_fname[sizeof(s_wifi_fname) - 1] = '\0';
        s_wifi_fsize = (uint32_t)f_size(&s_wifi_fil);
        s_wifi_cache_open = true;
    }

    if (offset > s_wifi_fsize) {
        offset = s_wifi_fsize;
    }
    if (f_lseek(&s_wifi_fil, offset) != FR_OK) {
        SD_CSV_WirelessCloseCache();
        Telemetry_UART_SendString("$FC_SD,ERR,SEEK_FAILED\r\n");
        return false;
    }

    uint8_t raw[180];
    UINT br = 0;
    FRESULT r = f_read(&s_wifi_fil, raw, sizeof(raw), &br);
    if (r != FR_OK) {
        SD_CSV_WirelessCloseCache();
        Telemetry_UART_SendString("$FC_SD,ERR,READ_FAILED\r\n");
        return false;
    }

    char b64[256];
    b64_encode(raw, br, b64);

    char out[320];
    snprintf(out, sizeof(out), "$FC_SD,BLK,%lu,%lu,%s\r\n",
             (unsigned long)offset, (unsigned long)s_wifi_fsize, b64);
    Telemetry_UART_SendString(out);

    if (offset + br >= s_wifi_fsize) {
        SD_CSV_WirelessCloseCache();
    }
    return true;
}

bool SD_CSV_WirelessDeleteFile(const char *filename)
{
    SD_CSV_WirelessCloseCache();
    if (s_is_logging) {
        Telemetry_UART_SendString("$FC_SD,ERR,BUSY_RECORDING\r\n");
        return false;
    }
    if (!filename || filename[0] == '\0') {
        Telemetry_UART_SendString("$FC_SD,ERR,INVALID_NAME\r\n");
        return false;
    }
    if (f_mount(&s_fatfs, "", 1) != FR_OK) {
        Telemetry_UART_SendString("$FC_SD,ERR,MOUNT_FAILED\r\n");
        return false;
    }
    FRESULT res = f_unlink(filename);
    f_mount(NULL, "", 0);

    char resp[80];
    snprintf(resp, sizeof(resp), "$FC_SD,%s,%s\r\n",
             (res == FR_OK) ? "DEL_OK" : "DEL_ERR", filename);
    Telemetry_UART_SendString(resp);
    return (res == FR_OK);
}

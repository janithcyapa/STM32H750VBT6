#include "FreeRTOS.h"
#include "bmi160.h"
#include "bmp280.h"
#include "bsp_board.h"
#include "bsp_sdcard.h"
#include "sd_csv_logger.h"
#include "i2c_bus.h"
#include "qmc5883l.h"
#include "task.h"
#include "telemetry_uart.h"
#include "usb_device.h"
#include "usbd_cdc_if.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void xPortSysTickHandler(void);
void SysTick_Handler(void) {
  HAL_IncTick();
  if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
    xPortSysTickHandler();
  }
}

typedef struct {
  bool imu_ok;
  bool baro_ok;
  bool mag_ok;
  bool telem_ok;
  bool sd_ok;
  bool fatfs_ok;
  uint8_t imu_id;
  uint8_t baro_id;
  uint8_t mag_id;
  BSP_SD_DiagStatus_t sd_diag;
} SystemStatus_t;

static bool RunSystemVerification(SystemStatus_t *status) {
  memset(status, 0, sizeof(*status));

  // 1. Blink LED while verification is in progress
  for (int i = 0; i < 4; i++) {
    BSP_LED_On();
    vTaskDelay(pdMS_TO_TICKS(75));
    BSP_LED_Off();
    vTaskDelay(pdMS_TO_TICKS(75));
  }

  // 2. Initialize I2C1 Bus (PB8 SCL, PB9 SDA)
  I2C_Bus_Init();

  // 3. Verify BMI160 IMU over SPI1 (PA4..PA7)
  status->imu_ok = BMI160_Init();
  status->imu_id = BMI160_ReadChipID();
  if (status->imu_id != BMI160_CHIP_ID_VALUE) {
    status->imu_ok = false;
  }

  // 4. Verify BMP280 Barometer over I2C1 (PB8/PB9)
  status->baro_ok = BMP280_Init();
  status->baro_id = BMP280_ReadChipID();
  if (status->baro_id != BMP280_CHIP_ID_VALUE) {
    status->baro_ok = false;
  }

  // 5. Verify QMC5883L Magnetometer over I2C1 (PB8/PB9)
  status->mag_ok = QMC5883L_Init();
  status->mag_id = QMC5883L_ReadChipID();
  QMC5883L_Data_t dummy_mag = {0};
  if (!QMC5883L_Read(&dummy_mag)) {
    status->mag_ok = false;
  }

  // 6. Verify Telemetry UART4 (PD1 TX, PD0 RX)
  status->telem_ok = Telemetry_UART_IsReady();

  // 7. Verify SDMMC1 Hardware & FAT32 Filesystem
  status->sd_ok = BSP_SD_RunSelfTest(&status->sd_diag);
  if (status->sd_ok) {
    status->fatfs_ok = SD_CSV_Logger_Init();
  }

  // Overall Verification Result
  bool all_ok = status->imu_ok && status->baro_ok && status->mag_ok &&
                status->telem_ok && status->sd_ok && status->fatfs_ok;

  if (all_ok) {
    // Verification passed: turn LED OFF (stop blinking)
    BSP_LED_Off();
  }

  return all_ok;
}

static void PrintVerificationReport(const SystemStatus_t *status, bool all_ok) {
  char msg[512];
  int len = snprintf(
      msg, sizeof(msg),
      "\r\n===================================================\r\n"
      "      DevEBox STM32H750 Subsystem Verification     \r\n"
      "===================================================\r\n"
      "  [1] BMI160 IMU (SPI1)   : %s (ID: 0x%02X)\r\n"
      "  [2] BMP280 Baro (I2C1)  : %s (ID: 0x%02X)\r\n"
      "  [3] QMC5883 Mag (I2C1)  : %s (ID: 0x%02X)\r\n"
      "  [4] TELEMETRY (UART4)   : %s (PD1:TX, PD0:RX)\r\n"
      "  [5] SD CARD (FAT32)     : %s (%lu MB, MBR: %s, FS: %s)\r\n",
      status->imu_ok ? "PASS" : "FAIL", status->imu_id,
      status->baro_ok ? "PASS" : "FAIL", status->baro_id,
      status->mag_ok ? "PASS" : "FAIL", status->mag_id,
      status->telem_ok ? "PASS" : "FAIL",
      status->sd_ok ? "PASS" : "FAIL",
      (unsigned long)status->sd_diag.card_info.capacity_mb,
      status->sd_diag.has_mbr_signature ? "OK" : "RAW",
      status->fatfs_ok ? "FAT32 OK" : "NO FAT32");
  CDC_Transmit_FS((uint8_t *)msg, (uint16_t)len);
  vTaskDelay(pdMS_TO_TICKS(10));

  len = snprintf(
      msg, sizeof(msg),
      "---------------------------------------------------\r\n"
      "  OVERALL STATUS          : %s\r\n"
      "  LED STATUS              : %s\r\n"
      "---------------------------------------------------\r\n"
      "  [Button K1 (PE3)]       : Re-run System Verification\r\n"
      "  [Button K2 (PC5/PA0)]   : Toggle 10 Hz Recording & CSV Log\r\n"
      "===================================================\r\n\r\n",
      all_ok ? "ALL SYSTEMS VERIFIED OK -> IDLE"
             : "VERIFICATION FAILED (Check hardware/SD)",
      all_ok ? "OFF (Idle)" : "BLINKING (Error Indicator)");
  CDC_Transmit_FS((uint8_t *)msg, (uint16_t)len);
}

typedef struct {
  float ref_x_m;
  float ref_y_m;
  float ref_theta_rad;
  float act_x_m;
  float act_y_m;
  float act_theta_rad;
  uint32_t last_rx_tick;
  uint32_t rx_count;
  bool has_rx;
} AgvPose_t;

#define AGV_POSE_VALID_TIMEOUT_MS   1000U
#define AGV_STREAM_QUIET_TIMEOUT_MS 3000U

/*
 * Parse Kobuki AGV USB SE(2) line:
 *   6-field: "ref_x,ref_y,ref_theta,actual_x,actual_y,actual_theta" (m, m, rad, m, m, rad)
 *   4-field fallback: "ref_x,ref_y,actual_x,actual_y"
 */
static bool ParseAgvPoseCsv(const char *line,
                            float *ref_x, float *ref_y, float *ref_theta,
                            float *act_x, float *act_y, float *act_theta) {
  if (!line || line[0] == '\0') {
    return false;
  }
  const char *p = line;
  while (*p == ' ' || *p == '\t') p++;
  /* Accept stm_bridge.py TAGGED format ("POSE,rx,ry,rtheta,ax,ay,atheta") as well as RAW */
  if (strncmp(p, "POSE,", 5) == 0) {
    p += 5;
  }
  char *end = NULL;
  float vals[6];
  int count = 0;

  while (count < 6) {
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') break;
    vals[count] = strtof(p, &end);
    if (end == p || !isfinite(vals[count])) {
      return false;
    }
    count++;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == ',') {
      p++;
    } else if (*p == '\0') {
      break;
    } else {
      return false;
    }
  }

  if (count == 6) {
    *ref_x = vals[0];
    *ref_y = vals[1];
    *ref_theta = vals[2];
    *act_x = vals[3];
    *act_y = vals[4];
    *act_theta = vals[5];
    return true;
  }
  if (count == 4) {
    *ref_x = vals[0];
    *ref_y = vals[1];
    *ref_theta = 0.0f;
    *act_x = vals[2];
    *act_y = vals[3];
    *act_theta = 0.0f;
    return true;
  }
  return false;
}

static int16_t clamp_i16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}

static void Task_Main_App(void *pvParameters) {
  (void)pvParameters;

  SystemStatus_t status = {0};
  bool all_ok = false;
  bool is_recording = false;
  bool usb_console_verbose = false; // Only print [REC #...] to USB CDC if started via USB CLI
  uint32_t record_seq = 0;
  char active_filename[16] = {0};
  uint16_t active_log_num = 0;

  BMI160_RawData_t accel = {0};
  BMI160_RawData_t gyro = {0};
  BMP280_Data_t baro = {0};
  QMC5883L_Data_t mag = {0};
  AgvPose_t agv = {0};
  char console_line[352];
  char csv_line[512];

  // Wait 1.5 seconds for USB CDC host enumeration
  vTaskDelay(pdMS_TO_TICKS(1500));

  // Initial Verification on Boot
  all_ok = RunSystemVerification(&status);
  PrintVerificationReport(&status, all_ok);

  uint8_t k1_prev = 0;
  uint8_t k2_prev = 0;
  uint32_t err_blink_tick = 0;
  uint32_t last_10hz_tick = HAL_GetTick();

  while (1) {
    // 10 ms fast loop for low-latency wireless SD & AGV commands; 10 Hz sensor/CSV loop below
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t now_ms = HAL_GetTick();

    // Service wireless commands immediately (10 ms latency for fast Wi-Fi SD transfer!)
    bool trigger_start = false;
    bool trigger_stop = false;
    char wcmd_arg[64] = {0};
    Telemetry_CmdType_t wcmd = Telemetry_UART_PopCommand(wcmd_arg, sizeof(wcmd_arg));
    if (wcmd == TELEM_CMD_REC_START && !is_recording) {
      SD_CSV_WirelessCloseCache();
      trigger_start = true;
    } else if (wcmd == TELEM_CMD_REC_STOP && is_recording) {
      trigger_stop = true;
    } else if (wcmd == TELEM_CMD_AGV_RAW && wcmd_arg[0] != '\0') {
      char agv_line[72];
      int alen = snprintf(agv_line, sizeof(agv_line), "%s\n", wcmd_arg);
      if (alen > 0 && alen < (int)sizeof(agv_line)) {
        CDC_Transmit_FS((uint8_t *)agv_line, (uint16_t)alen);
      }
    } else if (wcmd == TELEM_CMD_SD_LIST) {
      SD_CSV_WirelessListFiles();
    } else if (wcmd == TELEM_CMD_SD_READ && wcmd_arg[0] != '\0') {
      char *comma = strchr(wcmd_arg, ',');
      if (comma) {
        *comma = '\0';
        uint32_t off = (uint32_t)strtoul(comma + 1, NULL, 10);
        SD_CSV_WirelessReadBlock(wcmd_arg, off);
      }
    } else if (wcmd == TELEM_CMD_SD_DEL && wcmd_arg[0] != '\0') {
      SD_CSV_WirelessDeleteFile(wcmd_arg);
    }

    if (!trigger_start && !trigger_stop && (now_ms - last_10hz_tick) < 100U) {
      continue;
    }
    if ((now_ms - last_10hz_tick) >= 100U) {
      last_10hz_tick += 100U;
      if ((now_ms - last_10hz_tick) > 250U) {
        last_10hz_tick = now_ms;
      }
    }

    // Sample User Pushbuttons
    uint8_t k1_curr = BSP_Button_K1_Read();
    uint8_t k2_curr = BSP_Button_K2_Read();

    bool k1_pressed = (k1_curr == 1 && k1_prev == 0);
    bool k2_pressed = (k2_curr == 1 && k2_prev == 0);
    k1_prev = k1_curr;
    k2_prev = k2_curr;

    // Button K1: Re-run verification
    if (k1_pressed) {
      if (is_recording) {
        // Automatically stop recording first if running
        uint32_t recs = 0;
        SD_CSV_Logger_Stop(&recs);
        is_recording = false;
        char stop_msg[128];
        int sl = snprintf(stop_msg, sizeof(stop_msg),
                          "\r\n[LOG] Recording stopped for verification (Saved %lu records in %s).\r\n",
                          (unsigned long)recs, active_filename);
        CDC_Transmit_FS((uint8_t *)stop_msg, (uint16_t)sl);
      }

      all_ok = RunSystemVerification(&status);
      PrintVerificationReport(&status, all_ok);
      last_10hz_tick = HAL_GetTick();
      continue;
    }

    // Physical button K2: Toggle 10 Hz Recording & SD CSV Log
    if (k2_pressed) {
      if (!is_recording) {
        SD_CSV_WirelessCloseCache();
        trigger_start = true;
      } else {
        trigger_stop = true;
      }
    }

    // Drain ALL pending USB CDC lines (Kobuki RPi 10 Hz pose OR laptop CLI commands)
    int max_lines_per_tick = 16;
    while (CDC_HasCommand() && max_lines_per_tick-- > 0) {
      char cmd[128];
      if (!CDC_GetCommand(cmd, sizeof(cmd))) {
        break;
      }
      char *p = cmd;
      while (*p == ' ' || *p == '\t') p++;
      size_t clen_cmd = strlen(p);
      while (clen_cmd > 0 && (p[clen_cmd - 1] == ' ' || p[clen_cmd - 1] == '\r' || p[clen_cmd - 1] == '\n')) {
        p[--clen_cmd] = '\0';
      }
      if (clen_cmd == 0) {
        continue;
      }

      // 1. Check Kobuki AGV real-time SE(2) pose CSV: "ref_x,ref_y,ref_theta,actual_x,actual_y,actual_theta"
      float rx_m = 0.0f, ry_m = 0.0f, rth = 0.0f, ax_m = 0.0f, ay_m = 0.0f, ath = 0.0f;
      if (ParseAgvPoseCsv(p, &rx_m, &ry_m, &rth, &ax_m, &ay_m, &ath)) {
        agv.ref_x_m = rx_m;
        agv.ref_y_m = ry_m;
        agv.ref_theta_rad = rth;
        agv.act_x_m = ax_m;
        agv.act_y_m = ay_m;
        agv.act_theta_rad = ath;
        agv.last_rx_tick = now_ms;
        agv.rx_count++;
        agv.has_rx = true;
        continue;
      }

      // 2. Laptop / SD Manager CLI commands
      if (strcasecmp(p, "LIST") == 0) {
        SD_CSV_ListFiles();
      } else if (strncasecmp(p, "GET ", 4) == 0) {
        const char *fname = p + 4;
        while (*fname == ' ') fname++;
        SD_CSV_DownloadFile(fname);
      } else if (strncasecmp(p, "DEL ", 4) == 0) {
        const char *fname = p + 4;
        while (*fname == ' ') fname++;
        SD_CSV_DeleteFile(fname);
      } else if (strcasecmp(p, "STATUS") == 0) {
        bool agv_v = agv.has_rx && ((now_ms - agv.last_rx_tick) <= AGV_POSE_VALID_TIMEOUT_MS);
        char smsg[128];
        snprintf(smsg, sizeof(smsg), "[STATUS:%s,VERIFIED:%s,FILE:%s,AGV:%s,AGV_RX:%lu]\r\n",
                 is_recording ? "RECORDING" : "IDLE",
                 all_ok ? "OK" : "ERR",
                 is_recording ? active_filename : "NONE",
                 agv_v ? "LIVE" : "NONE",
                 (unsigned long)agv.rx_count);
        CDC_Transmit_FS_Blocking((const uint8_t *)smsg, (uint16_t)strlen(smsg), 100);
      } else if (strcasecmp(p, "START") == 0 || strcasecmp(p, "REC START") == 0) {
        if (!is_recording) {
          usb_console_verbose = true;
          trigger_start = true;
        } else {
          const char *msg = "[ALREADY_RECORDING]\r\n";
          CDC_Transmit_FS_Blocking((const uint8_t *)msg, (uint16_t)strlen(msg), 100);
        }
      } else if (strcasecmp(p, "STOP") == 0 || strcasecmp(p, "REC STOP") == 0) {
        if (is_recording) {
          trigger_stop = true;
        } else {
          const char *msg = "[NOT_RECORDING]\r\n";
          CDC_Transmit_FS_Blocking((const uint8_t *)msg, (uint16_t)strlen(msg), 100);
        }
      } else if (status.telem_ok &&
                 (strcmp(p, "PONG") == 0 ||
                  strncmp(p, "OK,", 3) == 0 ||
                  strncmp(p, "ERR,", 4) == 0 ||
                  strncmp(p, "STATUS,", 7) == 0 ||
                  strncmp(p, "ROS,", 4) == 0 ||
                  strncmp(p, "ODOM,", 5) == 0 ||
                  strncmp(p, "PLAN,", 5) == 0 ||
                  strncmp(p, "LOG,", 4) == 0 ||
                  strncmp(p, "EVENT,", 6) == 0)) {
        // Forward stm_bridge.py reply back to UAV ESP32 -> GS Web Dashboard
        char agv_rep[140];
        int rlen = snprintf(agv_rep, sizeof(agv_rep), "$FC_AGV,%.118s\r\n", p);
        if (rlen > 0 && rlen < (int)sizeof(agv_rep)) {
          Telemetry_UART_Send((const uint8_t *)agv_rep, (uint16_t)rlen);
        }
      }
    }

    bool agv_valid = agv.has_rx && ((now_ms - agv.last_rx_tick) <= AGV_POSE_VALID_TIMEOUT_MS);
    uint32_t agv_age_ms = agv.has_rx ? (now_ms - agv.last_rx_tick) : 99999U;
    bool agv_stream_quiet = agv.has_rx && ((now_ms - agv.last_rx_tick) <= AGV_STREAM_QUIET_TIMEOUT_MS);

    // Execute recording START
    if (trigger_start) {
      if (SD_CSV_Logger_Start(active_filename, sizeof(active_filename), &active_log_num)) {
        is_recording = true;
        record_seq = 0;
        BSP_LED_On(); // Solid LED ON indicates active recording
        if (usb_console_verbose && !agv_stream_quiet) {
          char start_msg[192];
          int sl = snprintf(start_msg, sizeof(start_msg),
                            "\r\n>>> [RECORDING STARTED] File: %s (#%u) <<<\r\n"
                            "Streaming 10 Hz synchronized data to SD card...\r\n"
                            "Press K2 or send 'STOP' to finalize file.\r\n\r\n",
                            active_filename, active_log_num);
          CDC_Transmit_FS((uint8_t *)start_msg, (uint16_t)sl);
        }
      } else if (usb_console_verbose && !agv_stream_quiet) {
        char err_msg[160];
        int el = snprintf(err_msg, sizeof(err_msg),
                          "\r\n[ERROR] Failed to create CSV file on SD card! Check FAT32 format.\r\n");
        CDC_Transmit_FS((uint8_t *)err_msg, (uint16_t)el);
      }
    }

    // Execute recording STOP
    if (trigger_stop) {
      uint32_t total_recs = 0;
      SD_CSV_Logger_Stop(&total_recs);
      is_recording = false;

      if (usb_console_verbose && !agv_stream_quiet) {
        char stop_msg[220];
        int sl = snprintf(stop_msg, sizeof(stop_msg),
                          "\r\n>>> [RECORDING STOPPED] <<<\r\n"
                          "File Saved          : %s\r\n"
                          "Total Records Saved : %lu\r\n"
                          "File flushed & committed. Safe to unplug SD card.\r\n"
                          "Press K2 or send 'START' to begin next recording session.\r\n\r\n",
                          active_filename, (unsigned long)total_recs);
        CDC_Transmit_FS((uint8_t *)stop_msg, (uint16_t)sl);
      }
      usb_console_verbose = false;

      // Restore LED state
      if (all_ok) {
        BSP_LED_Off();
      }
    }

    // --- Always sample onboard sensors at 10 Hz for Data Path 2 (Live GS Monitor) ---
    if (status.imu_ok) {
      BMI160_ReadRaw(&accel, &gyro);
    }
    if (status.baro_ok) {
      BMP280_Read(&baro);
    }
    if (status.mag_ok) {
      QMC5883L_Read(&mag);
    }

    // --- Stream AGV Pose ($FC_STATE) + IMU/Baro ($FC_SENS) to Robot ESP32 over UART4 ---
    if (status.telem_ok) {
      int32_t act_x_cm = (int32_t)lroundf(agv.act_x_m * 100.0f);
      int32_t act_y_cm = (int32_t)lroundf(agv.act_y_m * 100.0f);
      int16_t ref_x_mm = clamp_i16((int32_t)lroundf(agv.ref_x_m * 1000.0f));
      int16_t ref_y_mm = clamp_i16((int32_t)lroundf(agv.ref_y_m * 1000.0f));
      int16_t ref_th_mrad = clamp_i16((int32_t)lroundf(agv.ref_theta_rad * 1000.0f));
      int16_t act_x_mm = clamp_i16((int32_t)lroundf(agv.act_x_m * 1000.0f));
      int16_t act_y_mm = clamp_i16((int32_t)lroundf(agv.act_y_m * 1000.0f));
      int16_t act_th_mrad = clamp_i16((int32_t)lroundf(agv.act_theta_rad * 1000.0f));

      uint8_t fc_mode = is_recording ? 1U : 0U;
      uint8_t fc_flags = (is_recording ? 1U : 0U) | (agv_valid ? 2U : 0U);
      uint8_t sens_flags = (status.imu_ok ? 1U : 0U) |
                           (status.baro_ok ? 2U : 0U) |
                           (agv_valid ? 4U : 0U) |
                           (is_recording ? 8U : 0U) |
                           ((status.sd_ok && status.fatfs_ok) ? 16U : 0U);
      uint16_t sd_rec_u16 = (record_seq > 65535U) ? 65535U : (uint16_t)record_seq;

      int16_t temp_c10 = clamp_i16((int32_t)lroundf(baro.temperature_c * 10.0f));
      uint32_t press_pa = (baro.pressure_hpa > 0.0f) ? (uint32_t)lroundf(baro.pressure_hpa * 100.0f) : 0U;
      int32_t alt_cm = (int32_t)lroundf(baro.altitude_m * 100.0f);

      char fc_body[216];
      snprintf(fc_body, sizeof(fc_body),
               "FC_STATE,%ld,%ld,0,0,0,0,0,%u,%u",
               (long)act_x_cm, (long)act_y_cm,
               (unsigned int)fc_mode, (unsigned int)fc_flags);
      Telemetry_UART_SendNMEA(fc_body);

      snprintf(fc_body, sizeof(fc_body),
               "FC_SENS,%d,%d,%d,%d,%d,%d,%d,%lu,%ld,%d,%d,%d,%d,%d,%d,%u,%u,%u",
               (int)accel.x, (int)accel.y, (int)accel.z,
               (int)gyro.x, (int)gyro.y, (int)gyro.z,
               (int)temp_c10, (unsigned long)press_pa, (long)alt_cm,
               (int)ref_x_mm, (int)ref_y_mm, (int)ref_th_mrad,
               (int)act_x_mm, (int)act_y_mm, (int)act_th_mrad,
               (unsigned int)sens_flags,
               (unsigned int)active_log_num, (unsigned int)sd_rec_u16);
      Telemetry_UART_SendNMEA(fc_body);
    }

    // --- Data Path 1: Synchronized 10 Hz SD Card CSV Recorder ---
    if (is_recording) {
      record_seq++;

      // Retrieve unlogged fresh Telemetry $HL_RAW batch (no stale cloning across rows)
      Telemetry_Data_t telem = {0};
      uint16_t uav_id = 100;
      bool telem_fresh = Telemetry_UART_PopBatchForLog(&telem, &uav_id, 450);
      (void)telem_fresh;

      // Print console summary only when explicitly started via laptop USB CLI (never spam stm_bridge.py!)
      if (usb_console_verbose && !agv_stream_quiet) {
        char telem_console[128] = {0};
        int tc_len = 0;
        for (int i = 0; i < TELEMETRY_MAX_ANCHORS; i++) {
          if (telem.anchors[i].valid) {
            tc_len += snprintf(telem_console + tc_len, sizeof(telem_console) - tc_len,
                               "A%d:[%ldcm %ddBm] ", i + 1, (long)telem.anchors[i].dist_cm, (int)telem.anchors[i].rssi);
          }
        }
        if (tc_len == 0) {
          strncpy(telem_console, "TEL: NO_ANCHOR", sizeof(telem_console) - 1);
        }

        int clen = snprintf(
            console_line, sizeof(console_line),
            "[REC #%4lu] T:%6lu | AGV:%s(%.3f,%.3f) | A:[%5d %5d %5d] G:[%5d %5d %5d] | B:[%4.1fC %7.2fhPa %5.1fm] | %s\r\n",
            (unsigned long)record_seq, (unsigned long)now_ms,
            agv_valid ? "OK" : "--", agv.act_x_m, agv.act_y_m,
            accel.x, accel.y, accel.z,
            gyro.x, gyro.y, gyro.z,
            baro.temperature_c, baro.pressure_hpa, baro.altitude_m,
            telem_console);
        CDC_Transmit_FS((uint8_t *)console_line, (uint16_t)clen);
      }

      // Format compact per-AP fields (dist_cm, rssi, rtt_ps only — no individual t1..t4)
      char a_str[TELEMETRY_MAX_ANCHORS][40];
      for (int i = 0; i < TELEMETRY_MAX_ANCHORS; i++) {
        if (telem.anchors[i].valid) {
          snprintf(a_str[i], sizeof(a_str[i]), "%ld,%d,%lu",
                   (long)telem.anchors[i].dist_cm,
                   (int)telem.anchors[i].rssi,
                   (unsigned long)telem.anchors[i].rtt_ps);
        } else {
          // 3 empty columns: 2 commas
          strcpy(a_str[i], ",,");
        }
      }

      int rlen = snprintf(
          csv_line, sizeof(csv_line),
          "%lu,%d,%d,%d,%d,%d,%d,%d,%d,%d,%.2f,%.2f,%.2f,"
          "%u,%lu,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%u,"
          "%s,%s,%s,%s,%s\r\n",
          (unsigned long)now_ms,
          accel.x, accel.y, accel.z,
          gyro.x, gyro.y, gyro.z,
          mag.x, mag.y, mag.z,
          baro.temperature_c, baro.pressure_hpa, baro.altitude_m,
          agv_valid ? 1U : 0U, (unsigned long)agv_age_ms,
          agv.ref_x_m, agv.ref_y_m, agv.ref_theta_rad,
          agv.act_x_m, agv.act_y_m, agv.act_theta_rad,
          (unsigned int)uav_id,
          a_str[0], a_str[1], a_str[2], a_str[3], a_str[4]);
      (void)rlen;
      SD_CSV_Logger_WriteRecord(csv_line);

    } else {
      // Idle state
      if (!all_ok) {
        // Verification failed: keep LED blinking (toggle every 250ms)
        if ((HAL_GetTick() - err_blink_tick) >= 250) {
          err_blink_tick = HAL_GetTick();
          BSP_LED_Toggle();
        }
      } else {
        // System healthy & idle: LED OFF
        BSP_LED_Off();
      }
    }
  }
}

int main(void) {
  HAL_Init();

  BSP_LED_Init();
  BSP_Buttons_Init();

  // Initialize Telemetry UART (UART4 on PD1 TX, PD0 RX at 460800 baud)
  Telemetry_UART_Init(TELEMETRY_UART_BAUDRATE_DEFAULT);

  // Initialize Native USB CDC Virtual COM Port
  MX_USB_DEVICE_Init();

  // Create FreeRTOS tasks (Telemetry Bridge runs higher priority to drain high-speed UART4 cleanly)
  HAL_NVIC_SetPriorityGrouping(NVIC_PRIORITYGROUP_4);
  xTaskCreate(Task_Main_App, "MainApp", 1024, NULL, 2, NULL);
  xTaskCreate(Task_Telemetry_Bridge, "TelemBridge", 512, NULL, 3, NULL);
  vTaskStartScheduler();

  while (1) {
  }
}

#include "telemetry_uart.h"
#include "usbd_cdc_if.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

#define TELEMETRY_RX_RING_SIZE 2048

static UART_HandleTypeDef huart4 = {0};
static bool s_telemetry_ready = false;
static TaskHandle_t s_bridge_task_handle = NULL;

static volatile uint8_t s_rx_ring[TELEMETRY_RX_RING_SIZE];
static volatile uint16_t s_rx_head = 0;
static volatile uint16_t s_rx_tail = 0;

static char s_latest_telemetry[192] = "NO_DATA";
static volatile uint32_t s_rx_packet_count = 0;
static volatile uint32_t s_invalid_packet_count = 0;
static volatile uint32_t s_rx_overflow_count = 0;
static volatile uint32_t s_last_rx_packet_tick = 0;

typedef struct {
    Telemetry_Anchor_t items[TELEMETRY_ANCHOR_QUEUE_LEN];
    uint8_t head;
    uint8_t tail;
    uint8_t count;
} AnchorSampleQueue_t;

static Telemetry_Data_t s_telemetry_data = {0};
static AnchorSampleQueue_t s_anchor_queues[TELEMETRY_MAX_ANCHORS] = {0};
static uint16_t s_global_uav_id = 100;

static volatile Telemetry_CmdType_t s_pending_cmd = TELEM_CMD_NONE;
static char s_pending_cmd_arg[64] = {0};

bool Telemetry_UART_Init(uint32_t baudrate) {
    // 1. Configure Kernel Clock for UART4 (D2PCLK1 / APB1)
    RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = {0};
    PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_UART4;
    PeriphClkInitStruct.Usart234578ClockSelection = RCC_USART234578CLKSOURCE_D2PCLK1;
    if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK) {
        return false;
    }

    // 2. Enable GPIO Port D and UART4 Peripheral Clocks
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_UART4_CLK_ENABLE();

    // 3. Configure GPIO Pins for UART4
    //    PD1 -> UART4_TX (AF8)
    //    PD0 -> UART4_RX (AF8)
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    GPIO_InitStruct.Pin = GPIO_PIN_1;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF8_UART4;
    HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = GPIO_PIN_0;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF8_UART4;
    HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

    // 4. Configure UART4 Peripheral
    huart4.Instance = UART4;
    huart4.Init.BaudRate = (baudrate > 0) ? baudrate : TELEMETRY_UART_BAUDRATE_DEFAULT;
    huart4.Init.WordLength = UART_WORDLENGTH_8B;
    huart4.Init.StopBits = UART_STOPBITS_1;
    huart4.Init.Parity = UART_PARITY_NONE;
    huart4.Init.Mode = UART_MODE_TX_RX;
    huart4.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart4.Init.OverSampling = UART_OVERSAMPLING_16;
    huart4.Init.OneBitSampling = UART_ONE_BIT_SAMPLE_DISABLE;
    huart4.Init.ClockPrescaler = UART_PRESCALER_DIV1;
    huart4.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;

    if (HAL_UART_Init(&huart4) != HAL_OK) {
        return false;
    }

    // 5. Configure NVIC for UART4 Interrupts
    HAL_NVIC_SetPriority(UART4_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(UART4_IRQn);

    // 6. Enable RX Not Empty (RXNE) Interrupt
    __HAL_UART_ENABLE_IT(&huart4, UART_IT_RXNE);

    s_telemetry_ready = true;

    // 7. Send initial startup greeting text over UART4 (PD1)
    const char *greeting = "This is STM32H750 Telemetry UART Ready\r\n";
    HAL_UART_Transmit(&huart4, (const uint8_t *)greeting, (uint16_t)strlen(greeting), 100);

    return true;
}

bool Telemetry_UART_IsReady(void) {
    return s_telemetry_ready;
}

HAL_StatusTypeDef Telemetry_UART_Send(const uint8_t *data, uint16_t len) {
    if (!s_telemetry_ready || data == NULL || len == 0) {
        return HAL_ERROR;
    }
    return HAL_UART_Transmit(&huart4, data, len, 100);
}

HAL_StatusTypeDef Telemetry_UART_SendString(const char *str) {
    if (str == NULL) {
        return HAL_ERROR;
    }
    return Telemetry_UART_Send((const uint8_t *)str, (uint16_t)strlen(str));
}

HAL_StatusTypeDef Telemetry_UART_SendNMEA(const char *body) {
    if (!s_telemetry_ready || body == NULL || body[0] == '\0') {
        return HAL_ERROR;
    }
    uint8_t cs = 0;
    for (const char *p = body; *p != '\0'; p++) {
        cs ^= (uint8_t)(*p);
    }
    char frame[224];
    int len = snprintf(frame, sizeof(frame), "$%s*%02X\r\n", body, (unsigned int)cs);
    if (len <= 0 || len >= (int)sizeof(frame)) {
        return HAL_ERROR;
    }
    return Telemetry_UART_Send((const uint8_t *)frame, (uint16_t)len);
}

void UART4_IRQHandler(void) {
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    bool notify_line = false;

    // Check if RXNE flag is set (data ready in RDR)
    if (__HAL_UART_GET_FLAG(&huart4, UART_FLAG_RXNE)) {
        uint8_t byte = (uint8_t)(huart4.Instance->RDR & 0xFF);
        uint16_t next_head = (s_rx_head + 1) % TELEMETRY_RX_RING_SIZE;
        if (next_head != s_rx_tail) {
            s_rx_ring[s_rx_head] = byte;
            s_rx_head = next_head;
        } else {
            s_rx_overflow_count++;
        }
        if (byte == '\n') {
            notify_line = true;
        }
    }

    // Clear error flags to prevent lockup
    if (__HAL_UART_GET_FLAG(&huart4, UART_FLAG_ORE)) {
        __HAL_UART_CLEAR_FLAG(&huart4, UART_CLEAR_OREF);
    }
    if (__HAL_UART_GET_FLAG(&huart4, UART_FLAG_NE)) {
        __HAL_UART_CLEAR_FLAG(&huart4, UART_CLEAR_NEF);
    }
    if (__HAL_UART_GET_FLAG(&huart4, UART_FLAG_FE)) {
        __HAL_UART_CLEAR_FLAG(&huart4, UART_CLEAR_FEF);
    }
    if (__HAL_UART_GET_FLAG(&huart4, UART_FLAG_PE)) {
        __HAL_UART_CLEAR_FLAG(&huart4, UART_CLEAR_PEF);
    }

    if (notify_line && s_bridge_task_handle != NULL &&
        xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
        vTaskNotifyGiveFromISR(s_bridge_task_handle, &xHigherPriorityTaskWoken);
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool verify_nmea_checksum(const char *line) {
    const char *star = strchr(line, '*');
    if (!star) {
        return true; // Allow legacy un-checksummed lines
    }
    int hi = hex_val(star[1]);
    int lo = hex_val(star[2]);
    if (hi < 0 || lo < 0) {
        return false;
    }
    uint8_t expected = (uint8_t)((hi << 4) | lo);
    uint8_t calc = 0;
    for (const char *q = line + 1; q < star; q++) {
        calc ^= (uint8_t)(*q);
    }
    return calc == expected;
}

static bool parse_u64_checked(const char *p, const char **end, uint64_t *out) {
    uint64_t val = 0;
    bool any = false;
    while (*p == ' ') p++;
    while (*p >= '0' && *p <= '9') {
        any = true;
        val = val * 10 + (uint64_t)(*p - '0');
        p++;
    }
    if (end) *end = p;
    if (out) *out = val;
    return any;
}

static bool parse_i32_checked(const char *p, const char **end, int32_t *out) {
    int32_t sign = 1;
    int32_t val = 0;
    bool any = false;
    while (*p == ' ') p++;
    if (*p == '-') { sign = -1; p++; }
    else if (*p == '+') { p++; }
    while (*p >= '0' && *p <= '9') {
        any = true;
        val = val * 10 + (*p - '0');
        p++;
    }
    if (end) *end = p;
    if (out) *out = val * sign;
    return any;
}

void Telemetry_Parse_HL_RAW(const char *line) {
    if (!line || strncmp(line, "$HL_RAW,", 8) != 0) return;

    if (!verify_nmea_checksum(line)) {
        s_invalid_packet_count++;
        return;
    }

    const char *p = line + 8;
    int32_t uav_i32 = 0, anchor_id = 0, dist = 0, rssi_i32 = 0, ppm = 0;
    uint64_t t1 = 0, t2 = 0, t3 = 0, t4 = 0, rtt_u64 = 0;

    if (!parse_i32_checked(p, &p, &uav_i32) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_i32_checked(p, &p, &anchor_id) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (anchor_id < 1 || anchor_id > TELEMETRY_MAX_ANCHORS) { s_invalid_packet_count++; return; }
    int idx = (int)(anchor_id - 1);

    if (!parse_u64_checked(p, &p, &t1) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_u64_checked(p, &p, &t2) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_u64_checked(p, &p, &t3) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_u64_checked(p, &p, &t4) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_u64_checked(p, &p, &rtt_u64) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_i32_checked(p, &p, &dist) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_i32_checked(p, &p, &rssi_i32) || *p != ',') { s_invalid_packet_count++; return; } p++;
    if (!parse_i32_checked(p, &p, &ppm)) { s_invalid_packet_count++; return; }

    /* Reject zero-placeholder / failed slots cleanly */
    if (t1 == 0 && t2 == 0 && dist == 0) {
        return;
    }

    int32_t sf_seq_i32 = 0;
    int32_t slot_idx_i32 = 0;
    if (*p == ',') {
        p++;
        if (parse_i32_checked(p, &p, &sf_seq_i32) && *p == ',') {
            p++;
            parse_i32_checked(p, &p, &slot_idx_i32);
        }
    }

    Telemetry_Anchor_t sample = {0};
    sample.valid = true;
    sample.last_tick = HAL_GetTick();
    sample.uav_id = (uint16_t)uav_i32;
    sample.anchor_id = (uint8_t)anchor_id;
    sample.sf_seq = (uint16_t)sf_seq_i32;
    sample.slot_idx = (uint8_t)slot_idx_i32;
    sample.t1_ps = t1;
    sample.t2_ps = t2;
    sample.t3_ps = t3;
    sample.t4_ps = t4;
    sample.rtt_ps = (uint32_t)rtt_u64;
    sample.dist_cm = dist;
    sample.rssi = (int16_t)rssi_i32;
    sample.ppm = ppm;

    taskENTER_CRITICAL();
    s_telemetry_data.anchors[idx] = sample;
    s_global_uav_id = sample.uav_id;

    AnchorSampleQueue_t *q = &s_anchor_queues[idx];
    if (q->count >= TELEMETRY_ANCHOR_QUEUE_LEN) {
        /* Drop oldest sample so queue never stalls */
        q->tail = (uint8_t)((q->tail + 1U) % TELEMETRY_ANCHOR_QUEUE_LEN);
        q->count--;
    }
    q->items[q->head] = sample;
    q->head = (uint8_t)((q->head + 1U) % TELEMETRY_ANCHOR_QUEUE_LEN);
    q->count++;
    taskEXIT_CRITICAL();
}

static void ParseWirelessCmd(const char *pkt) {
    if (!pkt || strncmp(pkt, "$HL_CMD,", 8) != 0) return;
    const char *body = pkt + 8;

    /* Strip optional '*XX' checksum if present */
    char clean[80];
    strncpy(clean, body, sizeof(clean) - 1);
    clean[sizeof(clean) - 1] = '\0';
    char *star = strchr(clean, '*');
    if (star) *star = '\0';

    taskENTER_CRITICAL();
    if (strcmp(clean, "REC_START") == 0) {
        s_pending_cmd = TELEM_CMD_REC_START;
        s_pending_cmd_arg[0] = '\0';
    } else if (strcmp(clean, "REC_STOP") == 0) {
        s_pending_cmd = TELEM_CMD_REC_STOP;
        s_pending_cmd_arg[0] = '\0';
    } else if (strncmp(clean, "AGV,", 4) == 0 && clean[4] != '\0') {
        s_pending_cmd = TELEM_CMD_AGV_RAW;
        strncpy(s_pending_cmd_arg, clean + 4, sizeof(s_pending_cmd_arg) - 1);
        s_pending_cmd_arg[sizeof(s_pending_cmd_arg) - 1] = '\0';
    } else if (strcmp(clean, "SD_LIST") == 0) {
        s_pending_cmd = TELEM_CMD_SD_LIST;
        s_pending_cmd_arg[0] = '\0';
    } else if (strncmp(clean, "SD_READ,", 8) == 0 && clean[8] != '\0') {
        s_pending_cmd = TELEM_CMD_SD_READ;
        strncpy(s_pending_cmd_arg, clean + 8, sizeof(s_pending_cmd_arg) - 1);
        s_pending_cmd_arg[sizeof(s_pending_cmd_arg) - 1] = '\0';
    } else if (strncmp(clean, "SD_DEL,", 7) == 0 && clean[7] != '\0') {
        s_pending_cmd = TELEM_CMD_SD_DEL;
        strncpy(s_pending_cmd_arg, clean + 7, sizeof(s_pending_cmd_arg) - 1);
        s_pending_cmd_arg[sizeof(s_pending_cmd_arg) - 1] = '\0';
    }
    taskEXIT_CRITICAL();
}

Telemetry_CmdType_t Telemetry_UART_PopCommand(char *arg_out, size_t arg_max) {
    Telemetry_CmdType_t cmd = TELEM_CMD_NONE;
    taskENTER_CRITICAL();
    cmd = s_pending_cmd;
    if (cmd != TELEM_CMD_NONE) {
        if (arg_out && arg_max > 0) {
            strncpy(arg_out, s_pending_cmd_arg, arg_max - 1);
            arg_out[arg_max - 1] = '\0';
        }
        s_pending_cmd = TELEM_CMD_NONE;
        s_pending_cmd_arg[0] = '\0';
    }
    taskEXIT_CRITICAL();
    return cmd;
}

static void SaveLatestPacket(const char *pkt) {
    if (pkt == NULL || pkt[0] == '\0') return;

    taskENTER_CRITICAL();
    strncpy(s_latest_telemetry, pkt, sizeof(s_latest_telemetry) - 1);
    s_latest_telemetry[sizeof(s_latest_telemetry) - 1] = '\0';
    s_rx_packet_count++;
    s_last_rx_packet_tick = HAL_GetTick();
    taskEXIT_CRITICAL();

    // Automatically parse $HL_RAW and $HL_CMD frames as they arrive
    if (strncmp(pkt, "$HL_CMD,", 8) == 0) {
        ParseWirelessCmd(pkt);
    } else {
        Telemetry_Parse_HL_RAW(pkt);
    }
}

void Telemetry_UART_Process(void) {
    static char line_buf[192];
    static uint16_t line_len = 0;
    static uint32_t last_rx_tick = 0;

    while (s_rx_head != s_rx_tail) {
        uint8_t c = s_rx_ring[s_rx_tail];
        s_rx_tail = (s_rx_tail + 1) % TELEMETRY_RX_RING_SIZE;
        last_rx_tick = HAL_GetTick();

        if (c == '\r') {
            continue; // discard carriage return
        } else if (c == '\n') {
            if (line_len > 0) {
                line_buf[line_len] = '\0';
                SaveLatestPacket(line_buf);
                line_len = 0;
            }
        } else {
            if (line_len < sizeof(line_buf) - 1) {
                line_buf[line_len++] = (char)c;
            } else {
                // Buffer full, save packet
                line_buf[line_len] = '\0';
                SaveLatestPacket(line_buf);
                line_len = 0;
            }
        }
    }

    // Flush any pending data if line was not terminated and 50ms elapsed
    if (line_len > 0 && (HAL_GetTick() - last_rx_tick > 50)) {
        line_buf[line_len] = '\0';
        SaveLatestPacket(line_buf);
        line_len = 0;
    }
}

bool Telemetry_UART_GetLatestPacket(char *out_buf, size_t max_len, uint32_t *age_ms) {
    if (out_buf == NULL || max_len == 0) return false;

    taskENTER_CRITICAL();
    strncpy(out_buf, s_latest_telemetry, max_len - 1);
    out_buf[max_len - 1] = '\0';
    if (age_ms != NULL) {
        if (s_rx_packet_count > 0) {
            *age_ms = HAL_GetTick() - s_last_rx_packet_tick;
        } else {
            *age_ms = 0xFFFFFFFF;
        }
    }
    bool has_data = (s_rx_packet_count > 0);
    taskEXIT_CRITICAL();

    return has_data;
}

bool Telemetry_UART_GetLatestData(Telemetry_Data_t *out, uint16_t *uav_id) {
    if (!out) return false;

    taskENTER_CRITICAL();
    memcpy(out, (const void *)&s_telemetry_data, sizeof(Telemetry_Data_t));
    if (uav_id) *uav_id = s_global_uav_id;
    taskEXIT_CRITICAL();

    uint32_t now = HAL_GetTick();
    bool any_fresh = false;
    for (int i = 0; i < TELEMETRY_MAX_ANCHORS; i++) {
        if (out->anchors[i].valid && (now - out->anchors[i].last_tick < 500)) {
            any_fresh = true;
        } else {
            out->anchors[i].valid = false;
        }
    }
    return any_fresh;
}

bool Telemetry_UART_PopBatchForLog(Telemetry_Data_t *out, uint16_t *uav_id, uint32_t max_age_ms) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    uint32_t now = HAL_GetTick();
    bool any_fresh = false;

    taskENTER_CRITICAL();
    if (uav_id) *uav_id = s_global_uav_id;

    for (int i = 0; i < TELEMETRY_MAX_ANCHORS; i++) {
        AnchorSampleQueue_t *q = &s_anchor_queues[i];
        while (q->count > 0) {
            Telemetry_Anchor_t item = q->items[q->tail];
            q->tail = (uint8_t)((q->tail + 1U) % TELEMETRY_ANCHOR_QUEUE_LEN);
            q->count--;

            if (item.valid && (now - item.last_tick) <= max_age_ms) {
                out->anchors[i] = item;
                any_fresh = true;
                break;
            }
        }
    }
    taskEXIT_CRITICAL();

    return any_fresh;
}

uint32_t Telemetry_UART_GetRxCount(void) {
    return s_rx_packet_count;
}

uint32_t Telemetry_UART_GetInvalidCount(void) {
    return s_invalid_packet_count;
}

uint32_t Telemetry_UART_GetOverflowCount(void) {
    return s_rx_overflow_count;
}

void Task_Telemetry_Bridge(void *pvParameters) {
    (void)pvParameters;
    s_bridge_task_handle = xTaskGetCurrentTaskHandle();

    while (1) {
        // Drain and parse UART4 RX (PD0) from HiveLink immediately
        Telemetry_UART_Process();

        // Wake immediately on UART4 '\n' notification, or every 10ms fallback
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
}


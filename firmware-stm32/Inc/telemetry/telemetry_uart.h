#ifndef TELEMETRY_UART_H
#define TELEMETRY_UART_H

#include "stm32h7xx_hal.h"
#include <stdbool.h>
#include <stdint.h>

#define TELEMETRY_UART_BAUDRATE_DEFAULT  460800
#define TELEMETRY_MAX_ANCHORS            5
#define TELEMETRY_ANCHOR_QUEUE_LEN       4

// Initialize UART4 on PD1 (TX) and PD0 (RX)
bool Telemetry_UART_Init(uint32_t baudrate);

// Check if Telemetry UART is initialized and ready
bool Telemetry_UART_IsReady(void);

// Transmit raw buffer over UART4
HAL_StatusTypeDef Telemetry_UART_Send(const uint8_t *data, uint16_t len);

// Transmit null-terminated string over UART4
HAL_StatusTypeDef Telemetry_UART_SendString(const char *str);

// Transmit an NMEA-checksummed sentence ("$<body>*XX\r\n") over UART4
HAL_StatusTypeDef Telemetry_UART_SendNMEA(const char *body);

// Process received characters and store completed telemetry packets
void Telemetry_UART_Process(void);

// Retrieve latest telemetry string packet (e.g. "AP1-> RSSI: -52, FTM: 1185 | AP2-> RSSI: -47, FTM: 630")
// Returns true if a packet has ever been received, false otherwise.
// age_ms outputs the milliseconds since the packet was received.
bool Telemetry_UART_GetLatestPacket(char *out_buf, size_t max_len, uint32_t *age_ms);

// Get total count of complete telemetry packets received
uint32_t Telemetry_UART_GetRxCount(void);
uint32_t Telemetry_UART_GetInvalidCount(void);
uint32_t Telemetry_UART_GetOverflowCount(void);

// Parsed Telemetry Data per Anchor from $HL_RAW frames
typedef struct {
    bool     valid;
    uint32_t last_tick;
    uint16_t uav_id;
    uint8_t  anchor_id;
    uint16_t sf_seq;    // Superframe sequence number (0 if legacy)
    uint8_t  slot_idx;  // Superframe slot index 0..4 (0 if legacy)
    uint64_t t1_ps;     // 64-bit Anchor frame TX timestamp (ps)
    uint64_t t2_ps;     // 64-bit UAV frame RX timestamp (ps)
    uint64_t t3_ps;     // 64-bit UAV ACK TX timestamp (ps)
    uint64_t t4_ps;     // 64-bit Anchor ACK RX timestamp (ps)
    uint32_t rtt_ps;    // 32-bit Round-Trip Time in ps
    int32_t  dist_cm;   // 32-bit Calculated distance in cm
    int16_t  rssi;      // 8-bit/16-bit RSSI in dBm
    int32_t  ppm;       // Clock frequency drift offset in PPM
} Telemetry_Anchor_t;

typedef struct {
    Telemetry_Anchor_t anchors[TELEMETRY_MAX_ANCHORS]; // Up to 5 Anchors (index 0=A1 .. 4=A5)
} Telemetry_Data_t;

// Retrieve snapshot of latest parsed anchor data (non-consuming)
bool Telemetry_UART_GetLatestData(Telemetry_Data_t *out, uint16_t *uav_id);

// Pop at most one unlogged fresh sample per anchor (prevents stale cloning & multi-slot loss)
bool Telemetry_UART_PopBatchForLog(Telemetry_Data_t *out, uint16_t *uav_id, uint32_t max_age_ms);

// Parse an incoming raw $HL_RAW frame into anchor structure
void Telemetry_Parse_HL_RAW(const char *line);

// Wireless commands forwarded from Ground Station -> UAV ESP32 -> STM32 UART4
typedef enum {
    TELEM_CMD_NONE      = 0,
    TELEM_CMD_REC_START = 1,
    TELEM_CMD_REC_STOP  = 2,
    TELEM_CMD_AGV_RAW   = 3,
    TELEM_CMD_SD_LIST   = 4,
    TELEM_CMD_SD_READ   = 5,
    TELEM_CMD_SD_DEL    = 6,
} Telemetry_CmdType_t;

// Pop pending wireless command (returns TELEM_CMD_NONE if queue empty)
Telemetry_CmdType_t Telemetry_UART_PopCommand(char *arg_out, size_t arg_max);

// FreeRTOS Task function for Telemetry Bridge
void Task_Telemetry_Bridge(void *pvParameters);

#endif // TELEMETRY_UART_H


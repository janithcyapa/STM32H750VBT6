#include "usbd_cdc_if.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

uint8_t UserRxBufferFS[APP_RX_DATA_SIZE];
uint8_t UserTxBufferFS[APP_TX_DATA_SIZE];

extern USBD_HandleTypeDef hUsbDeviceFS;

static int8_t CDC_Init_FS(void);
static int8_t CDC_DeInit_FS(void);
static int8_t CDC_Control_FS(uint8_t cmd, uint8_t *pbuf, uint16_t length);
static int8_t CDC_Receive_FS(uint8_t *pbuf, uint32_t *Len);
static int8_t CDC_TransmitCplt_FS(uint8_t *Buf, uint32_t *Len, uint8_t epnum) {
  (void)Buf;
  (void)Len;
  (void)epnum;
  return (USBD_OK);
}

USBD_CDC_ItfTypeDef USBD_Interface_fops_FS = {CDC_Init_FS, CDC_DeInit_FS,
                                              CDC_Control_FS, CDC_Receive_FS,
                                              CDC_TransmitCplt_FS};

static int8_t CDC_Init_FS(void) {
  USBD_CDC_SetTxBuffer(&hUsbDeviceFS, UserTxBufferFS, 0);
  USBD_CDC_SetRxBuffer(&hUsbDeviceFS, UserRxBufferFS);
  return (USBD_OK);
}

static int8_t CDC_DeInit_FS(void) { return (USBD_OK); }

static int8_t CDC_Control_FS(uint8_t cmd, uint8_t *pbuf, uint16_t length) {
  (void)cmd;
  (void)pbuf;
  (void)length;
  return (USBD_OK);
}

#define USB_RX_RING_SIZE 1024
static volatile uint8_t s_usb_rx_ring[USB_RX_RING_SIZE];
static volatile uint16_t s_usb_rx_head = 0;
static volatile uint16_t s_usb_rx_tail = 0;
static volatile uint16_t s_usb_rx_lines = 0;
static volatile uint32_t s_usb_rx_overflow = 0;

static int8_t CDC_Receive_FS(uint8_t *Buf, uint32_t *Len) {
  uint32_t len = *Len;
  for (uint32_t i = 0; i < len; i++) {
    uint8_t b = Buf[i];
    uint16_t next_head = (uint16_t)((s_usb_rx_head + 1U) % USB_RX_RING_SIZE);
    if (next_head != s_usb_rx_tail) {
      s_usb_rx_ring[s_usb_rx_head] = b;
      s_usb_rx_head = next_head;
      if (b == '\n' || b == '\r') {
        s_usb_rx_lines++;
      }
    } else {
      s_usb_rx_overflow++;
    }
  }

  /* Immediately re-arm USB OUT endpoint (never block inside USB ISR!) */
  USBD_CDC_SetRxBuffer(&hUsbDeviceFS, &Buf[0]);
  USBD_CDC_ReceivePacket(&hUsbDeviceFS);
  return (USBD_OK);
}

bool CDC_HasCommand(void) {
  return (s_usb_rx_lines > 0);
}

bool CDC_GetCommand(char *out_cmd, size_t max_len) {
  if (out_cmd == NULL || max_len < 2) {
    return false;
  }

  static char s_acc[256];
  static size_t s_acc_len = 0;

  while (s_usb_rx_tail != s_usb_rx_head) {
    uint8_t b = s_usb_rx_ring[s_usb_rx_tail];
    s_usb_rx_tail = (uint16_t)((s_usb_rx_tail + 1U) % USB_RX_RING_SIZE);

    if (b == '\r' || b == '\n') {
      if (s_usb_rx_lines > 0) {
        s_usb_rx_lines--;
      }
      if (s_acc_len > 0) {
        size_t copy_len = (s_acc_len < (max_len - 1)) ? s_acc_len : (max_len - 1);
        memcpy(out_cmd, s_acc, copy_len);
        out_cmd[copy_len] = '\0';
        s_acc_len = 0;
        return true;
      }
      continue;
    }

    if (s_acc_len < (sizeof(s_acc) - 1)) {
      s_acc[s_acc_len++] = (char)b;
    }
  }

  if (s_usb_rx_tail == s_usb_rx_head) {
    s_usb_rx_lines = 0;
  }
  return false;
}

uint32_t CDC_GetRxOverflowCount(void) {
  return s_usb_rx_overflow;
}

uint8_t CDC_Transmit_FS(uint8_t *Buf, uint16_t Len) {
  uint8_t result = USBD_OK;
  USBD_CDC_HandleTypeDef *hcdc =
      (USBD_CDC_HandleTypeDef *)hUsbDeviceFS.pClassData;
  if (hcdc == NULL) {
    return USBD_FAIL;
  }

  // Wait for previous transmission to complete (up to 25ms timeout)
  uint32_t start = HAL_GetTick();
  while (hcdc->TxState != 0) {
    if ((HAL_GetTick() - start) > 25) {
      return USBD_BUSY;
    }
  }

  USBD_CDC_SetTxBuffer(&hUsbDeviceFS, Buf, Len);
  result = USBD_CDC_TransmitPacket(&hUsbDeviceFS);
  return result;
}

bool CDC_Transmit_FS_Blocking(const uint8_t *Buf, uint16_t Len, uint32_t timeout_ms) {
  USBD_CDC_HandleTypeDef *hcdc = (USBD_CDC_HandleTypeDef *)hUsbDeviceFS.pClassData;
  if (hcdc == NULL || Buf == NULL || Len == 0) return false;

  uint32_t start = HAL_GetTick();
  while (hcdc->TxState != 0) {
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    if ((HAL_GetTick() - start) > timeout_ms) {
      return false;
    }
  }

  USBD_CDC_SetTxBuffer(&hUsbDeviceFS, (uint8_t *)Buf, Len);
  if (USBD_CDC_TransmitPacket(&hUsbDeviceFS) != USBD_OK) {
    return false;
  }

  start = HAL_GetTick();
  while (hcdc->TxState != 0) {
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    if ((HAL_GetTick() - start) > timeout_ms) {
      return false;
    }
  }
  return true;
}
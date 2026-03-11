//
// Created by Keijo Länsikunnas on 23.9.2024.
//

#ifndef RP2040_FREERTOS_IRQ_LWIPOPTS_TLS_H
#define RP2040_FREERTOS_IRQ_LWIPOPTS_TLS_H

/* TCP_WND must be at least 16KB to match TLS record size */
#undef TCP_WND
#define TCP_WND  16384

#define LWIP_ALTCP               1
#define LWIP_ALTCP_TLS           1
#define LWIP_ALTCP_TLS_MBEDTLS   1

// Debug OFF - was spamming terminal and wasting memory
#define LWIP_DEBUG           0
#define ALTCP_MBEDTLS_DEBUG  LWIP_DBG_OFF

#endif //RP2040_FREERTOS_IRQ_LWIPOPTS_TLS_H
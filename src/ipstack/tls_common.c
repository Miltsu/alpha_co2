/*
 * Copyright (c) 2023 Raspberry Pi (Trading) Ltd.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <string.h>
#include <time.h>
#include <stdlib.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/pbuf.h"
#include "lwip/altcp_tcp.h"
#include "lwip/altcp_tls.h"
#include "lwip/dns.h"

#include "FreeRTOS.h"
#include "task.h"
#include "tls_common.h"

typedef struct TLS_CLIENT_T_ {
    struct altcp_pcb *pcb;
    bool complete;
    int error;
    const char *http_request;
    int timeout;
} TLS_CLIENT_T;

static struct altcp_tls_config *tls_config = NULL;

static err_t tls_client_close(void *arg) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;
    err_t err = ERR_OK;
    state->complete = true;
    if (state->pcb != NULL) {
        altcp_arg(state->pcb, NULL);
        altcp_poll(state->pcb, NULL, 0);
        altcp_recv(state->pcb, NULL);
        altcp_err(state->pcb, NULL);
        err = altcp_close(state->pcb);
        if (err != ERR_OK) {
            printf("[TLS] close failed %d, aborting\n", err);
            altcp_abort(state->pcb);
            err = ERR_ABRT;
        }
        state->pcb = NULL;
    }
    return err;
}

static err_t tls_client_connected(void *arg, struct altcp_pcb *pcb, err_t err) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;
    if (err != ERR_OK) {
        printf("[TLS] connect failed %d\n", err);
        return tls_client_close(state);
    }
    printf("[TLS] connected, sending request\n");
    err = altcp_write(state->pcb, state->http_request, strlen(state->http_request), TCP_WRITE_FLAG_COPY);
    if (err != ERR_OK) {
        printf("[TLS] write failed %d\n", err);
        return tls_client_close(state);
    }
    return ERR_OK;
}

static err_t tls_client_poll(void *arg, struct altcp_pcb *pcb) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;
    printf("[TLS] timed out\n");
    state->error = PICO_ERROR_TIMEOUT;
    return tls_client_close(arg);
}

static void tls_client_err(void *arg, err_t err) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;
    printf("[TLS] error %d\n", err);
    tls_client_close(state);
    state->error = PICO_ERROR_GENERIC;
}

static err_t tls_client_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;
    if (!p) {
        return tls_client_close(state);
    }

    if (p->tot_len > 0) {
        char *buf = (char *)malloc(p->tot_len + 1);
        if (!buf) {
            pbuf_free(p);
            return ERR_MEM;
        }
        pbuf_copy_partial(p, buf, p->tot_len, 0);
        buf[p->tot_len] = '\0';

        // Print status line only on first packet
        static bool status_printed = false;
        if (!status_printed) {
            char *nl = strchr(buf, '\n');
            if (nl) {
                char status[64] = {0};
                int len = (int)(nl - buf);
                if (len > 63) len = 63;
                strncpy(status, buf, len);
                printf("[TLS] %s\n", status);
            }
            status_printed = true;
        }

        // Parse talkback command_string from JSON
        char *cmd_start = strstr(buf, "\"command_string\":\"");
        if (cmd_start) {
            cmd_start += strlen("\"command_string\":\"");
            char *cmd_end = strchr(cmd_start, '"');
            if (cmd_end && cmd_end > cmd_start) {
                *cmd_end = '\0';
                int command_value = atoi(cmd_start);
                if (command_value > 0) {
                    printf("[TLS] Talkback command: %d ppm\n", command_value);
                    xQueueSend(setpoint_q, &command_value, 0);
                }
            }
        }

        free(buf);
        altcp_recved(pcb, p->tot_len);
    }
    pbuf_free(p);
    return ERR_OK;
}

static void tls_client_connect_to_server_ip(const ip_addr_t *ipaddr, TLS_CLIENT_T *state) {
    printf("[TLS] connecting to %s:443\n", ipaddr_ntoa(ipaddr));
    err_t err = altcp_connect(state->pcb, ipaddr, 443, tls_client_connected);
    if (err != ERR_OK) {
        printf("[TLS] connect error %d\n", err);
        tls_client_close(state);
    }
}

static void tls_client_dns_found(const char* hostname, const ip_addr_t *ipaddr, void *arg) {
    if (ipaddr) {
        tls_client_connect_to_server_ip(ipaddr, (TLS_CLIENT_T*)arg);
    } else {
        printf("[TLS] DNS failed for %s\n", hostname);
        tls_client_close(arg);
    }
}

static bool tls_client_open(const char *hostname, void *arg) {
    err_t err;
    ip_addr_t server_ip;
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)arg;

    state->pcb = altcp_tls_new(tls_config, IPADDR_TYPE_ANY);
    if (!state->pcb) {
        printf("[TLS] failed to create pcb\n");
        return false;
    }

    altcp_arg(state->pcb, state);
    altcp_poll(state->pcb, tls_client_poll, state->timeout * 2);
    altcp_recv(state->pcb, tls_client_recv);
    altcp_err(state->pcb, tls_client_err);

    mbedtls_ssl_set_hostname(altcp_tls_context(state->pcb), hostname);

    printf("[TLS] resolving %s\n", hostname);

    cyw43_arch_lwip_begin();
    err = dns_gethostbyname(hostname, &server_ip, tls_client_dns_found, state);
    if (err == ERR_OK) {
        tls_client_connect_to_server_ip(&server_ip, state);
    } else if (err != ERR_INPROGRESS) {
        printf("[TLS] DNS error %d\n", err);
        tls_client_close(state->pcb);
    }
    cyw43_arch_lwip_end();

    return err == ERR_OK || err == ERR_INPROGRESS;
}

static TLS_CLIENT_T* tls_client_init(void) {
    TLS_CLIENT_T *state = (TLS_CLIENT_T*)calloc(1, sizeof(TLS_CLIENT_T));
    if (!state) {
        printf("[TLS] failed to allocate state\n");
        return NULL;
    }
    return state;
}

bool run_tls_client_test(const uint8_t *cert, size_t cert_len, const char *server,
                          const char *request, int timeout) {
    tls_config = altcp_tls_create_config_client(cert, cert_len);
    assert(tls_config);

    mbedtls_ssl_conf_authmode((mbedtls_ssl_config *)tls_config, MBEDTLS_SSL_VERIFY_OPTIONAL);

    TLS_CLIENT_T *state = tls_client_init();
    if (!state) return false;

    state->http_request = request;
    state->timeout      = timeout;

    if (!tls_client_open(server, state)) {
        free(state);
        altcp_tls_free_config(tls_config);
        return false;
    }

    while (!state->complete) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    int err = state->error;
    free(state);
    altcp_tls_free_config(tls_config);
    return err == 0;
}
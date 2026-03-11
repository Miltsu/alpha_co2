//paras projekti

#include <iostream>
#include "FreeRTOS.h"
#include "task.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/timer.h"
#include "PicoOsUart.h"
#include "ssd1306os.h"
#include "timers.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "PicoI2C.h"
#include "event_groups.h"
#include "globals.h"
#include "user_interface.h"
#include "eeprom.h"
#include "ModbusClient.h"
#include "ModbusRegister.h"
#include "pico/cyw43_arch.h"

extern "C" {
uint32_t read_runtime_ctr(void) { return timer_hw->timerawl; }
}

#include "tls_common.h"

extern "C" void vApplicationStackOverflowHook(TaskHandle_t, char *pcTaskName) {
    printf("*** STACK OVERFLOW: %s ***\n", pcTaskName);
    for (;;) tight_loop_contents();
}

// ---------------------------------------------------------------
// Setpoint helpers

static inline uint16_t snap_to_grid(uint16_t v) {
    return (v / SP_STEP) * SP_STEP;
}
static uint16_t sanitise_setpoint(uint16_t v) {
    if (v < MIN_SETPOINT || v > MAX_SETPOINT) {
        printf("[SP] %u out of range, clamped to MIN\n", v);
        return (uint16_t)MIN_SETPOINT;
    }
    return snap_to_grid(v);
}

// ---------------------------------------------------------------
// Pressure sensor

static float read_pressure_sdp610() {
    uint8_t cmd = SDP610_CMD_TRIGGER;
    if (i2c_write_timeout_us(i2c1, PRESSURE_I2C_ADDR, &cmd, 1, false, 10000) < 0)
        return pressure;
    vTaskDelay(pdMS_TO_TICKS(45));
    uint8_t buf[3] = {0};
    if (i2c_read_timeout_us(i2c1, PRESSURE_I2C_ADDR, buf, 3, false, 10000) < 0)
        return pressure;
    int16_t raw = (int16_t)((buf[0] << 8) | buf[1]);
    return (float)raw / SDP610_SCALE_FACTOR;
}

// ---------------------------------------------------------------
// Wifi

#define DEFAULT_SSID "MP-IOT"
#define DEFAULT_PASS "ID2vOcYrWi"

static volatile bool     wifi_connected    = false;
static bool              cyw43_initialized = false;
static SemaphoreHandle_t cyw43_ready_sem   = nullptr;


static EventGroupHandle_t cloudEventGroup  = nullptr;
#define CLOUD_SEND_BIT    (1 << 0)
#define CLOUD_RECEIVE_BIT (1 << 1)

static void cloudSenderCB(TimerHandle_t t) {
    (void)t;
    if (cloudEventGroup) xEventGroupSetBits(cloudEventGroup, CLOUD_SEND_BIT);
}
static void cloudReceiverCB(TimerHandle_t t) {
    (void)t;
    if (cloudEventGroup) xEventGroupSetBits(cloudEventGroup, CLOUD_RECEIVE_BIT);
}

static bool connect_to_wifi(const char *ssid, const char *password) {
    printf("[WiFi] Connecting to '%s'...\n", ssid);
    if (!cyw43_initialized) {
        int err = cyw43_arch_init();
        if (err) {
            printf("[WiFi] cyw43 init failed (%d)\n", err);
            xSemaphoreGive(cyw43_ready_sem);
            return false;
        }
        cyw43_arch_enable_sta_mode();
        cyw43_initialized = true;
        xSemaphoreGive(cyw43_ready_sem);
    }
    int err = cyw43_arch_wifi_connect_timeout_ms(ssid, password,
                  CYW43_AUTH_WPA2_AES_PSK, 30000);
    if (err) {
        printf("[WiFi] Failed (%d)\n", err);
        return false;
    }
    printf("[WiFi] Connected!\n");
    return true;
}


static void do_cloud_send() {
    const int timeout = (TLS_CLIENT_TIMEOUT_SECS > 10) ? 10 : TLS_CLIENT_TIMEOUT_SECS;

    char body[256];
    int bn = snprintf(body, sizeof(body),
        "api_key=" API_KEY
        "&field1=%d"   // CO2 ppm
        "&field2=%d"   // Relative humidity %
        "&field3=%d"   // Temperature C
        "&field4=%d"   // Fan speed 0-100%
        "&field5=%d",  // CO2 setpoint ppm
        co2, rh, temp, speed, setpoint);
    if (bn >= (int)sizeof(body)) printf("[Cloud] WARNING: body truncated\n");

    char REQUEST[512];
    int n = snprintf(REQUEST, sizeof(REQUEST),
        "POST /update HTTP/1.1\r\n"
        "Host: " TLS_CLIENT_SERVER "\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        bn, body);
    if (n >= (int)sizeof(REQUEST)) printf("[Cloud] WARNING: request truncated\n");

    printf("[Cloud] Sending: co2=%d rh=%d tmp=%d fan=%d sp=%d\n",
           co2, rh, temp, speed, setpoint);
    bool ok = run_tls_client_test(NULL, 0, TLS_CLIENT_SERVER, REQUEST, timeout);
    printf("[Cloud] Send %s\n", ok ? "OK" : "FAILED");
    wifi_connected = ok;
}


static void do_cloud_receive() {
    const int timeout = (TLS_CLIENT_TIMEOUT_SECS > 10) ? 10 : TLS_CLIENT_TIMEOUT_SECS;

    char body[64];
    int bn = snprintf(body, sizeof(body), "api_key=" TALKBACK_KEY);

    char REQUEST[512];
    int n = snprintf(REQUEST, sizeof(REQUEST),
        "POST /talkbacks/" TALKBACK_ID "/commands/execute HTTP/1.1\r\n"
        "Host: " TLS_CLIENT_SERVER "\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        bn, body);
    if (n >= (int)sizeof(REQUEST)) printf("[Cloud] WARNING: talkback request truncated\n");

    printf("[Cloud] Polling Talkback...\n");
    run_tls_client_test(NULL, 0, TLS_CLIENT_SERVER, REQUEST, timeout);
    // tls_common.c parses the response and pushes any new setpoint to setpoint_q
}


void tls_task(void *param) {
    if (SSID_WIFI[0] == '\0') {
        strncpy(SSID_WIFI, DEFAULT_SSID, sizeof(SSID_WIFI) - 1);
        strncpy(PASS_WIFI, DEFAULT_PASS, sizeof(PASS_WIFI) - 1);
    }

    wifi_connected = connect_to_wifi(SSID_WIFI, PASS_WIFI);

    if (wifi_connected) {
        cloudSender_T = xTimerCreate("CloudSend",
            pdMS_TO_TICKS(SEND_INTERVAL), pdTRUE, NULL, cloudSenderCB);
        if (cloudSender_T) xTimerStart(cloudSender_T, 0);

        cloudReceiver_T = xTimerCreate("CloudRecv",
            pdMS_TO_TICKS(RECEIVE_INTERVAL), pdTRUE, NULL, cloudReceiverCB);
        if (cloudReceiver_T) xTimerStart(cloudReceiver_T, 0);
    }

    while (true) {
        // Wait up to 500ms for any event
        EventBits_t bits = xEventGroupWaitBits(
            wifiEventGroup, WIFI_CHANGE_BIT_TLS,
            pdTRUE, pdFALSE, pdMS_TO_TICKS(500));

        if (bits & WIFI_CHANGE_BIT_TLS) {
            if (cloudSender_T)   xTimerStop(cloudSender_T,   0);
            if (cloudReceiver_T) xTimerStop(cloudReceiver_T, 0);
            xEventGroupClearBits(cloudEventGroup, CLOUD_SEND_BIT | CLOUD_RECEIVE_BIT);
            wifi_connected = false;
            vTaskDelay(pdMS_TO_TICKS(500));
            wifi_connected = connect_to_wifi(SSID_WIFI, PASS_WIFI);
            if (wifi_connected) {
                if (cloudSender_T)   xTimerStart(cloudSender_T,   0);
                if (cloudReceiver_T) xTimerStart(cloudReceiver_T, 0);
            }
        }

        EventBits_t cbits = xEventGroupWaitBits(
            cloudEventGroup, CLOUD_SEND_BIT | CLOUD_RECEIVE_BIT,
            pdTRUE, pdFALSE, 0);

        // Send first — always takes priority
        if (cbits & CLOUD_SEND_BIT) {
            if (!wifi_connected) {
                printf("WiFi is down, reconnecting...\n");
                wifi_connected = connect_to_wifi(SSID_WIFI, PASS_WIFI);
            }
            if (wifi_connected) {
                do_cloud_send();
                vTaskDelay(pdMS_TO_TICKS(3000)); // let lwIP free TLS buffers
            }
        }

        // Talkback poll — only after send is done
        if (cbits & CLOUD_RECEIVE_BIT) {
            if (wifi_connected) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                do_cloud_receive();
                vTaskDelay(pdMS_TO_TICKS(3000));
            }
        }
    }
}

// ---------------------------------------------------------------
// eeprom_task

void eeprom_task(void *param) {
    auto eeprom = std::make_shared<PicoI2C>(I2C_0, I2C_BAUD);
    readAtBoot(eeprom);
    setpoint      = sanitise_setpoint(setpoint);
    setpoint_temp = setpoint;
    printf("[EEPROM] boot setpoint=%u\n", setpoint);
    vTaskDelay(pdMS_TO_TICKS(500));

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            wifiEventGroup, WIFI_CHANGE_BIT_EEPROM,
            pdTRUE, pdFALSE, pdMS_TO_TICKS(20));
        if (bits & WIFI_CHANGE_BIT_EEPROM) {
            writeEEPROM(eeprom, SSID_ADDR,
                reinterpret_cast<const uint8_t *>(SSID_WIFI), strlen(SSID_WIFI) + 1);
            writeEEPROM(eeprom, PASS_ADDR,
                reinterpret_cast<const uint8_t *>(PASS_WIFI), strlen(PASS_WIFI) + 1);
            printf("[EEPROM] WiFi saved: SSID=%s\n", SSID_WIFI);
            xEventGroupSetBits(wifiEventGroup, WIFI_CHANGE_BIT_TLS);
        }

        bits = xEventGroupWaitBits(
            co2EventGroup, CO2_CHANGE_BIT_EEPROM,
            pdTRUE, pdFALSE, pdMS_TO_TICKS(20));
        if (bits & CO2_CHANGE_BIT_EEPROM) {
            uint8_t buf[2];
            buf[0] = (uint8_t)(setpoint >> 8);
            buf[1] = (uint8_t)(setpoint & 0xFF);
            writeEEPROM(eeprom, CO2_SETPOINT_ADDR, buf, 2);
            printf("[EEPROM] saved setpoint=%u\n", setpoint);
        }
    }
}

// ---------------------------------------------------------------
// display_task

void display_task(void *param) {
    auto i2cbus{std::make_shared<PicoI2C>(1, 400000)};
    auto display = std::make_shared<ssd1306os>(i2cbus);
    currentScreen screen(display);

    rotBtnData_str    msg;
    wifi_char_pos_str char_pos_X;
    screen_t current_screen = SELECTION_SCR;

    screen.welcome();
    vTaskDelay(pdMS_TO_TICKS(2000));
    screen.screenSelection();

    while (true) {
        if (xQueueReceive(gpio_data_q, &msg, pdMS_TO_TICKS(20))) {
            current_screen = msg.screen_type;
            if (msg.action_type == BACK_PRESS) {
                screen.screenSelection();
            } else if (msg.action_type == OK_PRESS) {
                if (current_screen == INFO_SCR)
                    screen.info(co2, temp, rh, (int)pressure, setpoint);
                else if (current_screen == SET_CO2_SCR)
                    screen.setCo2(setpoint);
                else if (current_screen == WIFI_CONF_SCR)
                    screen.wifiConfig(SSID_WIFI, PASS_WIFI);
            } else {
                if (current_screen == SELECTION_SCR)
                    screen.screenSelection();
                else if (current_screen == SET_CO2_SCR)
                    screen.setCo2(setpoint_temp);
                else if (current_screen == WIFI_CONF_SCR)
                    screen.wifiConfig(SSID_WIFI, PASS_WIFI);
            }
        }

        if (xQueueReceive(wifiCharPos_q, &char_pos_X, pdMS_TO_TICKS(20)))
            screen.asciiCharSelection(char_pos_X.pos_x, char_pos_X.ch);

        // Only redraw on actual CO2 value change
        if (xEventGroupWaitBits(co2EventGroup,
                CO2_CHANGE_BIT_LCD, pdTRUE, pdFALSE, pdMS_TO_TICKS(20))
                & CO2_CHANGE_BIT_LCD) {
            if (current_screen == INFO_SCR)
                screen.info(co2, temp, rh, (int)pressure, setpoint);
        }
    }
}

// ---------------------------------------------------------------
// ISR

void hw_ISR_CB(uint gpio, uint32_t events) {
    BaseType_t woken = pdFALSE;
    if (gpio == ok_btn) {
        rot_btn_data.action_type = OK_PRESS;
    } else if (gpio == back_btn) {
        rot_btn_data.action_type = BACK_PRESS;
    } else if (gpio == rotA) {
        // rotB LOW when rotA falls  → CW
        // rotB HIGH when rotA falls → CCW
        rot_btn_data.action_type = gpio_get(rotB) ? ROT_CCW : ROT_CW;
    } else {
        return;
    }
    xQueueSendFromISR(gpio_action_q, &rot_btn_data.action_type, &woken);
    portYIELD_FROM_ISR(woken);
}

// ---------------------------------------------------------------
// gpio_task

#define DEBOUNCE_MS         50
#define ENCODER_DEBOUNCE_MS 80

void gpio_task(void *param) {
    gpio_init(rotA);     gpio_set_dir(rotA,     GPIO_IN); gpio_pull_up(rotA);
    gpio_init(rotB);     gpio_set_dir(rotB,     GPIO_IN); gpio_pull_up(rotB);
    gpio_init(led1);     gpio_set_dir(led1,     GPIO_OUT);
    gpio_init(valve);    gpio_set_dir(valve,    GPIO_OUT);
    gpio_init(ok_btn);   gpio_set_dir(ok_btn,   GPIO_IN); gpio_pull_up(ok_btn);
    gpio_init(back_btn); gpio_set_dir(back_btn, GPIO_IN); gpio_pull_up(back_btn);

    xSemaphoreTake(cyw43_ready_sem, portMAX_DELAY);

    gpio_set_irq_enabled_with_callback(rotA,     GPIO_IRQ_EDGE_FALL, true, &hw_ISR_CB);
    gpio_set_irq_enabled_with_callback(ok_btn,   GPIO_IRQ_EDGE_FALL, true, &hw_ISR_CB);
    gpio_set_irq_enabled_with_callback(back_btn, GPIO_IRQ_EDGE_FALL, true, &hw_ISR_CB);

    TickType_t last_ok_tick      = 0;
    TickType_t last_back_tick    = 0;
    TickType_t last_encoder_tick = 0;

    while (true) {
        if (!xQueueReceive(gpio_action_q, &rot_btn_data.action_type, portMAX_DELAY))
            continue;

        TickType_t now = xTaskGetTickCount();

        switch (rot_btn_data.action_type) {

        case BACK_PRESS:
            if ((now - last_back_tick) < pdMS_TO_TICKS(DEBOUNCE_MS)) break;
            last_back_tick = now;
            rot_btn_data.screen_type = SELECTION_SCR;
            setpoint_temp = setpoint;
            xQueueSend(gpio_data_q, &rot_btn_data, 0);
            break;

        case OK_PRESS:
            if ((now - last_ok_tick) < pdMS_TO_TICKS(DEBOUNCE_MS)) break;
            last_ok_tick = now;
            if (rot_btn_data.screen_type == SELECTION_SCR) {
                rot_btn_data.screen_type =
                    (selection_screen_option == 0) ? INFO_SCR :
                    (selection_screen_option == 1) ? SET_CO2_SCR :
                                                     WIFI_CONF_SCR;
                if (selection_screen_option == 1) setpoint_temp = setpoint;
                xQueueSend(gpio_data_q, &rot_btn_data, 0);
            } else if (rot_btn_data.screen_type == SET_CO2_SCR) {
                setpoint      = sanitise_setpoint(setpoint_temp);
                setpoint_temp = setpoint;
                printf("New setpoint=%u\n", setpoint);
                rot_btn_data.screen_type = INFO_SCR;
                xQueueSend(gpio_data_q, &rot_btn_data, 0);
                xEventGroupSetBits(co2EventGroup,
                    CO2_CHANGE_BIT_EEPROM | CO2_CHANGE_BIT_LCD);
            }
            break;

        case ROT_CW:
        case ROT_CCW:
            if ((now - last_encoder_tick) < pdMS_TO_TICKS(ENCODER_DEBOUNCE_MS)) break;
            last_encoder_tick = now;
            if (rot_btn_data.action_type == ROT_CW) {
                if (rot_btn_data.screen_type == SELECTION_SCR)
                    selection_screen_option = (selection_screen_option + 1) % 3;
                else if (rot_btn_data.screen_type == SET_CO2_SCR)
                    setpoint_temp = (setpoint_temp + SP_STEP <= MAX_SETPOINT)
                        ? setpoint_temp + SP_STEP : MAX_SETPOINT;
            } else {
                if (rot_btn_data.screen_type == SELECTION_SCR)
                    selection_screen_option = (selection_screen_option + 2) % 3;
                else if (rot_btn_data.screen_type == SET_CO2_SCR)
                    setpoint_temp = (setpoint_temp >= MIN_SETPOINT + SP_STEP)
                        ? setpoint_temp - SP_STEP : MIN_SETPOINT;
            }
            xQueueSend(gpio_data_q, &rot_btn_data, 0);
            break;
        }
    }
}


static volatile bool       manual_override       = false;
static volatile TickType_t manual_override_timer = 0;
#define MANUAL_OVERRIDE_MS 30000

static volatile int manual_fan_value   = -1;
static volatile int manual_valve_value = -1;

// ---------------------------------------------------------------
// terminal_task

static void print_help() {
    printf("\nCO2 Controller Commands \n");
    printf("  sp <ppm>          Set CO2 setpoint (%d-%d, step %d)\n",
           MIN_SETPOINT, MAX_SETPOINT, SP_STEP);
    printf("  info              Show current sensor readings\n");
    printf("  fan <%%>           Manual fan speed (0, 50, or 100)\n");
    printf("  valve <0|1>       Manual valve control\n");
    printf("  wifi              Show current WiFi credentials\n");
    printf("  wifi <ssid> <pw>  Set WiFi credentials and reconnect\n");
    printf("  wifistat          Show WiFi connection status\n");
    printf("  help              Show this list\n");
    printf("================================\n\n");
}

static void print_info() {
    printf("\n--- Sensor Readings ---\n");
    printf("  CO2:      %d ppm\n", co2);
    printf("  Temp:     %d C\n",   temp);
    printf("  RH:       %d %%\n",  rh);
    printf("  Pressure: %.2f Pa\n", pressure);
    printf("  Fan:      %d %%\n",  speed);
    printf("  Setpoint: %d ppm\n", setpoint);
    printf("-----------------------\n\n");
}

void terminal_task(void *param) {
    char    buf[64];
    uint8_t pos = 0;

    vTaskDelay(pdMS_TO_TICKS(2000));
    printf("\nCO2 Controller ready. Type 'help' for commands.\n> ");

    while (true) {
        int c = getchar_timeout_us(10000);
        if (c == PICO_ERROR_TIMEOUT) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }

        if (c == '\b' || c == 127) {
            if (pos > 0) {
                pos--;
                printf("\b \b");
            }
            continue;
        }


        if (c == '\r' || c == '\n') {
            buf[pos] = '\0'; pos = 0;
            printf("\n");
            if (buf[0] == '\0') { printf("> "); continue; }

            if (strncmp(buf, "sp ", 3) == 0) {
                int val = atoi(buf + 3);
                if (val < MIN_SETPOINT || val > MAX_SETPOINT) {
                    printf("  [!] %d out of range (%d-%d). Ignored.\n",
                           val, MIN_SETPOINT, MAX_SETPOINT);
                } else {
                    uint16_t new_sp = sanitise_setpoint((uint16_t)val);
                    if (new_sp != (uint16_t)val)
                        printf("  [!] snapped to grid -> %u ppm\n", new_sp);
                    taskENTER_CRITICAL();
                    setpoint = new_sp; setpoint_temp = new_sp;
                    manual_override = false;
                    taskEXIT_CRITICAL();
                    printf("  Setpoint -> %u ppm\n", new_sp);
                    xEventGroupSetBits(co2EventGroup,
                        CO2_CHANGE_BIT_EEPROM | CO2_CHANGE_BIT_LCD);
                }
            }
            else if (strcmp(buf, "info") == 0) { print_info(); }
            else if (strncmp(buf, "fan ", 4) == 0) {
                int pct = atoi(buf + 4);
                int reg, pct_out;
                if      (pct == 0)  { reg = 0;    pct_out = 0;   }
                else if (pct <= 50) { reg = 500;  pct_out = 50;  }
                else                { reg = 1000; pct_out = 100; }
                taskENTER_CRITICAL();
                manual_fan_value      = reg;
                speed                 = pct_out;
                manual_override       = true;
                manual_override_timer = xTaskGetTickCount();
                taskEXIT_CRITICAL();
                printf("  Fan -> %d%% (manual, %ds)\n", pct_out, MANUAL_OVERRIDE_MS/1000);
            }
            else if (strncmp(buf, "valve ", 6) == 0) {
                int v = atoi(buf + 6);
                taskENTER_CRITICAL();
                manual_valve_value    = (v != 0) ? 1 : 0;
                manual_override       = true;
                manual_override_timer = xTaskGetTickCount();
                taskEXIT_CRITICAL();
                printf("  Valve %s (manual, %ds)\n",
                       v ? "OPEN" : "CLOSED", MANUAL_OVERRIDE_MS/1000);
            }
            else if (strcmp(buf, "help") == 0) { print_help(); }
            else if (strcmp(buf, "wifi") == 0) {
                printf("  SSID: '%s'\n", SSID_WIFI[0] ? SSID_WIFI : "(not set)");
                printf("  PASS: '%s'\n", PASS_WIFI[0] ? PASS_WIFI : "(not set)");
            }
            else if (strncmp(buf, "wifi ", 5) == 0) {
                char *args  = buf + 5;
                char *space = strchr(args, ' ');
                if (!space || strlen(args) == 0) {
                    printf("  Usage: wifi <ssid> <password>\n");
                } else {
                    *space = '\0';
                    char *new_ssid = args, *new_pass = space + 1;
                    if (!strlen(new_ssid) || !strlen(new_pass)) {
                        printf("  Usage: wifi <ssid> <password>\n");
                    } else {
                        strncpy(SSID_WIFI, new_ssid, sizeof(SSID_WIFI)-1);
                        SSID_WIFI[sizeof(SSID_WIFI)-1] = '\0';
                        strncpy(PASS_WIFI, new_pass, sizeof(PASS_WIFI)-1);
                        PASS_WIFI[sizeof(PASS_WIFI)-1] = '\0';
                        printf("  Credentials updated: SSID='%s'\n", SSID_WIFI);
                        printf("  Saving and reconnecting...\n");
                        xEventGroupSetBits(wifiEventGroup, WIFI_CHANGE_BIT_EEPROM);
                    }
                }
            }
            else if (strcmp(buf, "wifistat") == 0) {
                printf("  WiFi: %s\n", wifi_connected ? "CONNECTED" : "DISCONNECTED");
                printf("  SSID: '%s'\n", SSID_WIFI[0] ? SSID_WIFI : "(not set)");
            }
            else { printf("  Unknown: '%s'. Type 'help'.\n", buf); }

            printf("> ");
        } else {

            if (pos < sizeof(buf) - 1) {
                buf[pos++] = (char)c;
                putchar(c);
            }
        }
    }
}

// ---------------------------------------------------------------
// modbus_task

#define MAX_INJECT_MS 10000  // hard cap on valve-open time

void modbus_task(void *param) {
    auto uart{std::make_shared<PicoOsUart>(
        UART_NR, UART_TX_PIN, UART_RX_PIN, BAUD_RATE, STOP_BITS)};
    auto rtu{std::make_shared<ModbusClient>(uart)};

    ModbusRegister mb_co2       (rtu, 240, 256);
    ModbusRegister mb_rh        (rtu, 241, 256);
    ModbusRegister mb_temp      (rtu, 241, 257);
    ModbusRegister mb_fanSpeed  (rtu,   1,   0);
    ModbusRegister mb_fanCounter(rtu,   1,   1);

    bool    fan_running    = false;
    uint8_t fan_zero_count = 0;

    int        inject_state = 0;
    TickType_t inject_timer = 0;

    int last_co2_reported = -1;

    vTaskDelay(pdMS_TO_TICKS(2000));

    while (true) {


        {
            int remote_sp = 0;
            if (xQueueReceive(setpoint_q, &remote_sp, 0) == pdTRUE) {
                if (remote_sp >= MIN_SETPOINT && remote_sp <= MAX_SETPOINT) {
                    uint16_t new_sp = sanitise_setpoint((uint16_t)remote_sp);
                    taskENTER_CRITICAL();
                    setpoint = new_sp; setpoint_temp = new_sp;
                    manual_override = false;
                    taskEXIT_CRITICAL();
                    printf("Remote setpoint -> %u ppm\n", new_sp);
                    xEventGroupSetBits(co2EventGroup,
                        CO2_CHANGE_BIT_EEPROM | CO2_CHANGE_BIT_LCD);
                }
            }
        }


        taskENTER_CRITICAL();
        bool       cur_override = manual_override;
        TickType_t cur_timer    = manual_override_timer;
        int        cur_fan      = manual_fan_value;
        int        cur_valve    = manual_valve_value;
        taskEXIT_CRITICAL();

        if (cur_override) {
            if ((xTaskGetTickCount() - cur_timer) >= pdMS_TO_TICKS(MANUAL_OVERRIDE_MS)) {
                taskENTER_CRITICAL();
                manual_override = false; manual_fan_value = -1; manual_valve_value = -1;
                taskEXIT_CRITICAL();
                printf("[MB] manual override expired\n");
            } else {
                if (cur_fan >= 0) {
                    mb_fanSpeed.write((uint16_t)cur_fan);
                    fan_running = (cur_fan > 0);
                    taskENTER_CRITICAL(); manual_fan_value = -1; taskEXIT_CRITICAL();
                }
                if (cur_valve >= 0) {
                    gpio_put(valve, cur_valve);
                    taskENTER_CRITICAL(); manual_valve_value = -1; taskEXIT_CRITICAL();
                }
            }
        }

        // ---- Read sensors ---------------------------------------
        uint16_t co2_raw  = mb_co2.read();
        uint16_t rh_raw   = mb_rh.read();
        uint16_t temp_raw = mb_temp.read();
        uint16_t pulses   = mb_fanCounter.read();

        if (co2_raw  > 0) co2  = (int)co2_raw;
        if (rh_raw   > 0) rh   = (int)rh_raw / 10;
        if (temp_raw > 0) temp = (int)(int16_t)temp_raw / 10;


        if (pulses > 0) {
            fan_running = true; fan_zero_count = 0;
        } else {
            if (++fan_zero_count >= 2) { fan_running = false; fan_zero_count = 2; }
        }

        pressure = read_pressure_sdp610();


        if (co2 != last_co2_reported) {
            last_co2_reported = co2;
            xEventGroupSetBits(co2EventGroup, CO2_CHANGE_BIT_LCD);
        }

        if (co2 == 0) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }

        taskENTER_CRITICAL(); cur_override = manual_override; taskEXIT_CRITICAL();
        if (cur_override) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }

        // injection state
        if (inject_state == 1) {
            if ((xTaskGetTickCount() - inject_timer) >= pdMS_TO_TICKS(2000)) {
                gpio_put(valve, 0);
                inject_timer = xTaskGetTickCount();
                inject_state = 2;
                printf("[MB] valve closed, stabilising\n");
            }
            vTaskDelay(pdMS_TO_TICKS(100)); continue;
        }

        if (inject_state == 2) {
            if (co2 >= (int)setpoint) {
                inject_state = 0;
                printf("[MB] setpoint reached during stabilise wait\n");
            } else if ((xTaskGetTickCount() - inject_timer) >= pdMS_TO_TICKS(15000)) {
                inject_state = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        // ---- Safety --------------------------------------------
        if (co2 > CO2_LIMIT) {
            if (!fan_running || speed != 100) {
                mb_fanSpeed.write(1000);
                speed = 100; fan_running = true; fan_zero_count = 0;
                gpio_put(valve, 0); inject_state = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        // ventilate
        if (co2 > (int)(setpoint + OFFSET)) {
            if (!fan_running) {
                mb_fanSpeed.write(500);
                speed = 50; fan_running = true; fan_zero_count = 0;
                gpio_put(valve, 0); inject_state = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        // the target
        if (co2 <= (int)setpoint && fan_running) {
            mb_fanSpeed.write(0);
            speed = 0; fan_running = false; fan_zero_count = 0;
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        // hysteresis
        if (co2 > (int)setpoint && co2 <= (int)(setpoint + OFFSET)) {
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        // injection
        if (!fan_running && inject_state == 0 && co2 < (int)(setpoint - OFFSET)) {
            printf("[MB] injecting: co2=%d target=%d\n", co2, (int)setpoint);
            gpio_put(valve, 1);
            inject_timer = xTaskGetTickCount();
            inject_state = 1;
            vTaskDelay(pdMS_TO_TICKS(100)); continue;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ---------------------------------------------------------------
// da main

int main() {
    stdio_init_all();

    setpoint_q    = xQueueCreate(QUEUE_SIZE, sizeof(int));
    wifiCharPos_q = xQueueCreate(QUEUE_SIZE, sizeof(wifi_char_pos_str));
    gpio_data_q   = xQueueCreate(QUEUE_SIZE, sizeof(rotBtnData_str));
    gpio_action_q = xQueueCreate(QUEUE_SIZE, sizeof(gpio_t));

    wifiEventGroup  = xEventGroupCreate();
    co2EventGroup   = xEventGroupCreate();
    cloudEventGroup = xEventGroupCreate();
    cyw43_ready_sem = xSemaphoreCreateBinary();


    xTaskCreate(eeprom_task,   "EEPROM",   1024, nullptr, tskIDLE_PRIORITY + 1, nullptr);
    xTaskCreate(display_task,  "OLED",     1536, nullptr, tskIDLE_PRIORITY + 3, nullptr);
    xTaskCreate(terminal_task, "Terminal", 1024, nullptr, tskIDLE_PRIORITY + 2, nullptr);
    xTaskCreate(tls_task,      "Cloud",    6144, nullptr, tskIDLE_PRIORITY + 1, nullptr);
    xTaskCreate(modbus_task,   "Modbus",   1536, nullptr, tskIDLE_PRIORITY + 3, nullptr);
    xTaskCreate(gpio_task,     "GPIO",     1024, nullptr, tskIDLE_PRIORITY + 3, nullptr);

    vTaskStartScheduler();
    while (true);
}

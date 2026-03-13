
//VIIMEINEN VERSIO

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

extern "C" void vApplicationMallocFailedHook(void) {
    printf("*** OUT OF HEAP MEMORY ***\n");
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


static float read_pressure_sdp610() {
    uint8_t cmd = SDP610_CMD_TRIGGER;
    // Send measurement trigger command
    if (i2c_write_timeout_us(i2c1, PRESSURE_I2C_ADDR, &cmd, 1, false, 10000) < 0)
        return pressure; // return last known value on error
    vTaskDelay(pdMS_TO_TICKS(45)); // wait for measurement to complete
    uint8_t buf[3] = {0};
    // Read 3 bytes: 2 data + 1 CRC
    if (i2c_read_timeout_us(i2c1, PRESSURE_I2C_ADDR, buf, 3, false, 10000) < 0)
        return pressure;
    int16_t raw = (int16_t)((buf[0] << 8) | buf[1]);
    return (float)raw / SDP610_SCALE_FACTOR; // convert to Pascals
}

// ---------------------------------------------------------------
// WiFi

#define DEFAULT_SSID "MP-IOT"
#define DEFAULT_PASS "ID2vOcYrWi"

static volatile bool      wifi_connected    = false;
static bool               cyw43_initialized = false;
static SemaphoreHandle_t  cyw43_ready_sem   = nullptr;
SemaphoreHandle_t          i2c1_mutex        = nullptr; // shared I2C1 bus guard

static EventGroupHandle_t cloudEventGroup   = nullptr;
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
            xSemaphoreGive(cyw43_ready_sem); // unblock gpio_task even on failure
            return false;
        }
        cyw43_arch_enable_sta_mode();
        cyw43_initialized = true;
        xSemaphoreGive(cyw43_ready_sem); // signal gpio_task that cyw43 is ready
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

    // Fields: 1=CO2, 2=RH, 3=temp, 4=fan speed, 5=setpoint
    char body[256];
    int bn = snprintf(body, sizeof(body),
        "api_key=" API_KEY
        "&field1=%d"
        "&field2=%d"
        "&field3=%d"
        "&field4=%d"
        "&field5=%d",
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

    char REQUEST[256];
    snprintf(REQUEST, sizeof(REQUEST),
        "POST /talkbacks/" TALKBACK_ID "/commands/execute.json?api_key=" TALKBACK_KEY " HTTP/1.1\r\n"
        "Host: " TLS_CLIENT_SERVER "\r\n"
        "Connection: close\r\n"
        "\r\n");

    printf("[Cloud] Polling Talkback...\n");
    run_tls_client_test(NULL, 0, TLS_CLIENT_SERVER, REQUEST, timeout);
}

// ---------------------------------------------------------------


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
            pdFALSE, pdFALSE, 0);

        if (cbits & CLOUD_SEND_BIT) {
            xEventGroupClearBits(cloudEventGroup, CLOUD_SEND_BIT);
            if (!wifi_connected) {
                printf("[WiFi] Down, reconnecting...\n");
                wifi_connected = connect_to_wifi(SSID_WIFI, PASS_WIFI);
            }
            if (wifi_connected) {
                do_cloud_send();
                vTaskDelay(pdMS_TO_TICKS(3000));
            }
        }

        if (cbits & CLOUD_RECEIVE_BIT) {
            xEventGroupClearBits(cloudEventGroup, CLOUD_RECEIVE_BIT);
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

    // Load WiFi credentials and CO2 setpoint from EEPROM at boot
    readAtBoot(eeprom);
    setpoint      = sanitise_setpoint(setpoint); // clamp/snap loaded value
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
            // Signal tls_task to reconnect with new credentials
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

    xSemaphoreTake(i2c1_mutex, portMAX_DELAY);
    screen.welcome();
    xSemaphoreGive(i2c1_mutex);
    vTaskDelay(pdMS_TO_TICKS(2000));
    xSemaphoreTake(i2c1_mutex, portMAX_DELAY);
    screen.screenSelection();
    xSemaphoreGive(i2c1_mutex);

    while (true) {
        if (xQueueReceive(gpio_data_q, &msg, pdMS_TO_TICKS(20))) {
            current_screen = msg.screen_type;
            xSemaphoreTake(i2c1_mutex, portMAX_DELAY);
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
            xSemaphoreGive(i2c1_mutex);
        }

        if (xQueueReceive(wifiCharPos_q, &char_pos_X, pdMS_TO_TICKS(20))) {
            xSemaphoreTake(i2c1_mutex, portMAX_DELAY);
            screen.asciiCharSelection(char_pos_X.pos_x, char_pos_X.ch);
            xSemaphoreGive(i2c1_mutex);
        }

        if (xEventGroupWaitBits(co2EventGroup,
                CO2_CHANGE_BIT_LCD, pdTRUE, pdFALSE, pdMS_TO_TICKS(20))
                & CO2_CHANGE_BIT_LCD) {
            if (current_screen == INFO_SCR) {
                xSemaphoreTake(i2c1_mutex, portMAX_DELAY);
                screen.info(co2, temp, rh, (int)pressure, setpoint);
                xSemaphoreGive(i2c1_mutex);
            }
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
    gpio_set_irq_enabled             (ok_btn,   GPIO_IRQ_EDGE_FALL, true);
    gpio_set_irq_enabled             (back_btn, GPIO_IRQ_EDGE_FALL, true);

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
            setpoint_temp = setpoint; // discard any unsaved setpoint edit
            xQueueSend(gpio_data_q, &rot_btn_data, 0);
            break;

        case OK_PRESS:
            if ((now - last_ok_tick) < pdMS_TO_TICKS(DEBOUNCE_MS)) break;
            last_ok_tick = now;
            if (rot_btn_data.screen_type == SELECTION_SCR) {
                // Navigate to selected sub-screen
                rot_btn_data.screen_type =
                    (selection_screen_option == 0) ? INFO_SCR :
                    (selection_screen_option == 1) ? SET_CO2_SCR :
                                                     WIFI_CONF_SCR;
                if (selection_screen_option == 1) setpoint_temp = setpoint;
                xQueueSend(gpio_data_q, &rot_btn_data, 0);
            } else if (rot_btn_data.screen_type == SET_CO2_SCR) {
                // Confirm new setpoint, save to EEPROM and update display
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

// ---------------------------------------------------------------
// Manual override state

static volatile bool       manual_override       = false;
static volatile TickType_t manual_override_timer = 0;
#define MANUAL_OVERRIDE_MS 30000

static volatile int manual_fan_value   = -1;
static volatile int manual_valve_pulse = -1; // seconds: 1 only

// ---------------------------------------------------------------
// terminal_task

static void print_help() {
    printf("\nCO2 Controller Commands\n");
    printf("  sp <ppm>          Set CO2 setpoint (%d-%d, step %d)\n",
           MIN_SETPOINT, MAX_SETPOINT, SP_STEP);
    printf("  dec <ppm>         Decrement CO2 reading by value (e.g. 'dec 1.0')\n");
    printf("  info              Show current sensor readings\n");
    printf("  fan <%%>           Manual fan speed (0,25,50,75,100) for %ds\n",
           MANUAL_OVERRIDE_MS/1000);
    printf("  valve 1           Manual valve pulse: 1s open then 30s stabilise\n");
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
            if (pos > 0) { pos--; printf("\b \b"); }
            continue;
        }

        if (c == '\r' || c == '\n') {
            buf[pos] = '\0'; pos = 0;
            printf("\n");
            if (buf[0] == '\0') { printf("> "); continue; }

            // --- sp: set CO2 setpoint ---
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
            else if (strncmp(buf, "dec ", 4) == 0) {
                float rate = atof(buf + 4);
                if (rate < 0.0f || rate > 500.0f) {
                    printf("  [!] dec value must be 0.0 - 500.0 ppm\n");
                } else {
                    taskENTER_CRITICAL();
                    int new_co2 = co2 - (int)rate;
                    if (new_co2 < 200) new_co2 = 200; // never below 200 ppm
                    co2 = new_co2;
                    taskEXIT_CRITICAL();
                    printf("  CO2 decremented by %.1f -> %d ppm\n", rate, co2);
                    xEventGroupSetBits(co2EventGroup, CO2_CHANGE_BIT_LCD);
                }
            }
            else if (strcmp(buf, "info") == 0) { print_info(); }
            else if (strncmp(buf, "fan ", 4) == 0) {
                int pct = atoi(buf + 4);
                int reg, pct_out;
                if      (pct <= 0)  { reg = 0;    pct_out = 0;   }
                else if (pct <= 25) { reg = 250;  pct_out = 25;  }
                else if (pct <= 50) { reg = 500;  pct_out = 50;  }
                else if (pct <= 75) { reg = 750;  pct_out = 75;  }
                else                { reg = 1000; pct_out = 100; }
                taskENTER_CRITICAL();
                manual_fan_value      = reg;
                speed                 = pct_out;
                manual_override       = true;
                manual_override_timer = xTaskGetTickCount(); // start 30s timeout
                taskEXIT_CRITICAL();
                printf("  Fan -> %d%% (manual, %ds timeout)\n",
                       pct_out, MANUAL_OVERRIDE_MS/1000);
            }
            else if (strncmp(buf, "valve ", 6) == 0) {
                int secs = atoi(buf + 6);
                if (secs != 1) {
                    printf("  [!] valve only accepts 1 (1 second pulse). e.g. 'valve 1'\n");
                } else {
                    taskENTER_CRITICAL();
                    manual_valve_pulse    = 1;
                    manual_override       = true;
                    manual_override_timer = xTaskGetTickCount();
                    taskEXIT_CRITICAL();
                    printf("  Valve: 1s pulse requested, 30s stabilise after\n");
                }
            }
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
            else if (strcmp(buf, "help") == 0) { print_help(); }
            else { printf("  Unknown: '%s'. Type 'help'.\n", buf); }

            printf("> ");
        } else {
            if (pos < sizeof(buf) - 1) { buf[pos++] = (char)c; putchar(c); }
        }
    }
}

// ---------------------------------------------------------------
// modbus_task

void modbus_task(void *param) {
    auto uart{std::make_shared<PicoOsUart>(
        UART_NR, UART_TX_PIN, UART_RX_PIN, BAUD_RATE, STOP_BITS)};
    auto rtu{std::make_shared<ModbusClient>(uart)};

    // Sensor and actuator Modbus registers
    ModbusRegister mb_co2      (rtu, 240, 256); // Vaisala GMP252 CO2
    ModbusRegister mb_rh       (rtu, 241, 256); // Vaisala HMP60 RH
    ModbusRegister mb_temp     (rtu, 241, 257); // Vaisala HMP60 temperature
    ModbusRegister mb_fanSpeed (rtu,   1,   0); // Produal MIO 12-V fan speed

    bool fan_running  = false;

    int        inject_state = 0;
    TickType_t inject_timer = 0;

    int        valve_pulse_state = 0;
    TickType_t valve_pulse_timer = 0;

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

        if (valve_pulse_state == 1) {
            if ((xTaskGetTickCount() - valve_pulse_timer) >= pdMS_TO_TICKS(1000)) {
                gpio_put(valve, 0);
                valve_pulse_timer = xTaskGetTickCount();
                valve_pulse_state = 2;
                printf("[MB] manual valve closed after 1s\n");
            }
        }
        else if (valve_pulse_state == 2) {
            if ((xTaskGetTickCount() - valve_pulse_timer) >= pdMS_TO_TICKS(30000)) {
                valve_pulse_state = 0;
                printf("[MB] manual valve stabilise done\n");
            }
        }

        {
            taskENTER_CRITICAL();
            int req = manual_valve_pulse;
            if (req > 0) manual_valve_pulse = -1;
            taskEXIT_CRITICAL();

            if (req == 1) {
                if (valve_pulse_state == 0 && inject_state == 0) {
                    gpio_put(valve, 1); // open valve
                    valve_pulse_timer = xTaskGetTickCount();
                    valve_pulse_state = 1;
                    printf("[MB] manual valve open for 1s\n");
                } else {
                    printf("[MB] valve busy (inject_state=%d pulse_state=%d), ignored\n",
                           inject_state, valve_pulse_state);
                }
            }
        }

        {
            taskENTER_CRITICAL();
            bool       cur_override = manual_override;
            TickType_t cur_timer    = manual_override_timer;
            int        cur_fan      = manual_fan_value;
            taskEXIT_CRITICAL();

            if (cur_override) {
                if ((xTaskGetTickCount() - cur_timer) >= pdMS_TO_TICKS(MANUAL_OVERRIDE_MS)) {
                    taskENTER_CRITICAL();
                    manual_override  = false;
                    manual_fan_value = -1;
                    taskEXIT_CRITICAL();
                    printf("[MB] manual override expired\n");
                } else if (cur_fan >= 0) {
                    mb_fanSpeed.write((uint16_t)cur_fan);
                    fan_running = (cur_fan > 0);
                    taskENTER_CRITICAL();
                    manual_fan_value = -1;
                    taskEXIT_CRITICAL();
                }
            }
        }

        uint16_t co2_raw  = mb_co2.read();
        uint16_t rh_raw   = mb_rh.read();
        uint16_t temp_raw = mb_temp.read();

        taskENTER_CRITICAL();
        if (co2_raw  > 0) co2  = (int)co2_raw;
        if (rh_raw   > 0) rh   = (int)rh_raw / 10;
        if (temp_raw > 0) temp = (int)(int16_t)temp_raw / 10;
        taskEXIT_CRITICAL();

        if (xSemaphoreTake(i2c1_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            pressure = read_pressure_sdp610();
            xSemaphoreGive(i2c1_mutex);
        }

        if (co2 != last_co2_reported) {
            last_co2_reported = co2;
            xEventGroupSetBits(co2EventGroup, CO2_CHANGE_BIT_LCD);
        }

        if (co2 == 0) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }

        {
            taskENTER_CRITICAL();
            bool cur_override = manual_override;
            taskEXIT_CRITICAL();
            if (cur_override || valve_pulse_state != 0) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
        }

        // --- Injection state machine ---

        if (inject_state == 1) {
            if ((xTaskGetTickCount() - inject_timer) >= pdMS_TO_TICKS(1000)) {
                gpio_put(valve, 0); // close valve after 1s
                inject_timer = xTaskGetTickCount();
                inject_state = 2;
                printf("[MB] valve closed, stabilising 30s\n");
            }
            vTaskDelay(pdMS_TO_TICKS(100)); continue;
        }

        if (inject_state == 2) {
            if ((xTaskGetTickCount() - inject_timer) >= pdMS_TO_TICKS(30000)) {
                inject_state = 0;
                printf("[MB] stabilisation done\n");
            }
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        if (co2 > CO2_LIMIT) {
            if (!fan_running || speed != 100) {
                mb_fanSpeed.write(1000);
                speed = 100; fan_running = true;
                gpio_put(valve, 0); inject_state = 0;
                printf("[MB] SAFETY: CO2=%d > %d, fan 100%%\n", co2, CO2_LIMIT);
            }
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        if (co2 <= CO2_LIMIT && fan_running) {
            mb_fanSpeed.write(0);
            speed = 0; fan_running = false;
            printf("[MB] CO2 safe, fan off\n");
            vTaskDelay(pdMS_TO_TICKS(1000)); continue;
        }

        if (!fan_running && inject_state == 0 && co2 < (int)(setpoint - OFFSET)) {
            printf("[MB] injecting: co2=%d target=%d\n", co2, (int)setpoint);
            gpio_put(valve, 1); // open valve for 1s (closed in state 1)
            inject_timer = xTaskGetTickCount();
            inject_state = 1;
            vTaskDelay(pdMS_TO_TICKS(100)); continue;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ---------------------------------------------------------------
// main

int main() {
    stdio_init_all();

    // Create queues
    setpoint_q    = xQueueCreate(QUEUE_SIZE, sizeof(int));
    wifiCharPos_q = xQueueCreate(QUEUE_SIZE, sizeof(wifi_char_pos_str));
    gpio_data_q   = xQueueCreate(QUEUE_SIZE, sizeof(rotBtnData_str));
    gpio_action_q = xQueueCreate(QUEUE_SIZE, sizeof(gpio_t));

    wifiEventGroup  = xEventGroupCreate();
    co2EventGroup   = xEventGroupCreate();
    cloudEventGroup = xEventGroupCreate();
    cyw43_ready_sem = xSemaphoreCreateBinary();
    i2c1_mutex      = xSemaphoreCreateMutex();

    // Create tasks
    // Stack sizes chosen based on measured high-watermarks
    xTaskCreate(eeprom_task,   "EEPROM",   1024, nullptr, tskIDLE_PRIORITY + 1, nullptr);
    xTaskCreate(display_task,  "OLED",     1536, nullptr, tskIDLE_PRIORITY + 3, nullptr);
    xTaskCreate(terminal_task, "Terminal", 2048, nullptr, tskIDLE_PRIORITY + 2, nullptr);
    xTaskCreate(tls_task,      "Cloud",    6144, nullptr, tskIDLE_PRIORITY + 1, nullptr);
    xTaskCreate(modbus_task,   "Modbus",   4096, nullptr, tskIDLE_PRIORITY + 3, nullptr);
    xTaskCreate(gpio_task,     "GPIO",     1024, nullptr, tskIDLE_PRIORITY + 3, nullptr);

    vTaskStartScheduler();
    while (true);
}
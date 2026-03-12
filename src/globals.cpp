//
// Created by Milla Josefiina Juote on 26.2.2026.
//
#include "globals.h"

SemaphoreHandle_t  gpio_sem        = NULL;
QueueHandle_t      setpoint_q      = NULL;
QueueHandle_t      wifiCharPos_q   = NULL;
EventGroupHandle_t wifiEventGroup  = NULL;
EventGroupHandle_t co2EventGroup   = NULL;
TimerHandle_t      cloudSender_T   = NULL;
TimerHandle_t      cloudReceiver_T = NULL;

int     co2      = 0;
int     temp     = 0;
int     rh       = 0;
int     speed    = 0;
float   pressure = 0.0f;

uint16_t setpoint      = MIN_SETPOINT;
uint16_t setpoint_temp = MIN_SETPOINT;

uint selection_screen_option = 0;
uint wifi_screen_option      = 0;
bool isEditing               = false;

char SSID_WIFI[64] = {0};
char PASS_WIFI[64] = {0};

rotBtnData_str    rot_btn_data    = { BACK_PRESS, SELECTION_SCR };
wifi_char_pos_str wifi_char_pos_X = { 44, 32 };

QueueHandle_t gpio_action_q = NULL;
QueueHandle_t gpio_data_q   = NULL;
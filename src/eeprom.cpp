#include "eeprom.h"
#include <cstring>

// FIX: original used sizeof(buffer) = always 64, corrupting adjacent
// EEPROM cells. Now writes exactly MEM_ADDR_BYTES + length bytes.
bool writeEEPROM(const std::shared_ptr<PicoI2C>& eeprom,
                 uint16_t memAddr,
                 const uint8_t *data,
                 size_t length)
{
    if (length > MAX_DATA_BUFF) return false;

    uint8_t buffer[MEM_ADDR_BYTES + MAX_DATA_BUFF] = {0};
    buffer[0] = (memAddr >> ONE_BYTE) & MASK_0XFF;
    buffer[1] =  memAddr              & MASK_0XFF;
    memcpy(&buffer[2], data, length);

    size_t total = MEM_ADDR_BYTES + length;
    if (eeprom->write(EEPROM_ADDR, buffer, total) == (int)total) {
        vTaskDelay(pdMS_TO_TICKS(WRITE_CYCLE_TIME));
        return true;
    }
    return false;
}

bool readEEPROM(const std::shared_ptr<PicoI2C>& eeprom,
                uint16_t memAddr,
                uint8_t *data,
                size_t length)
{
    uint8_t addrBuffer[MEM_ADDR_BYTES];
    addrBuffer[0] = (memAddr >> ONE_BYTE) & MASK_0XFF;
    addrBuffer[1] =  memAddr              & MASK_0XFF;

    if (eeprom->write(EEPROM_ADDR, addrBuffer, MEM_ADDR_BYTES) != MEM_ADDR_BYTES)
        return false;
    if (eeprom->read(EEPROM_ADDR, data, length) != (int)length)
        return false;
    return true;
}

void readAtBoot(const std::shared_ptr<PicoI2C>& eeprom)
{
    char buff[MAX_DATA_BUFF] = {0};

    if (readEEPROM(eeprom, SSID_ADDR,
                   reinterpret_cast<uint8_t *>(buff), MAX_DATA_BUFF)) {
        buff[MAX_DATA_BUFF - 1] = '\0';
        strcpy(SSID_WIFI, buff);
        printf("SSID: %s\n", SSID_WIFI);
    } else {
        printf("Failed to read SSID.\n");
    }

    memset(buff, 0, sizeof(buff));
    if (readEEPROM(eeprom, PASS_ADDR,
                   reinterpret_cast<uint8_t *>(buff), MAX_DATA_BUFF)) {
        buff[MAX_DATA_BUFF - 1] = '\0';
        strcpy(PASS_WIFI, buff);
        printf("PASS: %s\n", PASS_WIFI);
    } else {
        printf("Failed to read PASS.\n");
    }

    // FIX: read exactly 2 bytes, not MAX_DATA_BUFF
    uint8_t setpointData[2] = {0, 0};
    if (readEEPROM(eeprom, CO2_SETPOINT_ADDR, setpointData, 2)) {
        setpoint = ((uint16_t)setpointData[0] << ONE_BYTE) | setpointData[1];
        printf("CO2 setpoint from EEPROM: %u\n", setpoint);
    } else {
        printf("Failed to read CO2 setpoint.\n");
    }
}
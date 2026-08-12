# Greenhouse CO₂ Controller System

An embedded IoT control system designed to monitor and automatically regulate CO₂ fertilisation levels in a greenhouse environment. 
Built for the LPCXpresso hardware platform using FreeRTOS, the system maintains target CO₂ setpoints via relay-controlled solenoid valves and streams telemetry data to the cloud.

- - -

#System Overview & Architecture

The system interfaces with environmental sensors via Modbus RTU, provides local configuration through a physical user interface, and publishes live metric streams to the cloud.

Microcontroller Platform: 
  LPCXpresso (NXP) running FreeRTOS.

Local User Interface: 
  16x2 Character LCD Display for real-time sensor readouts and settings.
  Rotary Encoder with Push Buttons for menu navigation and adjusting parameters.
  Persistent Storage: Local network settings and CO₂ setpoints are stored in internal EEPROM.

Sensors (Modbus RTU over UART @ 9600 bps):
  Vaisala GMP252: CO₂ concentration probe.
  Vaisala HMP60: Relative Humidity & Temperature sensor.
  Actuation: Relay control driving a CO₂ regulator solenoid valve.
  
Connectivity & Cloud Integration: 
  ESP-based Wi-Fi module transmitting data over MQTT to ThingSpeak.

- - -

#Cloud Telemetry (ThingSpeak)

Every 5 minutes, the controller formats and publishes the following payload parameters to ThingSpeak:

| Field | Parameter | Description |
| :--- | :--- | :--- |
| `field1` | CO₂ Level | Measured CO₂ in ppm|
| `field2` | Humidity | Relative Humidity (%)|
| `field3` | Temperature | Temperature (°C) |
| `field4` | Valve State | Valve opening percentage / duty status|
| `field5` | CO₂ Setpoint | Target CO₂ level set by user (ppm)|

- - -

#Simulation & Testing

The repository supports testing via an Arduino-based simulator. The simulator mimics the Vaisala Modbus sensors, models environmental CO₂ dissipation, and responds to solenoid GPIO signals, allowing software development and control loop tuning without physical greenhouse hardware.

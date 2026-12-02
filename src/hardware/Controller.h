#ifndef CONTROLLER_H
#define CONTROLLER_H

#include <FS.h>
#include "config.h"
#include <SPIFFS.h>
#include <Button.h>
#include <Arduino.h>
#include "marel.h"
#include "WIFI.h"
#include "Types.h"
#include "driver/gpio.h"  // ESP-IDF, o simplemente pinMode() en Arduino
#include <Preferences.h>
#include "EdgeBox_ESP_100.h"

enum ControllerState {
    IDLE,
    FEED_TOTE,
    WATER_FILLING,
    ICE_FILLING,
    TOTE_READY
};

enum class ToteState {
  IDLE,
  DISPENSING_ICE,
  SETTLING_ICE,       // Pause after ice: pumps off, scale settles
  DISPENSING_WATER,
  SETTLING_WATER,     // Pause after water: pumps off, scale settles
  WAITING_TOTE_ID,
  COMPLETED,
  PAUSED,
  CANCELED,
  ERROR
};

struct ToteContext {
  String toteId;        // lo captura operador después
  String lotNo;         // lo puedes pasar desde UI
  float targetIceKg = 0;
  float targetWaterKg = 0;

  float initialKg = NAN;     // peso al inicio (tote vacío o casi vacío)
  float lastKg = NAN;        // última lectura
  float iceKg = 0;           // peso de hielo realmente dispensado
  float waterKg = 0;         // peso de agua realmente dispensada

  unsigned long lastUpdateMs = 0;
};

extern tote_data currentTote;
static ToteState toteState = ToteState::IDLE;


class Controller {
private:
    EdgeBox_ESP_100 edgebox;
    ControllerState state = IDLE;

    const uint8_t outputs[3] = {WATER_PUMP, ICE_PUMP, ICE_STOP}; // Agregado ICE_STOP a los outputs para controlarlo también

    void setUpI2C();
    void setUpDevice();
    void resetStrapedpins();
    void setUpDigitalInputs();
    void setUpDigitalOutputs();
    
    
    public:
    // ~Controller();
    // Controller(/* args */);
    WIFI wifi;
    
    void init();
    bool setTare();
    void clearTare();
    void setUpIOS();
    void setUpRTC();
    void task();  // Process Modbus communication
    
    void loopOTA();
    void WiFiLoop();
    void reconnectWiFi();
    void resetWiFi();
    bool isWiFiConnected();
    float getWeight();
    bool isRTCConnected();
    ControllerState getState();
    void setState(ControllerState state);
    bool readDigitalInput(uint8_t input);
    void setupPinMode( uint8_t pin, gpio_mode_t mode);
    void writeDigitalOutput(uint8_t output, uint8_t value);
    void connectToWiFi(bool web_server, bool web_serial, bool OTA);
    void setUpWiFi(const char* ssid, const char* password, const char* hostname);
    bool hasIntervalPassed(uint32_t &previousMillis, uint32_t interval, bool to_min);
    void broadcastWeight(float weight);

    void DEBUG_M(const char *message) {
        char buffer[100];
        snprintf(buffer, sizeof(buffer), "[Controller]: %s", message);
        Serial.println(buffer);
    }

};

#endif

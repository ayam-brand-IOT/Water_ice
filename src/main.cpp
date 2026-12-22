#include "main.h"
#include "Settings.h"
#include "IceCompensation.h"
#include "Debug.h"
#include "NetLink.h"
#include "Outbox.h"
#include <esp_task_wdt.h>

Scheduler runner;
Controller controller;
TaskHandle_t detached_task;
ToteWebSocketClient wsClient;  // WebSocket client instance
BLEQRClient bleQRClient;       // BLE Central – connects to QR-Reader peripheral
extern bool early_init_ran;


// Function prototypes
void startICEPump();
void stopICEPump();
void onSettlingIce();
void onSettlingWater();

// Stages
Stage stage_1(2, initStage1, destroyStage1);
Stage stage_2(2, initStage2, destroyStage2);
Stage stage_3(2, initStage3, destroyStage3);

Task buttons_routine(20, TASK_FOREVER, &onButtonPressed);
Task ice_start_pulse(200, TASK_ONCE, []() {
  controller.writeDigitalOutput(ICE_PUMP, LOW);
  LOG_MAIN("Ice pump start pulse ended\n");
});
Task ice_stop_pulse(200, TASK_ONCE, []() {
  controller.writeDigitalOutput(ICE_STOP, LOW);
  LOG_MAIN("Ice pump stop pulse ended\n");
});
Task auto_stop_ice_routine(100, TASK_ONCE, []() {
  stopICEPump();
  LOG_MAIN("Ice pump turned off\n");
});
Task stop_water_routine(100, TASK_ONCE, []() {
  controller.writeDigitalOutput(WATER_PUMP, LOW);
  LOG_MAIN("Water pump turned off\n");
});

Task broadcast_weight_routine(200, TASK_FOREVER, []() {
  static float last_weight = 0;
  static uint32_t last_broadcast = 0;
  const uint32_t now = millis();

  const float current_weight = controller.getWeight();
  if (isnan(current_weight)) {
    LOG_MAIN("Weight reading is NaN, skipping broadcast\n");
    return;
  }
    const float DELTA = 0.02f;  // 20 g minimum change
    bool weight_changed = isnan(last_weight) || fabs(current_weight - last_weight) >= DELTA;
    bool time_elapsed   = (now - last_broadcast) >= 1000;

  if (weight_changed || time_elapsed) {
    last_weight = current_weight;
    last_broadcast = now;
    // Send weight via WebSocket instead of HTTP broadcast
    wsClient.sendWeight(current_weight);
  }
});

// ── Indicator tasks ────────────────────────────────────────────────────────────
// Ticks cada 250 ms; las distintas tasas de parpadeo se obtienen con módulo.
//   INDICATOR_1 = estado del sistema   INDICATOR_2 = estado BLE QR reader
Task indicator_task(250, TASK_FOREVER, []() {
  static uint8_t tick = 0;
  tick++;

  // ── INDICATOR_1: Estado del sistema ───────────────────────────────────
  uint8_t ind1 = LOW;
  switch (toteState) {
    case ToteState::IDLE:
      ind1 = LOW;                              // Apagado
      break;
    case ToteState::DISPENSING_ICE:
    case ToteState::DISPENSING_WATER:
      ind1 = (tick % 2) ? HIGH : LOW;          // Parpadeo rápido 500 ms
      break;
    case ToteState::SETTLING_ICE:
    case ToteState::SETTLING_WATER:
      ind1 = (tick % 4 < 2) ? HIGH : LOW;     // Parpadeo medio 1 s (bomba apagada, asentando)
      break;
    case ToteState::PAUSED:
      ind1 = (tick % 12 < 2) ? HIGH : LOW;    // Destello corto: pausado
      break;
    case ToteState::WAITING_TOTE_ID:
      ind1 = (tick % 8 < 4) ? HIGH : LOW;     // Parpadeo lento 1 s
      break;
    case ToteState::COMPLETED:
      ind1 = HIGH;                             // Encendido fijo
      break;
    case ToteState::CANCELED:
    case ToteState::ERROR: {                   // Triple flash + 2 s OFF
      uint8_t p = tick % 20;                  // Ciclo 5 s
      ind1 = (p < 6 && p % 2 == 0) ? HIGH : LOW;
      break;
    }
  }
  controller.writeDigitalOutput(INDICATOR_1, ind1);

  // ── INDICATOR_2: Estado BLE QR reader ─────────────────────────────
  uint8_t ind2 = LOW;
  switch (bleQRClient.getState()) {
    case BLEQRState::CONNECTED:
      ind2 = HIGH;                             // Encendido fijo: lector listo
      break;
    case BLEQRState::SCANNING:
    case BLEQRState::CONNECTING:
    case BLEQRState::LOST:
      ind2 = (tick % 8 < 4) ? HIGH : LOW;     // Parpadeo lento: buscando
      break;
    default:                                   // IDLE: apagado
      ind2 = LOW;
      break;
  }
  controller.writeDigitalOutput(INDICATOR_2, ind2);
});

button_action stop_btn          = {STOP, STOP_IO, onStop};
button_action start_btn         = {START, START_IO, onStart};
button_action manual_ice_btn    = {MANUAL_ICE, MANUAL_ICE_IO, onManualIce};
button_action manual_water_btn  = {MANUAL_WATER, MANUAL_WATER_IO, onManualWater};

Stage stages[] = {stage_1, stage_2, stage_3};
button_action buttons[] = { stop_btn, start_btn, manual_ice_btn, manual_water_btn };

uint32_t iceTimer = 0UL;
uint32_t waterTimer = 0UL;
tote_data tote = {0, 0, 0, 0, 0};
static ToteState pausedToteState = ToteState::IDLE;

void startICEPump() {
  controller.writeDigitalOutput(ICE_PUMP, HIGH);
  ice_start_pulse.restartDelayed(200);
}

void stopICEPump() {
  controller.writeDigitalOutput(ICE_STOP, HIGH);
  ice_stop_pulse.restartDelayed(200);
}

static const char* toteStateName(ToteState state) {
  switch (state) {
    case ToteState::DISPENSING_ICE: return "DISPENSING_ICE";
    case ToteState::DISPENSING_WATER: return "DISPENSING_WATER";
    case ToteState::SETTLING_ICE: return "SETTLING_ICE";
    case ToteState::SETTLING_WATER: return "SETTLING_WATER";
    case ToteState::WAITING_TOTE_ID: return "WAITING_TOTE_ID";
    case ToteState::COMPLETED: return "COMPLETED";
    case ToteState::PAUSED: return "PAUSED";
    case ToteState::CANCELED: return "CANCELED";
    case ToteState::ERROR: return "ERROR";
    case ToteState::IDLE:
    default: return "IDLE";
  }
}

static void pauseCurrentDispense() {
  pausedToteState = toteState;

  if (pausedToteState == ToteState::DISPENSING_ICE) {
    ice_start_pulse.cancel();
    controller.writeDigitalOutput(ICE_PUMP, LOW);
    stopICEPump();
  } else if (pausedToteState == ToteState::DISPENSING_WATER) {
    stop_water_routine.cancel();
    controller.writeDigitalOutput(WATER_PUMP, LOW);
  }

  toteState = ToteState::PAUSED;
  wsClient.sendStateChange("PAUSED");
  LOG_MAIN("Dispensing paused from %s\n", toteStateName(pausedToteState));
}

// ==================== Early tote ID ====================
// The reader is asked for the tote ID three times per cycle: once while the
// ice pours, once while the water pours and, if neither got it, every 3 s at
// WAITING_TOTE_ID as before. An ID read early is kept here and used the moment
// the cycle reaches WAITING_TOTE_ID, so the station no longer waits there.
// The weights are still saved first: the cycle order does not change.
static char earlyToteId[ID_SIZE] = "";
static bool askedDuringIce = false;
static bool askedDuringWater = false;

static void resetEarlyToteId() {
  earlyToteId[0] = '\0';
  askedDuringIce = false;
  askedDuringWater = false;
}

// States of a running cycle before WAITING_TOTE_ID: an ID read now is kept.
static bool cycleTakesEarlyId() {
  switch (toteState) {
    case ToteState::DISPENSING_ICE:
    case ToteState::SETTLING_ICE:
    case ToteState::DISPENSING_WATER:
    case ToteState::SETTLING_WATER:
    case ToteState::PAUSED:
      return true;
    default:
      return false;
  }
}

// One GET per phase, sent as soon as the reader is connected in that phase.
static void askReaderEarly(bool& asked, const char* phase) {
  if (asked || earlyToteId[0] != '\0' || !bleQRClient.isConnected()) return;
  bleQRClient.requestQR();
  asked = true;
  LOG_MAIN("Asking the reader for the tote ID during %s\n", phase);
}

// QR from the BLE reader. true = taken, so the reader gets its ACK and clears it.
static bool onReaderQR(const String& qr) {
  if (toteState == ToteState::WAITING_TOTE_ID) return setToteIdFromUI(qr);
  if (!cycleTakesEarlyId() || earlyToteId[0] != '\0') return false;
  if (qr.length() == 0 || qr.length() >= ID_SIZE) return false;

  strncpy(earlyToteId, qr.c_str(), ID_SIZE);
  earlyToteId[ID_SIZE - 1] = '\0';
  LOG_MAIN("Tote ID read early (%s): %s\n", toteStateName(toteState), earlyToteId);
  NetLink::event("qr_early id=%s at=%s", earlyToteId, toteStateName(toteState));
  wsClient.sendToteValidated(earlyToteId);  // the screen shows it found the tote
  return true;
}

static void resumePausedDispense() {
  const ToteState resumeState = pausedToteState;

  if (resumeState == ToteState::DISPENSING_ICE) {
    startICEPump();
  } else if (resumeState == ToteState::DISPENSING_WATER) {
    controller.writeDigitalOutput(WATER_PUMP, HIGH);
  } else {
    LOG_MAIN("No dispensing state saved; cannot resume\n");
    return;
  }

  pausedToteState = ToteState::IDLE;
  toteState = resumeState;
  wsClient.sendStateChange(toteStateName(toteState));
  LOG_MAIN("Dispensing resumed: %s\n", toteStateName(toteState));
}

// ==================== Robustness helpers ====================

// After a (re)connection the backend and browsers missed whatever happened
// while we were offline: tell them where the station is now.
static void resyncBackend() {
  wsClient.sendStateChange(toteStateName(toteState));
  wsClient.sendSettingsCurrent(
    Settings::getTargetIceKg(),
    Settings::getTargetWaterKg(),
    Settings::getMinWeight()
  );
}

// Restarts the board only when the station is idle (never mid-cycle) and
// something that should have recovered by itself did not.
static void healthCheck() {
  static uint32_t lastCheck = 0;
  const uint32_t now = millis();
  if (now - lastCheck < 1000) return;
  lastCheck = now;
  if (toteState != ToteState::IDLE || NetLink::otaActive() || now < 120000) return;

  const char* why = nullptr;
  // The BLE stack can get wedged after failed connection attempts (it keeps
  // scanning and never reconnects): a restart clears it. Not more often than
  // every ~8 min, in case the reader is simply switched off.
  if (bleQRClient.downForMs() > 150000 && now > 480000)  why = "ble_down_150s";
  else if (now - bleQRClient.taskBeatMs() > 45000) {
    static char buf[40];
    snprintf(buf, sizeof(buf), "ble_task_stuck@%s", bleQRClient.stepName());
    why = buf;
  }
  else if (now - NetLink::netBeatMs() > 120000)          why = "net_task_stuck";
  else if (now - NetLink::httpBeatMs() > 180000)         why = "http_task_stuck";
  else if (NetLink::wifiDownForMs() > 15UL * 60 * 1000)  why = "wifi_down_15min";
  if (!why) return;

  LOG_ERR("Health check failed (%s): restarting\n", why);
  NetLink::noteRestart(why);
  delay(200);
  ESP.restart();
}

// Last line of defence: if the control loop ever hangs for 15 s the board
// resets (outputs start LOW and setup() sends the ice machine a STOP pulse).
static void enableControlWatchdog() {
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = 15000;
  cfg.idle_core_mask = (1 << 0);   // keep watching IDLE0, like the default config
  cfg.trigger_panic = true;
  esp_task_wdt_reconfigure(&cfg);
  enableLoopWDT();
}

void setup() {
  // Outputs first (all LOW), then make sure the ice machine is stopped: after
  // a reset in the middle of a dispense the auger would otherwise keep going
  // until the network came up (the old code pulsed STOP only at the end).
  controller.init();
  controller.writeDigitalOutput(ICE_STOP, HIGH);
  delay(500);
  controller.writeDigitalOutput(ICE_STOP, LOW);

  Settings::load();  // Load persisted ice/water/min-weight targets from NVS
  Outbox::begin();   // Backend records still waiting to be sent (survive reboots)

  for (auto &b : buttons) b.button.begin();
  controller.setUpIOS();

  // Network: starts in the background. The station runs with or without it.
  controller.setUpWiFi(U_SSID, U_PASS, "tote-inbound");
  controller.connectToWiFi(/* web_server */ true, /* web_serial */ true, /* OTA */ true);
  wsClient.begin(BACKEND_HOST, BACKEND_WS_PORT, "/esp32");
  wsClient.setMessageCallback(onWebSocketMessage);
  NetLink::begin();

  // BLE QR client – own task; QR codes reach this loop through bleQRClient.poll()
  // ("QR-Reader" peripheral)
  bleQRClient.begin([](const String& qr) -> bool {
    LOG_BLE("[BLE-QR] QR received via BLE: %s\n", qr.c_str());
    return onReaderQR(qr);  // true = taken -> BLEQRClient sends the ACK
  });

  runner.init();
  runner.addTask(buttons_routine);
  runner.addTask(ice_start_pulse);
  runner.addTask(ice_stop_pulse);
  runner.addTask(auto_stop_ice_routine);
  runner.addTask(stop_water_routine);
  runner.addTask(broadcast_weight_routine);
  runner.addTask(indicator_task);
  buttons_routine.enable();
  broadcast_weight_routine.enable();
  indicator_task.enable();

  controller.setupPinMode(AO_0, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)AO_0, HIGH);

  enableControlWatchdog();
  LOG_MAIN("Starting... (%s)\n", FW_NET_VERSION);
}

void loop() {
  delay(20);
  controller.task();          // Process Modbus communication
  wsClient.pollIncoming();    // Backend messages (received by the network task)
  bleQRClient.poll();         // QR codes (received by the BLE task)
  runner.execute();

  handleToteState();

  if (wsClient.takeResyncRequest()) resyncBackend();
  healthCheck();
}

void handleToteState(){
    switch (toteState) {
    case ToteState::IDLE:
      // Wait for start command (button)
      onIDLE();
      break;
    
    case ToteState::DISPENSING_ICE:
      onIceFilling();
      break;

    case ToteState::SETTLING_ICE:
      onSettlingIce();
      break;

    case ToteState::DISPENSING_WATER:
      onWaterFilling();
      break;

    case ToteState::SETTLING_WATER:
      onSettlingWater();
      break;

    case ToteState::WAITING_TOTE_ID:
      onWaitingToteID();
      break;

    case ToteState::COMPLETED:
      onToteReady();
      break;

    case ToteState::PAUSED:
      break;

    case ToteState::CANCELED:
      onCanceled();
      break;

    case ToteState::ERROR:
      // TODO: show error, wait for intervention
      break;
  }
}


// communicationTask() was replaced by NetLink (net + http tasks on core 0).

void onWaterFilling() {
  // Init stage 2 (was stage 1 before)
  if (stage_2.getCurrentStep() == 0) {
    stage_2.init();
    stage_2.nextStep();
    wsClient.sendStateChange("DISPENSING_WATER");
  }

  else if (stage_2.getCurrentStep() == 1){
    askReaderEarly(askedDuringWater, "water");
    const float current_weight = controller.getWeight();

    if (current_weight < Settings::getTargetWaterKg()) {
      // Target weight not reached yet
      static uint32_t lastPrint = 0;
      if (millis() - lastPrint > 500) {
        LOG_MAIN("Water: %.2f / %.2f kg\r", current_weight, Settings::getTargetWaterKg());
        lastPrint = millis();
      }
      return;
    }
    LOG_MAIN("\u2713 Target water weight reached: %.2f kg\n", current_weight);
    stage_2.nextStep();
  }

  if (stage_2.getCurrentStep() == 2) {
    stage_2.destroy();
    // Pause before ID: let residual water/scale motion settle.
    toteState = ToteState::SETTLING_WATER;
    LOG_MAIN("Transitioning to SETTLING_WATER (%lu ms debounce)\n", (unsigned long)DISPENSE_SETTLING_MS);
  }
}

void onIceFilling() {
  // Init stage 1 (ice is first now)
  if (stage_1.getCurrentStep() == 0) {
    stage_1.init();
    stage_1.nextStep();
    wsClient.sendStateChange("DISPENSING_ICE");
  }

  else if (stage_1.getCurrentStep() == 1){
    askReaderEarly(askedDuringIce, "ice");
    const float current_weight = controller.getWeight();

    if (!IceCompensation::shouldRequestStop(current_weight)) {
      // Target weight not reached yet
      static uint32_t lastPrint = 0;
      if (millis() - lastPrint > 500) {
        LOG_MAIN("Ice: %.2f / %.2f kg (stop at %.2f kg)\r",
                 current_weight,
                 Settings::getTargetIceKg(),
                 IceCompensation::getStopThresholdKg());
        lastPrint = millis();
      }
      return;
    }
    IceCompensation::recordStopRequest(current_weight);
    LOG_MAIN("Predictive ice stop threshold reached: %.2f kg\n", current_weight);
    stage_1.nextStep();
  }

  if (stage_1.getCurrentStep() == 2) {
    stage_1.destroy();
    // Pause before water: let residual ice finish falling
    toteState = ToteState::SETTLING_ICE;
    LOG_MAIN("Transitioning to SETTLING_ICE (%lu ms debounce)\n", (unsigned long)DISPENSE_SETTLING_MS);
  }
}

void onSettlingIce() {
  static uint32_t settleStart = 0;
  if (settleStart == 0) {
    settleStart = millis();
    wsClient.sendStateChange("SETTLING_ICE");
    LOG_MAIN("Settling: waiting %lu ms for residual ice to stop falling...\n", (unsigned long)DISPENSE_SETTLING_MS);
  }
  if (millis() - settleStart >= DISPENSE_SETTLING_MS) {
    settleStart = 0;  // reset for next cycle
    const float ice_settled = controller.getWeight();
    LOG_MAIN("Ice dispensed: %.2f kg\n", ice_settled);
    IceCompensation::learnFromSettledWeight(ice_settled);

    tote.ice_kg = ice_settled;  // Solo el hielo (TARE ya eliminó el peso del tote)

    // Send ice dispensed value to frontend
    wsClient.sendIceDispensed(tote.ice_kg);
    toteState = ToteState::DISPENSING_WATER;
    LOG_MAIN("Transitioning to DISPENSING_WATER\n");
  }
}

void onSettlingWater() {
  static uint32_t settleStart = 0;
  if (settleStart == 0) {
    settleStart = millis();
    wsClient.sendStateChange("SETTLING_WATER");
    LOG_MAIN("Settling: waiting %lu ms for water/scale to settle...\n", (unsigned long)DISPENSE_SETTLING_MS);
  }
  if (millis() - settleStart >= DISPENSE_SETTLING_MS) {
    settleStart = 0;
    const float water_settled = controller.getWeight();
    LOG_MAIN("Water filled after settling: %.2f kg\n", water_settled);

    tote.water_kg = water_settled;
    wsClient.sendWaterDispensed(tote.water_kg);

    toteState = ToteState::WAITING_TOTE_ID;
    wsClient.sendStateChange("WAITING_TOTE_ID");
    LOG_MAIN("Transitioning to WAITING_TOTE_ID\n");
  }
}

void onToteReady() {
  // Init stage 3
  if (stage_3.getCurrentStep() == 0) {
    stage_3.init();
    stage_3.nextStep();
    wsClient.sendToteCompleted(tote.id);
  }

  if (stage_3.getCurrentStep() == 1) {
    delay(1000);
    LOG_MAIN("Tote completed and sent!\n");
    stage_3.nextStep();
  }

  if (stage_3.getCurrentStep() == 2) {
    stage_3.destroy();
    // Return to IDLE to wait for next tote
    toteState = ToteState::IDLE;
    wsClient.sendStateChange("IDLE");
    LOG_MAIN("\n=== Ready for next tote ===\n");
  }
}

void onButtonPressed() {
  handleInputs();
  readButtonTypeFromSerial(); // Read button type from serial input
}

void initStage1() {
  LOG_MAIN("\n=== Stage 1: Dispensing Ice ===\n");
  IceCompensation::resetCycle();
  // Save initial weight to calculate delta (workaround if TARE doesn't work)
  tote.tote_kg = controller.getWeight();
  LOG_MAIN("Initial weight saved: %.2f kg\n", tote.tote_kg);
  controller.setTare();  // Try TARE anyway
  startICEPump();
}

void initStage2() {
  LOG_MAIN("\n=== Stage 2: Filling Water ===\n");

  controller.setTare();  // TARE again to zero after ice (if TARE works, initial_weight is ignored)
  controller.writeDigitalOutput(WATER_PUMP, HIGH);
}

void initStage3() {
  LOG_MAIN("Stage 3 Tote Ready\n");
 
}

void destroyStage1() {
  stopICEPump();

  LOG_MAIN("Ice dispensing completed\n");
  LOG_MAIN("Stage 1 destroyed\n");
}

void destroyStage2() {
  const float water_out_kg = controller.getWeight();

  LOG_MAIN("Water at stop request: %.2f kg\n", water_out_kg);

  tote.water_kg = water_out_kg;

  controller.writeDigitalOutput(WATER_PUMP, LOW);

  LOG_MAIN("Water filling completed\n");
  LOG_MAIN("Stage 2 destroyed\n");
} 

void destroyStage3() {
   // Reset the tare
  controller.clearTare();

  // Show all completed tote data
  LOG_MAIN("\n=== Tote Summary ===\n");
  LOG_MAIN("ID: %s\n",    tote.id);
  LOG_MAIN("Tote:  %.2f kg\n", (float)tote.tote_kg);
  LOG_MAIN("Ice:   %.2f kg\n", (float)tote.ice_kg);
  LOG_MAIN("Water: %.2f kg\n", (float)tote.water_kg);
  LOG_MAIN("Raw:   %.2f kg\n", (float)controller.getWeight());
  LOG_MAIN("===================\n\n");
  
  // Calculate raw_kg and water_kg
  float raw_kg = controller.getWeight();
  
  // Send data to backend with POST
  // onCanceled() also runs this destroy step: a canceled cycle has no tote
  // ID and nothing to record (it used to send an empty record the backend
  // rejects).
  if (tote.id[0] == '\0') {
    LOG_MAIN("No tote ID (canceled cycle): nothing sent to the backend\n");
    tote = {};
    LOG_MAIN("Stage 3 destroyed\n");
    return;
  }

  bool success = createToteInBackend(
    tote.id,
    tote.tote_kg,
    tote.water_kg,
    tote.ice_kg,
    raw_kg
  );
  
  if (success) {
    LOG_MAIN("\u2713 Tote queued for backend (%lu pending)\n", (unsigned long)Outbox::size());
  } else {
    LOG_ERR("\u2717 Could not queue tote record (NVS)\n");
  }
  
  // Clear data for next tote
  tote = {0, 0, 0, 0, 0};
  LOG_MAIN("Stage 3 destroyed\n");
}

button_type handleInputs(button_type override){
  // iterate buttons
  for (auto &btn : buttons) {
    if (btn.button.released() || override == btn.type) {
      btn.handler();
      return btn.type;
    }
  }
  return NONE;
}

void onStart() {
  if (toteState == ToteState::DISPENSING_ICE || toteState == ToteState::DISPENSING_WATER) {
    pauseCurrentDispense();
    return;
  }

  if (toteState == ToteState::PAUSED) {
    resumePausedDispense();
    return;
  }

  if (toteState != ToteState::IDLE) {
    LOG_MAIN("Already in process\n");
    return;
  }

  const float current_weight = controller.getWeight();

  if(current_weight < Settings::getMinWeight()) {
    LOG_MAIN("Weight is too low to start\n");
    return;
  }

  LOG_MAIN("\n=== System Started ===\n");

  // Start with ice dispensing
  resetEarlyToteId();
  toteState = ToteState::DISPENSING_ICE;
  LOG_MAIN("Transitioning to DISPENSING_ICE\n");
}

void onStop() {
  LOG_MAIN("\n=== STOP pressed ===\n");
  pausedToteState = ToteState::IDLE;
  
  // Stop all pumps
  stopICEPump();
  controller.writeDigitalOutput(WATER_PUMP, LOW);
  auto_stop_ice_routine.cancel();
  stop_water_routine.cancel();
  
  // Cancel current process
  toteState = ToteState::CANCELED;
}

void onManualIce() {
  LOG_MAIN("Manual Ice\n");
  startICEPump();
  auto_stop_ice_routine.restartDelayed(5000);
}

void onManualWater() {
  LOG_MAIN("Manual Water\n");
  controller.writeDigitalOutput(WATER_PUMP, HIGH);
  stop_water_routine.restartDelayed(5000);
  
}

void readButtonTypeFromSerial() {
  if (Serial.available()) {
    const uint8_t buttonType = Serial.parseInt();

    if (buttonType >= 0 && buttonType < BTN_COUNT) { // Valid button types are 0 to 5
      LOG_MAIN("Button type received: %d\n", buttonType);
      handleInputs(static_cast<button_type>(buttonType));
    }
    else {
      LOG_MAIN("Invalid Button Type. Please enter a number between 0 and 5.\n");
    }
  }
}


void setToteID(const String& id) {
  if (id.length() >= ID_SIZE) {
    LOG_MAIN("Tote ID is too long\n");
    return;
  }

  strncpy(tote.id, id.c_str(), ID_SIZE);
  tote.id[ID_SIZE - 1] = '\0'; // Ensure null termination
  LOG_MAIN("Tote ID set to: %s\n", tote.id);
}

// Sets the cycle's tote ID and completes it. announce = tell the screen the
// tote was found (an ID read early already did).
static void completeWithToteId(const String& toteId, bool announce) {
  memset(tote.id, 0, sizeof(tote.id));
  toteId.substring(0, sizeof(tote.id)-1).toCharArray(tote.id, sizeof(tote.id));

  LOG_MAIN("Tote ID set to: %s\n", tote.id);

  if (announce) wsClient.sendToteValidated(tote.id);

  // Transition to COMPLETED
  toteState = ToteState::COMPLETED;
  wsClient.sendStateChange("COMPLETED");
}

bool setToteIdFromUI(const String& toteId) {
  if (toteState != ToteState::WAITING_TOTE_ID) {
    LOG_MAIN("Cannot set ID, not in WAITING_TOTE_ID state\n");
    return false;
  }
  completeWithToteId(toteId, true);
  return true;
}

// ==================== New Functions ====================

void onIDLE() {
  // In IDLE we wait for the START button
  // Nothing to do here, START button calls onStart()
}

void onWaitingToteID() {
  static uint32_t lastPrompt = 0;

  // Read while the ice or the water poured: use it now, no waiting.
  if (earlyToteId[0] != '\0') {
    const String id(earlyToteId);
    earlyToteId[0] = '\0';
    LOG_MAIN("Using the tote ID read early: %s\n", id.c_str());
    completeWithToteId(id, false);
    return;
  }

  // Show prompt every 3 seconds
  if (millis() - lastPrompt > 3000) {
    const bool bleReady = bleQRClient.isConnected();
    LOG_MAIN("\n╔════════════════════════════════════╗\n");
    LOG_MAIN("║   WAITING FOR TOTE ID              ║\n");
    LOG_MAIN("╠════════════════════════════════════╣\n");
    LOG_MAIN("║ Tote:  %.2f kg\n", tote.tote_kg);
    LOG_MAIN("║ Ice:   %.2f kg\n", tote.ice_kg);
    LOG_MAIN("║ Water: %.2f kg\n", tote.water_kg);
    LOG_MAIN("╠════════════════════════════════════╣\n");
    if (bleReady) {
      LOG_MAIN("║ [BLE]  QR-Reader conectado ✓       ║\n");
      LOG_MAIN("║        Leyendo QR automáticamente  ║\n");
    } else {
      LOG_MAIN("║ [BLE]  QR-Reader no conectado      ║\n");
    }
    LOG_MAIN("║ [WEB]  Captura con cámara del tel  ║\n");
    LOG_MAIN("╚════════════════════════════════════╝\n\n");

    // If BLE reader is connected, request the buffered QR every 3 s
    if (bleReady) {
      bleQRClient.requestQR();
    }

    lastPrompt = millis();
  }

  // Transition to COMPLETED is handled by setToteIdFromUI() (BLE or web path)
}

void onCanceled() {
  LOG_MAIN("Tote canceled, cleaning up...\n");
  pausedToteState = ToteState::IDLE;
  
  // Stop pumps
  stopICEPump();
  controller.writeDigitalOutput(WATER_PUMP, LOW);
  
  // Clear data
  tote = {0, 0, 0, 0, 0};
  resetEarlyToteId();
  controller.setTare();
  
  // Reset stages
  stage_1.destroy();
  stage_2.destroy();
  stage_3.destroy();
  
  // Return to IDLE
  toteState = ToteState::IDLE;
  LOG_MAIN("Returned to IDLE\n");
}

// ==================== Backend API Functions ====================

bool createToteInBackend(const char* toteId, float tote_kg, float water_kg, float ice_kg, float raw_kg) {
  // Queued, not sent here: the network task sends it and retries until the
  // backend answers (the Outbox survives reboots). The control loop never
  // waits for the network, and a WiFi drop no longer loses the record.
  StaticJsonDocument<256> doc;
  doc["tote_id"] = toteId;
  doc["tote_kg"] = tote_kg;
  doc["water_kg"] = water_kg;
  doc["ice_kg"] = ice_kg;
  doc["raw_kg"] = raw_kg;

  String jsonPayload;
  serializeJson(doc, jsonPayload);

  LOG_MAIN("\n=== Queuing Tote for Backend ===\n");
  LOG_MAIN("POST /api/totes %s\n", jsonPayload.c_str());
  return Outbox::push("POST", "/api/totes", jsonPayload);
}

// WebSocket message handler
void onWebSocketMessage(String type, JsonDocument& doc) {
  LOG_MAIN("WebSocket message received: %s\n", type.c_str());
  
  if (type == "qr_scanned") {
    const char* toteId = doc["toteId"];
    if (toteId && strlen(toteId) > 0) {
      LOG_MAIN("QR scanned from browser: %s\n", toteId);
      
      // Use setToteIdFromUI to properly handle state transition
      if (setToteIdFromUI(String(toteId))) {
        LOG_MAIN("Tote ID set successfully from browser QR scan\n");
      } else {
        LOG_MAIN("Failed to set Tote ID - may not be in WAITING_TOTE_ID state\n");
        // If not in WAITING_TOTE_ID state, just save the ID for later use
        setToteID(String(toteId));
      }
    }
  }
  else if (type == "command") {
    const char* command = doc["command"];
    LOG_MAIN("Command received: %s\n", command);
    
    // Handle commands from backend/browser
    if (strcmp(command, "start") == 0) {
      if (toteState == ToteState::IDLE) {
        resetEarlyToteId();
        toteState = ToteState::DISPENSING_ICE;
        wsClient.sendStateChange("DISPENSING_ICE");
      }
    }
    else if (strcmp(command, "stop") == 0) {
      toteState = ToteState::CANCELED;
      wsClient.sendStateChange("CANCELED");
    }
  }
  else if (type == "update_settings") {
    const float ice   = doc["ice_kg"]   | Settings::getTargetIceKg();
    const float water = doc["water_kg"] | Settings::getTargetWaterKg();
    const float minW  = doc["min_w"]    | Settings::getMinWeight();
    Settings::save(ice, water, minW);
    // Echo back the saved values so the browser panel can confirm
    wsClient.sendSettingsCurrent(ice, water, minW);
  }
  else if (type == "get_settings") {
    wsClient.sendSettingsCurrent(
      Settings::getTargetIceKg(),
      Settings::getTargetWaterKg(),
      Settings::getMinWeight()
    );
  }
}

#pragma once
/**
 * BLEQRClient
 * -----------
 * BLE central for the Raspberry Pi QR reader (Rspi_QR_BLE).
 *
 * Everything that can block (scan, connect, service discovery) runs in its
 * own FreeRTOS task, so the station's control loop never waits on the radio.
 * The control loop only touches flags and a queue:
 *   requestQR()  -> the task writes "GET"; the Pi answers with the buffered QR
 *   ack()        -> the task writes "ACK"; the Pi clears its buffer
 *   poll()       -> hands received QR codes to the callback, in the control loop
 *
 * Liveness: the task writes "PING" every PING_INTERVAL_MS and the Pi answers
 * "PONG" by notification. Any notification refreshes the link. After
 * LINK_SILENCE_MS without one the link is treated as dead, even if the stack
 * still reports it connected, and the task drops it and reconnects.
 *
 * Reconnection goes straight to the Pi's last known address (kept in NVS),
 * with a short backoff, and only falls back to scanning when the direct
 * attempts keep failing (for example after the Pi was replaced).
 *
 * Device name and UUIDs come from config.h and must match the Pi
 * (Rspi_QR_BLE, src/rspi_qr_ble/config.py and its systemd environment).
 */
#include <Arduino.h>
#include <BLEDevice.h>
#include <functional>
#include <atomic>
#include "config.h"

enum class BLEQRState : uint8_t {
  IDLE,        // not started
  SCANNING,    // looking for the reader
  CONNECTING,  // connecting / discovering / subscribing
  CONNECTED,   // subscribed and answering PINGs
  LOST         // link down, waiting to retry
};

class BLEQRClient {
public:
  using QRCallback = std::function<bool(const String&)>;  // true = processed -> ACK is sent

  /** setup(): initialise BLE and start the client task. */
  void begin(QRCallback cb);

  /** Control loop: deliver queued QR codes to the callback. */
  void poll();
  /** Kept for compatibility with the old API: same as poll(). */
  void loop() { poll(); }

  /** True when subscribed and the Pi answered recently. */
  bool isConnected() const;
  BLEQRState getState() const;
  const char* stateName() const;

  /** Ask the Pi for its buffered QR. Non-blocking; ignored while not connected. */
  void requestQR();
  /** Confirm the last QR so the Pi clears it. Non-blocking. */
  void ack();

  // Diagnostics
  uint32_t taskBeatMs() const { return _taskBeat.load(); }
  uint32_t stackFree() const { return _task ? uxTaskGetStackHighWaterMark(_task) : 0; }
  uint32_t connects() const { return _connects.load(); }
  uint32_t drops() const { return _drops.load(); }
  uint32_t clientResets() const { return _clientResets.load(); }
  /** Which step the BLE task is in (to know where it hangs, if it ever does). */
  const char* stepName() const;
  int lastDisconnectReason() const { return _lastReason.load(); }
  uint32_t lastRxAgeMs() const;
  /** How long the reader has been unavailable (0 while connected). */
  uint32_t downForMs() const;
  const char* peerAddress() const { return _knownAddr; }

  // ── Internal: called from the task trampoline and BLE stack callbacks ──
  void _taskLoop();
  void _onGattcEvent(esp_gattc_cb_event_t event, esp_ble_gattc_cb_param_t* param);
  void _onGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param);
  void _onAdvertised(BLEAdvertisedDevice& dev);

private:
  enum class Phase : uint8_t { WAIT, SCAN, CONNECT, LINKED };

  struct QRItem { char text[64]; };

  void _schedule(uint32_t delayMs);
  void _startScan();
  void _stopScan();
  bool _connect(const char* addr, uint8_t addrType);
  void _serviceLink(uint32_t now);
  void _dropLink(const char* why);
  void _forgetLink();
  bool _failLink(const char* why);
  bool _write(const char* text);
  void _setState(BLEQRState s) { _state.store(s); }
  void _loadKnownAddress();
  void _saveKnownAddress(const char* addr, uint8_t type);

  QRCallback   _callback;
  QueueHandle_t _qrQueue = nullptr;
  TaskHandle_t _task = nullptr;

  BLEClient*   _pClient = nullptr;
  bool         _retireClient = false;            // use a fresh BLEClient on the next attempt
  std::atomic<uint16_t> _connId{0xFFFF};         // conn_id of the live link (read by the stack callback)
  uint8_t      _consecutiveFails = 0;
  uint16_t     _dataHandle = 0;   // QR data characteristic (notify)
  uint16_t     _reqHandle  = 0;   // request characteristic (write)

  Phase        _phase = Phase::WAIT;
  std::atomic<BLEQRState> _state{BLEQRState::IDLE};

  // Target / known peer
  char         _knownAddr[18] = {0};
  uint8_t      _knownType = 0;          // esp_ble_addr_type_t
  char         _targetAddr[18] = {0};
  uint8_t      _targetType = 0;
  bool         _viaScan = false;
  uint8_t      _directFails = 0;

  // Scan result handed over from the GAP callback
  std::atomic<bool> _found{false};
  char         _foundAddr[18] = {0};
  uint8_t      _foundType = 0;
  int          _foundRssi = 0;
  std::atomic<bool> _scanStopDone{false};       // GAP confirmed the scan stopped
  std::atomic<int>  _lastRegStatus{-1};         // last GATTC REG_EVT status (-1 = none)
  std::atomic<int>  _lastOpenStatus{-1};        // last GATTC OPEN_EVT status (-1 = none)
  uint32_t     _scanStartedAt = 0;
  bool         _scanning = false;

  // Timing
  uint32_t     _nextAttemptAt = 0;
  uint32_t     _backoffMs = 0;
  uint32_t     _lastPingAt = 0;
  std::atomic<uint32_t> _lastRxAt{0};
  std::atomic<uint32_t> _downSince{0};

  // Requests from the control loop
  std::atomic<bool> _getPending{false};
  std::atomic<bool> _ackPending{false};
  std::atomic<bool> _linkDown{false};

  // Diagnostics
  std::atomic<uint32_t> _taskBeat{0};
  std::atomic<uint32_t> _connects{0};
  std::atomic<uint32_t> _drops{0};
  std::atomic<uint32_t> _clientResets{0};
  std::atomic<uint8_t>  _step{0};
  std::atomic<uint32_t> _stepSince{0};
  uint8_t      _peerBda[6] = {0};               // address being connected
  std::atomic<uint16_t> _svcStart{0};
  std::atomic<uint16_t> _svcEnd{0};
  std::atomic<bool>     _searchDone{false};
  void _setStep(uint8_t s) { _stepSince = millis(); _step = s; }
  std::atomic<int>      _lastReason{0};

  // Must be LONGER than Bluedroid's own link-establishment timeout
  // (CONFIG_BT_BLE_ESTAB_LINK_CONN_TOUT = 30 s). If BLEClient gives up first it
  // unregisters the GATT app but the stack never cancels the LE Create
  // Connection: the controller keeps initiating to that address forever and
  // every later connect fails at once with 0x85 (seen when the reader Pi was
  // replaced and the stored address no longer existed). Letting the stack
  // time out itself cancels it cleanly. A present reader connects in ~1-4 s.
  static constexpr uint32_t CONNECT_TIMEOUT_MS   = 33000;
  static constexpr uint32_t CONNECT_NO_ANSWER_MS = 20000;   // took this long: nobody there
  uint32_t     _lastConnectMs = 0;
  static constexpr uint32_t DISCOVERY_TIMEOUT_MS = 8000;
  static constexpr uint32_t PING_INTERVAL_MS     = 5000;
  static constexpr uint32_t LINK_SILENCE_MS      = 15000;
  static constexpr uint32_t STALE_RX_MS          = 11000;   // indicator stops showing "ready"
  // Connecting and scanning take the radio WiFi shares: retry quickly at
  // first, then back off so a reader that is off does not starve WiFi.
  static constexpr uint32_t BACKOFF_MIN_MS       = 1000;
  static constexpr uint32_t BACKOFF_MAX_MS       = 15000;
  static constexpr uint32_t SCAN_WINDOW_MS       = 15000;
  static constexpr uint8_t  DIRECT_TRIES_BEFORE_SCAN = 3;
  static constexpr uint8_t  FAILS_BEFORE_NEW_CLIENT  = 3;
};

#pragma once
/**
 * NetLink
 * -------
 * Everything that talks to the network runs here, in two tasks on core 0,
 * so the control loop (core 1: scale, pumps, buttons, lamps) never waits on
 * WiFi, the backend or a socket timeout:
 *
 *   net task  : WiFi supervision, OTA, WebSocket, heartbeat with diagnostics
 *   http task : tote ID validation and the persistent Outbox (POST/PUT)
 *
 * The control loop talks to it only through queues and flags.
 */
#include <Arduino.h>

namespace NetLink {
  /** setup(): start WiFi (non-blocking) and the network tasks. */
  void begin();

  /** Record a diagnostic event (any task). Sent to the backend as "net_event". */
  void event(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

  /** Ask the backend whether a tote ID is active (non-blocking). */
  bool requestValidate(const char* toteId);
  /** Result of the last validation, once. httpCode <= 0 means no answer. */
  bool takeValidateResult(char* idOut, size_t idSize, int* httpCode);

  bool     wifiUp();
  uint32_t wifiDownForMs();
  bool     otaActive();
  uint32_t netBeatMs();
  uint32_t httpBeatMs();

  /** Persist why we are about to restart, so the next boot can report it. */
  void noteRestart(const char* reason);
}

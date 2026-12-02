#pragma once
/**
 * Outbox
 * ------
 * Persistent FIFO of backend requests (POST/PUT) kept in NVS, so a record is
 * never lost because the WiFi or the backend was down when a tote finished.
 *
 * The control loop push()es and moves on; the HTTP task (NetLink) sends the
 * oldest item, retries with backoff until the backend answers, and pop()s it.
 * Items survive a reboot. When full, the oldest item is dropped (and counted).
 */
#include <Arduino.h>

namespace Outbox {
  struct Item {
    uint32_t seq;
    String   method;   // "POST" / "PUT"
    String   path;     // "/api/totes" ...
    String   body;     // JSON
  };

  void     begin();
  bool     push(const char* method, const String& path, const String& body);
  bool     peek(Item& out);
  void     pop(uint32_t seq);
  uint32_t size();
  uint32_t dropped();
}

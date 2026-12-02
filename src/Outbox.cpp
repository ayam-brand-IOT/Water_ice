#include "Outbox.h"
#include <Preferences.h>
#include "Debug.h"

namespace {
  constexpr uint32_t CAPACITY = 24;
  Preferences       s_prefs;
  SemaphoreHandle_t s_lock = nullptr;
  uint32_t          s_head = 0;     // seq of the oldest item
  uint32_t          s_tail = 0;     // seq the next item gets
  uint32_t          s_dropped = 0;
  bool              s_ready = false;

  String keyFor(uint32_t seq) { return "i" + String(seq % CAPACITY); }

  struct Lock {
    Lock()  { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { if (s_lock) xSemaphoreGive(s_lock); }
  };

  void saveIndexes() {
    s_prefs.putUInt("h", s_head);
    s_prefs.putUInt("t", s_tail);
    s_prefs.putUInt("d", s_dropped);
  }
}

void Outbox::begin() {
  s_lock = xSemaphoreCreateMutex();
  s_ready = s_prefs.begin("outbox", false);
  if (!s_ready) {
    LOG_ERR("[OUTBOX] NVS unavailable, records will not survive a reboot\n");
    return;
  }
  s_head = s_prefs.getUInt("h", 0);
  s_tail = s_prefs.getUInt("t", 0);
  s_dropped = s_prefs.getUInt("d", 0);
  if (s_tail < s_head || s_tail - s_head > CAPACITY) {
    LOG_ERR("[OUTBOX] Corrupt indexes (%lu..%lu), clearing\n", (unsigned long)s_head, (unsigned long)s_tail);
    s_head = s_tail = 0;
    saveIndexes();
  }
  if (s_tail != s_head) {
    LOG_MAIN("[OUTBOX] %lu pending record(s) from before the reboot\n", (unsigned long)(s_tail - s_head));
  }
}

bool Outbox::push(const char* method, const String& path, const String& body) {
  if (!s_ready) return false;
  Lock lock;
  if (s_tail - s_head >= CAPACITY) {
    LOG_ERR("[OUTBOX] Full, dropping oldest record %lu\n", (unsigned long)s_head);
    s_prefs.remove(keyFor(s_head).c_str());
    s_head++;
    s_dropped++;
  }
  const String record = String(method) + "\n" + path + "\n" + body;
  if (s_prefs.putString(keyFor(s_tail).c_str(), record) == 0) {
    LOG_ERR("[OUTBOX] NVS write failed\n");
    return false;
  }
  s_tail++;
  saveIndexes();
  return true;
}

bool Outbox::peek(Item& out) {
  if (!s_ready) return false;
  Lock lock;
  while (s_head != s_tail) {
    const String record = s_prefs.getString(keyFor(s_head).c_str(), "");
    const int a = record.indexOf('\n');
    const int b = a < 0 ? -1 : record.indexOf('\n', a + 1);
    if (a > 0 && b > a) {
      out.seq = s_head;
      out.method = record.substring(0, a);
      out.path = record.substring(a + 1, b);
      out.body = record.substring(b + 1);
      return true;
    }
    LOG_ERR("[OUTBOX] Unreadable record %lu skipped\n", (unsigned long)s_head);
    s_head++;
    s_dropped++;
    saveIndexes();
  }
  return false;
}

void Outbox::pop(uint32_t seq) {
  if (!s_ready) return;
  Lock lock;
  if (s_head == s_tail || seq != s_head) return;
  s_prefs.remove(keyFor(s_head).c_str());
  s_head++;
  saveIndexes();
}

uint32_t Outbox::size() {
  return s_tail - s_head;
}

uint32_t Outbox::dropped() {
  return s_dropped;
}

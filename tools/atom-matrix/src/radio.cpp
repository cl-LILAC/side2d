#include "radio.h"
#include "pairing.h"
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <atomic>

namespace radio {
namespace {
constexpr char store[] = "s2-atm";
constexpr char entry[] = "pair1";
constexpr char identity[] = "side2-atom-v1";
pairing::Settings settings{};
QueueHandle_t incoming = nullptr, outgoing = nullptr;
struct Response {
  char line[256];
};
std::atomic<const char *> phase{"unpaired"};

// The bridge offers only this suite. Never process application data from
// another TLS mode, even if a future Arduino version changes its defaults.
class Channel : public WiFiClientSecure {
public:
  bool authenticated() {
    const auto *c = &sslclient->ssl_ctx;
    const char *suite = mbedtls_ssl_get_ciphersuite(c);
    return suite && strcmp(suite, "TLS-PSK-WITH-AES-128-GCM-SHA256") == 0 &&
           strcmp(mbedtls_ssl_get_version(c), "TLSv1.2") == 0;
  }
};

// TCP and TLS stay off the animation loop. Only complete, validated
// display frames can reach the one-entry queue. USB owns all pairing.
void stream(Channel &client) {
  char line[matrix::maxLine];
  size_t used = 0;
  uint32_t last = millis();
  while (WiFi.isConnected() && client.connected() && millis() - last < 8500) {
    if (!client.available()) {
      delay(8);
      continue;
    }
    int b = client.read();
    if (b < 0)
      return;
    if (b != '\n') {
      if (used == sizeof(line))
        return;
      line[used++] = char(b);
      continue;
    }
    matrix::Snapshot snap;
    if (!snap.accept(line, used))
      return;
    used = 0;
    last = millis();
    xQueueReset(outgoing);
    xQueueOverwrite(incoming, &snap);
    Response reply;
    if (!xQueueReceive(outgoing, &reply, pdMS_TO_TICKS(500)))
      return;
    size_t n = strlen(reply.line);
    if (client.write(reinterpret_cast<const uint8_t *>(reply.line), n) != n)
      return;
  }
}

void worker(void *) {
  char key[65];
  for (unsigned i = 0; i < sizeof(settings.key); ++i)
    snprintf(key + 2 * i, 3, "%02X", settings.key[i]);
  const IPAddress host(settings.ip);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  uint32_t joined = millis() - 30000;
  while (true) {
    if (!WiFi.isConnected()) {
      phase.store("joining");
      if (millis() - joined >= 30000) {
        joined = millis();
        WiFi.begin(settings.ssid, settings.password);
      }
      delay(300);
      continue;
    }
    phase.store("connecting");
    Channel client;
    client.setPreSharedKey(identity, key);
    client.setHandshakeTimeout(4);
    if (client.connect(host, settings.port(), 2500) && client.authenticated()) {
      phase.store("connected");
      stream(client);
    }
    client.stop();
    phase.store("retry");
    delay(1500);
  }
}

bool save(const pairing::Settings *value) {
  Preferences prefs;
  if (!prefs.begin(store, false))
    return false;
  bool ok = value
                ? prefs.putBytes(entry, value, sizeof(*value)) == sizeof(*value)
                : !prefs.isKey(entry) || prefs.remove(entry);
  prefs.end();
  return ok;
}
} // namespace

void begin() {
  Preferences prefs;
  if (!prefs.begin(store, true))
    return;
  bool paired =
      prefs.getBytesLength(entry) == sizeof(settings) &&
      prefs.getBytes(entry, &settings, sizeof(settings)) == sizeof(settings) &&
      settings.valid();
  prefs.end();
  if (!paired)
    return;
  incoming = xQueueCreate(1, sizeof(matrix::Snapshot));
  outgoing = xQueueCreate(1, sizeof(Response));
  if (!incoming || !outgoing ||
      xTaskCreate(worker, "atom-wifi", 12288, nullptr, 1, nullptr) != pdPASS)
    phase.store("unavailable");
}

bool usbCommand(const char *line, size_t n) {
  if (n == 2 && !memcmp(line, "I1", 2)) {
    Serial.printf("ATOM1 %s\n", phase.load());
    return true;
  }
  bool reset = n == 7 && !memcmp(line, "FORGET1", 7);
  if (!reset && (n < 2 || line[0] != 'P' || line[1] != '1'))
    return false;
  pairing::Settings next{};
  bool ok =
      reset ? save(nullptr) : pairing::parse(line, n, next) && save(&next);
  Serial.print(ok ? "ATOM1 saved\n" : "ATOM1 rejected\n");
  Serial.flush();
  if (ok) {
    delay(100);
    ESP.restart();
  }
  return true;
}

bool receive(matrix::Snapshot &snapshot) {
  return incoming && xQueueReceive(incoming, &snapshot, 0) == pdTRUE;
}
void acknowledge(const char *line) {
  Response r{};
  strlcpy(r.line, line, sizeof(r.line));
  xQueueOverwrite(outgoing, &r);
}
} // namespace radio

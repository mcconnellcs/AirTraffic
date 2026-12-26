#include "net_client.h"

#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <string.h>

// The ESP32 carries a list of trusted certificate authorities (the same idea as
// a web browser). This lets us check that we're really talking to the right
// website — nobody can pretend to be adsb.lol.
extern const uint8_t kCertBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t kCertBundleEnd[] asm("_binary_x509_crt_bundle_end");

namespace net {

namespace {

constexpr uint32_t kTimeoutMs = 10000;
constexpr int kMaxJsonBytes = 512 * 1024;  // no honest reply is anywhere near this
constexpr const char* kUserAgent = "AirTraffic-ESP32/1.0 (+https://github.com/mcconnellcs/AirTraffic)";

struct SpiRamAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM); }
  void deallocate(void* ptr) override { heap_caps_free(ptr); }
  void* reallocate(void* ptr, size_t size) override {
    return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM);
  }
};

SpiRamAllocator spiRamAllocator;

// Looks up the site's address first so problems show up clearly in the log.
void logDns(const char* url) {
  const char* start = strstr(url, "://");
  if (start == nullptr) return;
  start += 3;
  const char* end = strpbrk(start, "/?");
  char host[64];
  const size_t len = end ? static_cast<size_t>(end - start) : strlen(start);
  if (len >= sizeof(host)) return;
  memcpy(host, start, len);
  host[len] = '\0';
  IPAddress ip;
  const uint32_t t0 = millis();
  const bool ok = WiFi.hostByName(host, ip);
  Serial.printf("[net] dns %s -> %s (%lu ms)\n", host, ok ? ip.toString().c_str() : "FAILED", millis() - t0);
}

// Opens a GET request. Returns the HTTP status code, or a negative error.
int beginGet(HTTPClient& http, NetworkClientSecure& client, const char* url) {
  logDns(url);
  const uint32_t t0 = millis();
  client.setCACertBundle(kCertBundleStart, kCertBundleEnd - kCertBundleStart);
  client.setTimeout(kTimeoutMs / 1000);
  client.setHandshakeTimeout(kTimeoutMs / 1000);  // the library default is 2 minutes
  http.setTimeout(kTimeoutMs);
  http.setConnectTimeout(kTimeoutMs);
  http.setUserAgent(kUserAgent);
  http.useHTTP10(true);  // no "chunked" replies, so we can read the stream directly
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) return -1;
  http.addHeader("Accept", "application/json");
  const int code = http.GET();
  Serial.printf("[net] GET %s -> %d (%lu ms)\n", url, code, millis() - t0);
  return code;
}

}  // namespace

const char* describe(Result result) {
  switch (result) {
    case Result::Ok: return "ok";
    case Result::NoWifi: return "no Wi-Fi";
    case Result::ConnectFailed: return "can't reach server";
    case Result::HttpError: return "server error";
    case Result::BadJson: return "unexpected reply";
    case Result::TooBig: return "reply too big";
  }
  return "unknown";
}

ArduinoJson::Allocator* psramAllocator() { return &spiRamAllocator; }

Result getJson(const char* url, JsonDocument& doc, const JsonDocument* filter, int* httpCode) {
  if (WiFi.status() != WL_CONNECTED) return Result::NoWifi;

  NetworkClientSecure client;
  HTTPClient http;
  const int code = beginGet(http, client, url);
  if (httpCode) *httpCode = code;
  if (code < 0) {
    Serial.printf("[net] %s -> %s\n", url, http.errorToString(code).c_str());
    http.end();
    return Result::ConnectFailed;
  }
  if (code == HTTP_CODE_NOT_FOUND) {  // normal for lookups: the site has nothing on this flight
    http.end();
    return Result::HttpError;
  }
  if (code != HTTP_CODE_OK) {
    Serial.printf("[net] %s -> HTTP %d\n", url, code);
    http.end();
    return Result::HttpError;
  }
  if (http.getSize() > kMaxJsonBytes) {
    http.end();
    return Result::TooBig;
  }

  DeserializationError err =
      filter ? deserializeJson(doc, http.getStream(), DeserializationOption::Filter(*filter))
             : deserializeJson(doc, http.getStream());
  http.end();
  if (err) {
    Serial.printf("[net] %s -> JSON error: %s\n", url, err.c_str());
    return Result::BadJson;
  }
  return Result::Ok;
}

Result getBytes(const char* url, uint8_t** data, size_t* length, size_t maxBytes) {
  *data = nullptr;
  *length = 0;
  if (WiFi.status() != WL_CONNECTED) return Result::NoWifi;

  NetworkClientSecure client;
  HTTPClient http;
  const int code = beginGet(http, client, url);
  if (code != HTTP_CODE_OK) {
    http.end();
    return code < 0 ? Result::ConnectFailed : Result::HttpError;
  }

  const int declared = http.getSize();
  Serial.printf("[net] download %d bytes from %s\n", declared, url);
  const size_t capacity = declared > 0 ? static_cast<size_t>(declared) : maxBytes;
  if (capacity > maxBytes) {
    http.end();
    return Result::TooBig;
  }

  uint8_t* buffer = static_cast<uint8_t*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM));
  if (buffer == nullptr) {
    http.end();
    return Result::TooBig;
  }

  WiFiClient* stream = http.getStreamPtr();
  size_t received = 0;
  const uint32_t deadline = millis() + kTimeoutMs;
  while (received < capacity && millis() < deadline && (http.connected() || stream->available())) {
    const int n = stream->read(buffer + received, capacity - received);
    if (n > 0) {
      received += n;
    } else {
      delay(5);
    }
  }
  http.end();

  if (received == 0 || (declared > 0 && received != static_cast<size_t>(declared))) {
    heap_caps_free(buffer);
    return Result::ConnectFailed;
  }
  *data = buffer;
  *length = received;
  return Result::Ok;
}

}  // namespace net

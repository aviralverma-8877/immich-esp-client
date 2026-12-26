#include "immich_client.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include <lwip/sockets.h>

#include <atomic>
#include <memory>

namespace immich {
namespace {

// Only one Immich request at a time: two TLS sessions would not fit in the
// heap of a WROOM-32 without PSRAM, and the portal and slideshow share it.
SemaphoreHandle_t gNetMutex;
std::atomic<int> gWaiting{0};  // tasks queued for gNetMutex
TaskHandle_t gBackground = nullptr;  // the SD storing task, whose requests can wait
std::atomic<uint32_t> gForegroundAt{0};  // millis() a foreground request last let go (0 = never)

class NetLock {
 public:
  NetLock() {
    gWaiting++;
    locked_ = xSemaphoreTake(gNetMutex, pdMS_TO_TICKS(30000)) == pdTRUE;
    gWaiting--;
  }
  ~NetLock() {
    if (!locked_) return;
    if (xTaskGetCurrentTaskHandle() != gBackground) gForegroundAt = millis() | 1;
    xSemaphoreGive(gNetMutex);
  }
  bool ok() const { return locked_; }

 private:
  bool locked_;
};

// Reads a response body, sleeping while it waits for data. Stream::timedRead()
// busy-waits instead, and ArduinoJson reads byte by byte: on a slow response
// the portal task then hogs core 0 until the task watchdog resets the chip.
//
// Buffered: ArduinoJson reads one byte per readBytes() call, and going to
// the socket for each byte made a 100-photo page take 3.5 s instead of 0.2.
//
// available() also tops the buffer up from the socket without waiting. The
// JPEG decoder calls it between blocks, so the download keeps going while it
// decodes: the socket only holds 5.7 KB (lwIP's receive window, fixed in the
// prebuilt network stack) and the server stops sending while that is full.
// For photos the buffer can be bigger (`bigBytes`, taken from the heap on
// first use and only if there is plenty to spare), so the decoder can run
// ahead of a slow patch of WiFi and the network ahead of a slow patch of
// decoding.
class PatientStream : public Stream {
 public:
  PatientStream(WiFiClient& in, uint32_t timeoutMs, size_t bigBytes = 0)
      : in_(in), timeoutMs_(timeoutMs), bigBytes_(bigBytes) {}
  ~PatientStream() {
    if (buf_ != small_) free(buf_);
  }
  int available() override {
    top();
    return len_ > pos_ ? (int)(len_ - pos_) : in_.available();
  }
  int read() override { return fill() ? buf_[pos_++] : -1; }
  int peek() override { return fill() ? buf_[pos_] : -1; }
  size_t readBytes(char* out, size_t n) override {
    size_t done = 0;
    while (done < n && fill()) {
      const size_t k = min(n - done, len_ - pos_);
      memcpy(out + done, buf_ + pos_, k);
      pos_ += k;
      done += k;
    }
    return done;
  }
  size_t write(uint8_t) override { return 0; }
  void flush() override {}

  // For error messages: how much of the body came, and why it stopped.
  size_t received() const { return received_; }
  const char* endReason() const { return endReason_; }

 private:
  // Waits for the socket to have data. A plain connection blocks in select(),
  // so it wakes the moment data comes in; delay(1) slept until the next tick
  // each time the decoder had caught up with the network. Over TLS, data on
  // the socket may be half a record that available() can't hand out yet, so
  // after such a wake-up it sleeps a tick rather than spin.
  bool waitForData() {
    bool woke = false;
    for (const uint32_t start = millis(); in_.available() <= 0;) {
      if (!in_.connected()) {
        endReason_ = "connection closed";
        return false;
      }
      if (millis() - start > timeoutMs_) {
        endReason_ = "no data for too long";
        return false;
      }
      const int fd = in_.fd();
      if (fd < 0 || woke) {
        delay(1);
        woke = false;
        continue;
      }
      fd_set rd;
      FD_ZERO(&rd);
      FD_SET(fd, &rd);
      timeval tv = {0, 50000};  // re-check connected() and the timeout every 50 ms
      woke = select(fd + 1, &rd, nullptr, nullptr, &tv) != 0;  // data, closed or error
    }
    return true;
  }

  // Moves what the socket has into the buffer, without waiting.
  void top() {
    if (!triedBig_) {
      triedBig_ = true;
      // Only with room to spare: a TLS handshake (the portal's) needs ~40 KB.
      if (bigBytes_ > sizeof(small_) && pos_ == len_ &&
          heap_caps_get_free_size(MALLOC_CAP_8BIT) > bigBytes_ + 48 * 1024 &&
          heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) > bigBytes_) {
        if (uint8_t* big = static_cast<uint8_t*>(malloc(bigBytes_))) {
          buf_ = big;
          cap_ = bigBytes_;
          pos_ = len_ = 0;
        }
      }
    }
    if (pos_ == len_) pos_ = len_ = 0;
    if (pos_ >= cap_ / 2) {  // half of it read: move the rest down (copies each byte at most once more)
      memmove(buf_, buf_ + pos_, len_ - pos_);
      len_ -= pos_;
      pos_ = 0;
    }
    if (len_ == cap_) return;
    const int avail = in_.available();
    if (avail <= 0) return;
    const int got = in_.read(buf_ + len_, min(cap_ - len_, (size_t)avail));
    if (got > 0) {
      len_ += got;
      received_ += got;
    }
  }

  bool fill() {
    if (pos_ < len_) return true;
    if (!waitForData()) return false;
    top();
    return pos_ < len_;
  }

  WiFiClient& in_;
  uint32_t timeoutMs_;
  size_t bigBytes_;
  bool triedBig_ = false;
  uint8_t small_[1024];
  uint8_t* buf_ = small_;
  size_t cap_ = sizeof(small_);
  size_t pos_ = 0, len_ = 0;
  size_t received_ = 0;
  const char* endReason_ = "";
};

// Holds the transport and the HTTP client. The client is declared after the
// transport so it is destroyed first.
struct Request {
  std::unique_ptr<WiFiClient> transport;
  HTTPClient http;
};

bool open(Request& req, const AppConfig& cfg, const String& path, String& err) {
  if (cfg.serverUrl.isEmpty()) {
    err = "Immich server URL is not set";
    return false;
  }
  if (cfg.serverUrl.startsWith("https://")) {
    auto* secure = new WiFiClientSecure();
    if (cfg.insecureTls) secure->setInsecure();
    req.transport.reset(secure);
  } else {
    req.transport.reset(new WiFiClient());
  }

  // HTTP/1.0 disables chunked encoding so bodies can be streamed directly
  // into the JSON parser and the JPEG decoder.
  req.http.useHTTP10(true);
  req.http.setReuse(false);
  req.http.setConnectTimeout(8000);
  req.http.setTimeout(15000);
  req.http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!req.http.begin(*req.transport, cfg.serverUrl + "/api" + path)) {
    err = "Invalid server URL";
    return false;
  }
  req.http.addHeader("x-api-key", cfg.apiKey);
  // HTTPClient sends no Accept-Encoding with HTTP/1.0, which allows any
  // coding: a reverse proxy may then gzip the body, and neither the JSON
  // parser nor the JPEG decoder can read that.
  req.http.addHeader("Accept-Encoding", "identity");
  return true;
}

// Builds a readable error from an HTTP status and Immich's JSON error body.
String describeError(Request& req, int code) {
  if (code < 0) return "Connection failed: " + HTTPClient::errorToString(code);
  String msg = "HTTP " + String(code);
  JsonDocument filter;
  filter["message"] = true;
  JsonDocument doc;
  PatientStream in(req.http.getStream(), 5000);
  if (deserializeJson(doc, in, DeserializationOption::Filter(filter)) == DeserializationError::Ok) {
    // Validation errors come back as an array of messages.
    if (doc["message"].is<JsonArray>()) {
      msg += ": " + doc["message"][0].as<String>();
    } else if (doc["message"].is<const char*>()) {
      msg += ": " + doc["message"].as<String>();
    }
  }
  if (code == 401) msg += " (check the API key)";
  if (code == 403) msg += " (API key lacks a required permission)";
  return msg;
}

// A body that didn't parse. A cut-off one (IncompleteInput) says how much of
// it came and why it ended, which tells a dropped connection from a stalled
// one or a short reply in the frame's status, without a serial log.
String badJson(Request& req, const PatientStream& in, DeserializationError de) {
  String msg = String("Bad JSON from server: ") + de.c_str();
  if (de == DeserializationError::IncompleteInput) {
    const int size = req.http.getSize();
    msg += " (" + String((unsigned)in.received()) + " of " + (size >= 0 ? String(size) : String("?")) + " bytes";
    if (*in.endReason()) msg += String(", ") + in.endReason();
    msg += ")";
  }
  return msg;
}

bool getJson(const AppConfig& cfg, const String& path, const JsonDocument& filter, JsonDocument& doc, String& err) {
  Request req;
  if (!open(req, cfg, path, err)) return false;
  req.http.addHeader("Accept", "application/json");
  int code = req.http.GET();
  if (code != HTTP_CODE_OK) {
    err = describeError(req, code);
    return false;
  }
  PatientStream in(req.http.getStream(), 15000);
  DeserializationError de = deserializeJson(doc, in, DeserializationOption::Filter(filter));
  if (de) {
    err = badJson(req, in, de);
    return false;
  }
  return true;
}

bool postJson(const AppConfig& cfg, const String& path, const JsonDocument& body, const JsonDocument& filter,
              JsonDocument& doc, String& err) {
  Request req;
  if (!open(req, cfg, path, err)) return false;
  req.http.addHeader("Accept", "application/json");
  req.http.addHeader("Content-Type", "application/json");
  String payload;
  serializeJson(body, payload);
  int code = req.http.POST(payload);
  if (code != HTTP_CODE_OK && code != HTTP_CODE_CREATED) {
    err = describeError(req, code);
    return false;
  }
  PatientStream in(req.http.getStream(), 15000);
  DeserializationError de = deserializeJson(doc, in, DeserializationOption::Filter(filter));
  if (de) {
    err = badJson(req, in, de);
    return false;
  }
  return true;
}

enum : int8_t { kShapeUnknown = 0, kShapeLandscape = 1, kShapePortrait = 2, kShapeSquare = 3 };

// The photo's shape as it is shown. Immich reports the displayed width and
// height on the asset itself (already turned the right way up), so a portrait
// photo reads taller than wide. Every server at our 3.2+ floor carries these,
// so a missing or zero size just leaves the shape unknown and the photo plays.
int8_t shapeOf(JsonObjectConst asset) {
  const int w = asset["width"] | 0;
  const int h = asset["height"] | 0;
  if (w <= 0 || h <= 0) return kShapeUnknown;
  if (w == h) return kShapeSquare;
  return w > h ? kShapeLandscape : kShapePortrait;
}

// With "match screen orientation" on, play only photos whose shape matches the
// screen: landscape photos on a landscape screen, portrait on portrait. Square
// photos and ones of unknown size always pass.
bool orientationOk(const AppConfig& cfg, const Asset& a) {
  if (!cfg.matchOrientation) return true;
  if (a.shape == kShapeUnknown || a.shape == kShapeSquare) return true;
  const bool screenLandscape = cfg.rotation & 1;  // 0/2 portrait, 1/3 landscape
  return (a.shape == kShapeLandscape) == screenLandscape;
}

void copyAsset(JsonObjectConst src, Asset& dst) {
  strlcpy(dst.id, src["id"] | "", sizeof(dst.id));
  const char* when = src["localDateTime"] | "";
  strlcpy(dst.date, when, sizeof(dst.date));
  dst.shape = shapeOf(src);
}

void addSourceFilter(const AppConfig& cfg, JsonDocument& body) {
  body["type"] = "IMAGE";
  // Without it the server only leaves out locked photos, so archived ones
  // would show. An album shows everything in it, archived photos included.
  if (cfg.source != Source::Album) body["visibility"] = "timeline";
  switch (cfg.source) {
    case Source::Album: body["albumIds"].add(cfg.sourceId); break;
    case Source::Person: body["personIds"].add(cfg.sourceId); break;
    case Source::Tag: body["tagIds"].add(cfg.sourceId); break;
    case Source::Favorites: body["isFavorite"] = true; break;
    case Source::All: break;
  }
}

// The search "filter" shape (Immich 3.2+), for a random pick from an album.
// The old shape limits /search/random to the user's own and partners' photos
// even with albumIds, so an album shared with the user came up (nearly)
// empty. This shape searches the album itself, but it neither leaves out the
// trash nor the user's locked photos unless asked to. The two shapes can't be
// mixed in one request.
void addAlbumFilterV3(const AppConfig& cfg, JsonDocument& body) {
  JsonObject f = body["filter"].to<JsonObject>();
  f["type"]["eq"] = "IMAGE";
  f["trashedAt"]["eq"] = nullptr;
  JsonArray vis = f["visibility"]["in"].to<JsonArray>();
  vis.add("timeline");
  vis.add("archive");
  f["albumIds"]["any"].add(cfg.sourceId);
}

bool fetchRandom(const AppConfig& cfg, Asset* out, size_t max, size_t& count, String& err) {
  JsonDocument body;
  body["size"] = max;
  if (cfg.source == Source::Album) {
    addAlbumFilterV3(cfg, body);
  } else {
    addSourceFilter(cfg, body);
  }

  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["localDateTime"] = true;
  filter[0]["width"] = true;
  filter[0]["height"] = true;

  JsonDocument doc;
  if (!postJson(cfg, "/search/random", body, filter, doc, err)) return false;
  for (JsonObjectConst a : doc.as<JsonArrayConst>()) {
    if (count >= max) break;
    Asset asset;
    copyAsset(a, asset);
    if (orientationOk(cfg, asset)) out[count++] = asset;
  }
  return true;
}

bool fetchOrdered(const AppConfig& cfg, int& page, Asset* out, size_t max, size_t& count, String& err) {
  // Immich has no orientation predicate, so with "match orientation" on a whole
  // page can come back the wrong shape. Keep paging until the batch is full or
  // the album has been scanned once, rather than giving up after a page or two
  // and reporting a false "no photos". Cap the pages per call so the loop task,
  // which holds the network lock around this, still yields to the portal.
  const int kMaxPages = cfg.matchOrientation ? 8 : 2;
  bool wrapped = false;
  for (int fetched = 0; fetched < kMaxPages && count < max; fetched++) {
    JsonDocument body;
    body["page"] = page;
    body["size"] = max;
    body["order"] = cfg.order == Order::Oldest ? "asc" : "desc";
    addSourceFilter(cfg, body);

    JsonDocument filter;
    filter["assets"]["items"][0]["id"] = true;
    filter["assets"]["items"][0]["localDateTime"] = true;
    filter["assets"]["items"][0]["width"] = true;
    filter["assets"]["items"][0]["height"] = true;
    filter["assets"]["nextPage"] = true;

    JsonDocument doc;
    if (!postJson(cfg, "/search/metadata", body, filter, doc, err)) return false;
    for (JsonObjectConst a : doc["assets"]["items"].as<JsonArrayConst>()) {
      if (count >= max) break;
      Asset asset;
      copyAsset(a, asset);
      if (orientationOk(cfg, asset)) out[count++] = asset;
    }
    // nextPage is a numeric string, or null at the end of the album.
    const char* next = doc["assets"]["nextPage"] | (const char*)nullptr;
    const int nextPage = next ? atoi(next) : 0;
    if (nextPage > 0) {
      page = nextPage;  // more to come: carry the cursor forward
      continue;
    }
    // End of the album: wrap to the start so an ordered slideshow loops. Stop
    // after one wrap so a source with no matching photo can't spin forever.
    page = 1;
    if (wrapped) break;
    wrapped = true;
  }
  return true;
}

}  // namespace

// On an auth failure, say which key was sent so a stale saved key is obvious.
void noteKey(const AppConfig& cfg, String& err) {
  if (err.indexOf("HTTP 401") < 0) return;
  if (cfg.apiKey.isEmpty()) {
    err += " - no API key is saved";
  } else {
    err += " - the key in use starts with \"" + cfg.apiKey.substring(0, 4) + "\" (" + String(cfg.apiKey.length()) +
           " characters)";
  }
}

void begin() { gNetMutex = xSemaphoreCreateMutex(); }

bool othersWaiting() { return gWaiting.load() > 0; }

void markBackground() { gBackground = xTaskGetCurrentTaskHandle(); }

uint32_t lastForegroundUse() { return gForegroundAt; }

bool testConnection(const AppConfig& cfg, String& info) {
  NetLock lock;
  if (!lock.ok()) {
    info = "Busy, try again";
    return false;
  }

  JsonDocument filter;
  filter["major"] = true;
  filter["minor"] = true;
  filter["patch"] = true;
  JsonDocument ver;
  if (!getJson(cfg, "/server/version", filter, ver, info)) return false;

  JsonDocument meFilter;
  meFilter["name"] = true;
  meFilter["email"] = true;
  JsonDocument me;
  if (!getJson(cfg, "/users/me", meFilter, me, info)) {
    noteKey(cfg, info);
    return false;
  }

  String who = me["name"] | "";
  if (who.isEmpty()) who = me["email"] | "?";
  info = "Immich " + String(ver["major"] | 0) + "." + String(ver["minor"] | 0) + "." + String(ver["patch"] | 0) +
         " - signed in as " + who;
  return true;
}

bool fetchBatch(const AppConfig& cfg, int& page, Asset* out, size_t max, size_t& count, String& err) {
  count = 0;
  if (cfg.source != Source::All && cfg.source != Source::Favorites && cfg.sourceId.isEmpty()) {
    err = "No album, person or tag selected";
    return false;
  }
  NetLock lock;
  if (!lock.ok()) {
    err = "Network busy";
    return false;
  }
  const bool ok = cfg.order == Order::Random ? fetchRandom(cfg, out, max, count, err)
                                            : fetchOrdered(cfg, page, out, max, count, err);
  if (!ok) noteKey(cfg, err);
  return ok;
}

bool listAssets(const AppConfig& cfg, const std::function<bool(const Asset&)>& each, String& err,
                bool (*stop)()) {
  if (cfg.source != Source::All && cfg.source != Source::Favorites && cfg.sourceId.isEmpty()) {
    err = "No album, person or tag selected";
    return false;
  }
  // Small pages: the filtered JSON is held in memory, next to a TLS session.
  // The unfiltered reply is the server's full record of each photo (1-2 KB or
  // more apiece), so even a page of 50 is ~100 KB on the wire: a smaller one
  // is less to lose when the connection drops, and less to fetch again.
  constexpr int kPageSize = 50;
  constexpr int kPageTries = 3;
  const uint32_t t0 = millis();
  size_t listed = 0;
  for (int page = 1; page > 0;) {
    JsonDocument doc;
    for (int attempt = 1;; attempt++) {
      bool ok;
      {
        NetLock lock;  // per page, so the portal gets a turn in between
        if (!lock.ok()) {
          err = "Network busy";
          return false;
        }
        JsonDocument body;
        body["page"] = page;
        body["size"] = kPageSize;
        body["order"] = "asc";
        addSourceFilter(cfg, body);
        JsonDocument filter;
        filter["assets"]["items"][0]["id"] = true;
        filter["assets"]["items"][0]["localDateTime"] = true;
        filter["assets"]["items"][0]["width"] = true;
        filter["assets"]["items"][0]["height"] = true;
        filter["assets"]["nextPage"] = true;
        doc.clear();
        ok = postJson(cfg, "/search/metadata", body, filter, doc, err);
      }
      if (ok) break;
      // A page cut short or a dropped connection is worth asking for again,
      // here, rather than failing the whole listing (which then waits 30 s
      // and starts over from page 1). A refusal (HTTP 4xx) won't change.
      const bool refused = err.startsWith("HTTP 4");
      Serial.printf("[immich] album page %d, try %d of %d: %s\n", page, attempt, kPageTries, err.c_str());
      if (refused || attempt >= kPageTries) {
        noteKey(cfg, err);
        return false;
      }
      delay(1000 * attempt);  // outside the lock: the portal may go first
      // Told to stop meanwhile: three tries of a slow page would outlast
      // stopSync()'s wait, which then carries on under a running listing.
      if (stop && stop()) {
        err = "stopped";
        return false;
      }
    }
    for (JsonObjectConst a : doc["assets"]["items"].as<JsonArrayConst>()) {
      Asset asset;
      copyAsset(a, asset);
      if (strlen(asset.id) != 36) continue;
      if (!orientationOk(cfg, asset)) continue;
      listed++;
      if (!each(asset)) return true;
    }
    const char* next = doc["assets"]["nextPage"] | (const char*)nullptr;
    page = next ? atoi(next) : 0;
  }
  Serial.printf("[immich] listed %u photos in %lu ms\n", (unsigned)listed, millis() - t0);
  return true;
}

bool listSources(const AppConfig& cfg, Source type, String& json, String& err) {
  NetLock lock;
  if (!lock.ok()) {
    err = "Busy, try again";
    return false;
  }

  JsonDocument out;
  JsonArray list = out.to<JsonArray>();
  constexpr size_t kMaxEntries = 800;

  if (type == Source::Album) {
    // Owned albums and those shared with the user, in one list (GET /albums
    // has no "shared" parameter: asking twice just doubled the work).
    JsonDocument filter;
    filter[0]["id"] = true;
    filter[0]["albumName"] = true;
    filter[0]["assetCount"] = true;
    JsonDocument doc;
    if (!getJson(cfg, "/albums", filter, doc, err)) return false;
    for (JsonObjectConst a : doc.as<JsonArrayConst>()) {
      if (list.size() >= kMaxEntries) break;
      const char* id = a["id"] | "";
      if (!*id) continue;
      JsonObject e = list.add<JsonObject>();
      e["id"] = String(id);
      e["name"] = String(a["albumName"] | "(untitled)");  // copy: doc dies before serialisation
      e["count"] = a["assetCount"] | 0;
    }
  } else if (type == Source::Person) {
    for (int page = 1; page <= 4 && list.size() < kMaxEntries; page++) {
      JsonDocument filter;
      filter["people"][0]["id"] = true;
      filter["people"][0]["name"] = true;
      filter["hasNextPage"] = true;
      JsonDocument doc;
      if (!getJson(cfg, "/people?withHidden=false&size=500&page=" + String(page), filter, doc, err)) return false;
      for (JsonObjectConst p : doc["people"].as<JsonArrayConst>()) {
        const char* name = p["name"] | "";
        if (!*name || list.size() >= kMaxEntries) continue;  // unnamed faces aren't useful in a picker
        JsonObject e = list.add<JsonObject>();
        e["id"] = String(p["id"] | "");
        e["name"] = String(name);
      }
      if (!(doc["hasNextPage"] | false)) break;
    }
  } else if (type == Source::Tag) {
    JsonDocument filter;
    filter[0]["id"] = true;
    filter[0]["value"] = true;
    JsonDocument doc;
    if (!getJson(cfg, "/tags", filter, doc, err)) return false;
    for (JsonObjectConst t : doc.as<JsonArrayConst>()) {
      if (list.size() >= kMaxEntries) break;
      JsonObject e = list.add<JsonObject>();
      e["id"] = String(t["id"] | "");
      e["name"] = String(t["value"] | "");
    }
  }

  json.clear();
  serializeJson(out, json);
  return true;
}

namespace {

// GETs /assets/{id}/thumbnail at `size` and hands the open response to `sink`.
// `status` gets the HTTP status, a negative HTTPClient error, or 0 when no
// request was made.
bool fetchRendition(const AppConfig& cfg, const char* assetId, const char* size, const char* accept,
                    size_t bufBytes, const ThumbSink& sink, String& err, int* status) {
  if (status) *status = 0;
  NetLock lock;
  if (!lock.ok()) {
    err = "Network busy";
    return false;
  }
  Request req;
  if (!open(req, cfg, String("/assets/") + assetId + "/thumbnail?size=" + size + "&edited=true", err)) return false;  // edits made in Immich; the original if none
  req.http.addHeader("Accept", accept);
  const char* headers[] = {"Content-Type", "Content-Encoding"};
  req.http.collectHeaders(headers, 2);

  int code = req.http.GET();
  if (status) *status = code;
  if (code != HTTP_CODE_OK) {
    err = describeError(req, code);
    return false;
  }
  const String coding = req.http.header("Content-Encoding");
  if (coding.length() && !coding.equalsIgnoreCase("identity")) {
    err = "Immich's reply is compressed (" + coding + "); turn off compression of images in the reverse proxy";
    req.transport->stop();
    return false;
  }
  // Sleeps while waiting for data and notices a closed connection; the
  // transport's own reads spin, then wait out the full timeout.
  PatientStream body(*req.transport, 10000, bufBytes);
  const bool ok = sink(body, req.http.getSize(), req.http.header("Content-Type"), err);
  // Close outright: HTTPClient's own cleanup flushes, which downloads the rest
  // of an abandoned image while the connection is wanted elsewhere.
  req.transport->stop();
  return ok;
}

}  // namespace

bool fetchPreview(const AppConfig& cfg, const char* assetId, const ImageSink& sink, String& err, int* status) {
  // 16 KB of read-ahead for the 300-500 KB preview, if the heap allows.
  return fetchRendition(cfg, assetId, "preview", "image/jpeg", 16 * 1024, [&](Stream& in, int len, const String& type,
                                                                   String& e) {
    if (!type.startsWith("image/jpeg")) {
      e = "Preview is " + type + "; set Immich > Administration > Settings > Image > Preview format to JPEG";
      return false;
    }
    return sink(in, len, e);
  }, err, status);
}

bool fetchThumbnail(const AppConfig& cfg, const char* assetId, const ThumbSink& sink, String& err) {
  return fetchRendition(cfg, assetId, "thumbnail", "image/*", 0, [&](Stream& in, int len, const String& type,
                                                                  String& e) {
    if (!type.startsWith("image/")) {
      e = "Thumbnail is " + type;
      return false;
    }
    return sink(in, len, type, e);
  }, err, nullptr);
}

}  // namespace immich

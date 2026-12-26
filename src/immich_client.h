#pragma once

#include <Arduino.h>

#include <functional>

#include "app_config.h"

struct Asset {
  char id[37];    // UUID
  char date[11];  // YYYY-MM-DD from localDateTime, may be empty
  int8_t shape = 0;  // photo shape: 0 unknown, 1 landscape, 2 portrait, 3 square
};

namespace immich {

void begin();

// True while a task is queued for the Immich connection, so a long background
// download can step aside (e.g. for the portal's thumbnail).
bool othersWaiting();

// Called once by the SD storing task: its requests are background work, and
// the others (portal, streaming slideshow) count as foreground.
void markBackground();

// millis() when a foreground request last let go of the connection, 0 if
// none yet. The storing task waits a moment after it, since the portal tends
// to ask again straight away (e.g. a page loading).
uint32_t lastForegroundUse();

// Checks the server is reachable and the API key is valid.
// On success `info` holds e.g. "Immich 3.2.2 - signed in as Jane".
bool testConnection(const AppConfig& cfg, String& info);

// Fetches the next batch of image assets for the configured source and order.
// `page` is the 1-based cursor for ordered modes; it is advanced (and wrapped)
// in place. Random mode ignores it.
bool fetchBatch(const AppConfig& cfg, int& page, Asset* out, size_t max, size_t& count, String& err);

// Pages through every image of the configured source, oldest first, calling
// `each` for each one; `each` returns false to stop early (not an error).
// `stop`, if given, is asked before a failed page is tried again: true ends
// the listing as failed ("stopped"), so a retry never outlasts a stop request.
bool listAssets(const AppConfig& cfg, const std::function<bool(const Asset&)>& each, String& err,
                bool (*stop)() = nullptr);

// Lists albums, people or tags as a JSON array of {id, name, count?}.
bool listSources(const AppConfig& cfg, Source type, String& json, String& err);

// Receives the preview JPEG stream; `len` is the Content-Length or -1.
using ImageSink = std::function<bool(Stream& in, int len, String& err)>;

// Downloads the asset's preview rendition and hands the body to `sink`.
// `status`, if given, gets the HTTP status (a negative HTTPClient error, or 0
// when no request was made): a caller can tell a server or network problem,
// worth trying again, from a photo that can't be had.
bool fetchPreview(const AppConfig& cfg, const char* assetId, const ImageSink& sink, String& err,
                  int* status = nullptr);

// Receives the small thumbnail rendition (WebP or JPEG, as Immich is set up);
// `type` is its Content-Type.
using ThumbSink = std::function<bool(Stream& in, int len, const String& type, String& err)>;

// Downloads the asset's thumbnail rendition (~250 px) for the web portal.
bool fetchThumbnail(const AppConfig& cfg, const char* assetId, const ThumbSink& sink, String& err);

}  // namespace immich

#include "jpeg_stream.h"

#include <tjpgd.h>

#include "frame_buffer.h"

namespace jpeg {
namespace {

constexpr size_t kBufPixels = 1024;

// The CPU's cycle counter: one instruction to read, so the timing below costs
// next to nothing even though it runs for each of ~10,000 blocks. Both tasks
// that decode (the slideshow and the SD storing task) are pinned to core 1,
// so successive reads always come from the same counter.
inline uint32_t cycles() { return ESP.getCycleCount(); }

struct Ctx {
  Stream* in;
  int len;          // the body's length, -1 if unknown
  int remaining;    // bytes left in the body, -1 if unknown
  bool ioError;     // the stream stalled or closed before the body ended
  bool notJpeg;     // the body doesn't start with a JPEG start marker
  uint32_t got;     // bytes read so far
  uint8_t head[4];  // the body's first bytes, to say what it was if not a JPEG
  uint32_t pumpedAt;  // cycles() the stream was last topped up from the socket

  // Where the time goes, for the [jpeg] log line (CPU cycles, none counted twice).
  uint32_t cycPerMs;
  uint32_t startMs;
  uint64_t waitCyc;  // in readBytes(): waiting for the network (and copying from the read-ahead)
  uint64_t pumpCyc;  // moving what has arrived from the socket into the read-ahead
  uint64_t sinkCyc;  // handing pixels on: the SD card, the panel or the frame buffer
  uint64_t outCyc;   // the rest of output(): picking the pixels that land on screen

  TFT_eSPI* tft;
  bool toBuffer;
  AbortFn abort;
  bool aborted;
  uint32_t abortPolledAt;

  // Decoded (post-tjpgd-scale) image size, and where it lands on screen.
  int srcW, srcH;
  int dstX, dstY, dstW, dstH;
  int scrW, scrH;

  // Row output (decode()): one row of JPEG blocks, full screen width.
  const RowSink* sink;
  uint16_t* band;
  int bandCap;    // rows the band can hold
  int bandY0;     // screen row of the band's first row
  int bandRows;   // rows in the band now
  int mcuTop;     // r->top of the block row being collected
  int nextRow;    // first screen row not yet handed to the sink
  bool sinkFailed;

  uint16_t buf[kBufPixels];
};

// tjpgd's stock workspace assumes two Huffman tables per class and a
// 512-byte input buffer. Immich previews often carry three tables per class
// (one per component), so leave room for the third pair, its lookup tables
// too at JD_FASTDECODE 2, and for the bigger input buffer.
constexpr size_t kWorkBytes = TJPGD_WORKSPACE_SIZE + (JD_SZBUF - 512) + 2048 + (JD_FASTDECODE == 2 ? 3072 : 0);
uint8_t gWork[kWorkBytes] __attribute__((aligned(4)));
// ~2 KB; kept off the task stack. One decode at a time: the storing task only
// decodes while the album plays from the SD card, when the slideshow never
// downloads, and the Immich connection is held throughout either way.
Ctx gCtx;

// Polled while reading too, not only between decoded blocks: before the first
// block the header can take seconds to arrive, and the portal should not wait
// on it. tjpgd then sees a short read; `aborted` tells it apart.
bool abortNow(Ctx* c) {
  if (c->aborted) return true;
  if (!c->abort || millis() - c->abortPolledAt < 20) return false;
  c->abortPolledAt = millis();
  if (c->abort()) c->aborted = true;
  return c->aborted;
}

// Called between decoded blocks: asking the image stream what is available
// makes it move whatever has arrived out of the TCP socket into its own
// buffer (immich::PatientStream). The socket's receive window is only 5.7 KB
// (fixed in the prebuilt network stack), and while that sits unread the
// server stops sending; drained like this, the download carries on while the
// decoder works instead of taking turns with it. At most once a millisecond:
// each look at the socket costs a few microseconds.
void pump(Ctx* c) {
  const uint32_t now = cycles();
  if (now - c->pumpedAt < c->cycPerMs) return;
  c->in->available();
  c->pumpedAt = cycles();
  c->pumpCyc += c->pumpedAt - now;
}

// Adds the cycles from its creation to its end to `acc`.
struct Timed {
  uint64_t& acc;
  const uint32_t t0 = cycles();
  explicit Timed(uint64_t& a) : acc(a) {}
  ~Timed() { acc += cycles() - t0; }
};

// Calls the row sink, timing it.
inline bool toSink(Ctx* c, int y, int rows, const uint16_t* px) {
  Timed t(c->sinkCyc);
  return (*c->sink)(y, rows, px);
}

size_t input(JDEC* jd, uint8_t* dst, size_t n) {
  Ctx* c = static_cast<Ctx*>(jd->device);
  uint8_t skip[64];
  size_t done = 0;
  if (c->notJpeg || abortNow(c)) return 0;
  // Blocks cropped away are only read, not output, so between output()
  // calls the decoder can get through a lot of the stream: drain the socket
  // here as well.
  pump(c);
  // readBytes() waits (sleeping) until it has them all, so this normally
  // takes one call: tjpgd asks for JD_SZBUF bytes at a time. It is short
  // only if the connection closed or stalled.
  while (done < n && c->remaining != 0) {
    size_t want = n - done;
    if (c->remaining > 0 && want > (size_t)c->remaining) want = c->remaining;
    if (!dst) want = min(want, sizeof(skip));
    uint8_t* to = dst ? dst + done : skip;
    const uint32_t t0 = cycles();
    const size_t got = c->in->readBytes(to, want);
    c->waitCyc += cycles() - t0;
    for (size_t k = 0; k < got && c->got + k < sizeof(c->head); k++) c->head[c->got + k] = to[k];
    c->got += got;
    done += got;
    if (c->remaining > 0) c->remaining -= got;
    if (got < want) {
      c->ioError = true;  // closed or timed out
      break;
    }
    if (abortNow(c)) return 0;
  }
  // Every JPEG starts FF D8. tjpgd hunts for that marker one byte per call,
  // through the whole body if need be: a 440 KB reply that isn't a JPEG took
  // 15-20 s to be rejected. Decide on the first two bytes instead (reading
  // two more to say in the log what it was) and give up on the rest unread.
  if (c->got >= 2 && c->got - done < 2 && (c->head[0] != 0xFF || c->head[1] != 0xD8)) {
    while (c->got < sizeof(c->head) && c->remaining != 0) {
      const int b = c->in->read();
      if (b < 0) break;
      c->head[c->got++] = (uint8_t)b;
      if (c->remaining > 0) c->remaining--;
    }
    c->notJpeg = true;
    return 0;
  }
  return done;
}

inline int ceilDiv(int a, int b) { return (a + b - 1) / b; }

// Hands black rows [nextRow, until) to the sink, through the band buffer.
bool emitBlack(Ctx* c, int until) {
  if (c->nextRow >= until) return true;
  memset(c->band, 0, (size_t)c->bandCap * c->scrW * 2);
  while (c->nextRow < until) {
    const int rows = min(c->bandCap, until - c->nextRow);
    if (!toSink(c, c->nextRow, rows, c->band)) return false;
    c->nextRow += rows;
  }
  return true;
}

bool flushBand(Ctx* c) {
  if (c->bandRows <= 0) return true;
  if (!toSink(c, c->bandY0, c->bandRows, c->band)) return false;
  c->nextRow = c->bandY0 + c->bandRows;
  c->bandRows = 0;
  return true;
}

// A new row of blocks covers screen rows ys..ye (none when cropped away).
bool startBand(Ctx* c, int ys, int ye) {
  if (!flushBand(c)) return false;
  if (ys > ye) return true;
  if (!emitBlack(c, ys)) return false;  // top letterbox bar
  c->bandY0 = ys;
  c->bandRows = min(ye - ys + 1, c->bandCap);
  memset(c->band, 0, (size_t)c->bandRows * c->scrW * 2);  // side bars
  return true;
}

// Maps one decoded block onto the screen with nearest-neighbour resampling.
// In IRAM with the decoder (see tjpgd.c): it runs once per block.
int IRAM_ATTR place(Ctx* c, void* bitmap, JRECT* r) {
  // A 1440 px preview has ~6,000 blocks: asking every 20 ms rather than per
  // block is just as quick to react and spares the callback's work.
  if (abortNow(c)) return 0;
  pump(c);

  const uint16_t* src = static_cast<const uint16_t*>(bitmap);
  const int bw = r->right - r->left + 1;
  const int bh = r->bottom - r->top + 1;

  // Screen pixels whose source sample falls inside this block.
  int xs = c->dstX + ceilDiv(r->left * c->dstW, c->srcW);
  int xe = c->dstX + ceilDiv((r->right + 1) * c->dstW, c->srcW) - 1;
  int ys = c->dstY + ceilDiv(r->top * c->dstH, c->srcH);
  int ye = c->dstY + ceilDiv((r->bottom + 1) * c->dstH, c->srcH) - 1;
  xs = max(xs, 0);
  ys = max(ys, 0);
  xe = min(xe, c->scrW - 1);
  ye = min(ye, c->scrH - 1);

  if (c->sink) {
    // Blocks arrive left to right, one row of blocks at a time.
    if (r->top != c->mcuTop) {
      c->mcuTop = r->top;
      if (!startBand(c, ys, ye)) {
        c->sinkFailed = true;
        return 0;
      }
    }
    ye = min(ye, c->bandY0 + c->bandRows - 1);
    if (xs > xe || ys > ye) return 1;
    for (int yy = ys; yy <= ye; yy++) {
      int sy = (yy - c->dstY) * c->srcH / c->dstH - r->top;
      const uint16_t* row = src + constrain(sy, 0, bh - 1) * bw;
      uint16_t* p = c->band + (yy - c->bandY0) * c->scrW + xs;
      for (int xx = xs; xx <= xe; xx++) {
        int sx = (xx - c->dstX) * c->srcW / c->dstW - r->left;
        *p++ = row[constrain(sx, 0, bw - 1)];
      }
    }
    return 1;
  }
  if (xs > xe || ys > ye) return 1;

  if (c->toBuffer) {
    for (int yy = ys; yy <= ye; yy++) {
      int sy = (yy - c->dstY) * c->srcH / c->dstH - r->top;
      const uint16_t* row = src + constrain(sy, 0, bh - 1) * bw;
      uint16_t* p = c->buf;
      for (int xx = xs; xx <= xe; xx++) {
        int sx = (xx - c->dstX) * c->srcW / c->dstW - r->left;
        *p++ = row[constrain(sx, 0, bw - 1)];
      }
      Timed t(c->sinkCyc);
      fb::putRow(yy, xs, c->buf, xe - xs + 1);
    }
    return 1;
  }

  const int w = xe - xs + 1;
  const int rowsPerPush = max(1, (int)(kBufPixels / w));
  for (int y = ys; y <= ye; y += rowsPerPush) {
    const int rows = min(rowsPerPush, ye - y + 1);
    uint16_t* p = c->buf;
    for (int yy = y; yy < y + rows; yy++) {
      int sy = (yy - c->dstY) * c->srcH / c->dstH - r->top;
      sy = constrain(sy, 0, bh - 1);
      const uint16_t* row = src + sy * bw;
      for (int xx = xs; xx <= xe; xx++) {
        int sx = (xx - c->dstX) * c->srcW / c->dstW - r->left;
        *p++ = row[constrain(sx, 0, bw - 1)];
      }
    }
    Timed t(c->sinkCyc);
    c->tft->pushImage(xs, y, w, rows, c->buf);
  }
  return 1;
}

// tjpgd's output callback: place() and the time it took, less what pump()
// and the sink count themselves.
int IRAM_ATTR output(JDEC* jd, void* bitmap, JRECT* r) {
  Ctx* c = static_cast<Ctx*>(jd->device);
  const uint32_t t0 = cycles();
  const uint64_t nested0 = c->pumpCyc + c->sinkCyc;
  const int ret = place(c, bitmap, r);
  c->outCyc += (cycles() - t0) - (c->pumpCyc + c->sinkCyc - nested0);
  return ret;
}

// Clears only the letterbox bars so the previous image is painted over
// rather than flashing to black.
void clearBars(TFT_eSPI& tft, const Ctx& c) {
  if (c.dstX > 0) {
    tft.fillRect(0, 0, c.dstX, c.scrH, TFT_BLACK);
    tft.fillRect(c.dstX + c.dstW, 0, c.scrW - c.dstX - c.dstW, c.scrH, TFT_BLACK);
  }
  if (c.dstY > 0) {
    tft.fillRect(0, 0, c.scrW, c.dstY, TFT_BLACK);
    tft.fillRect(0, c.dstY + c.dstH, c.scrW, c.scrH - c.dstY - c.dstH, TFT_BLACK);
  }
}

// One line per photo, to see where the time goes. "decode" is tjpgd itself
// (reading the entropy-coded data, IDCT, colour conversion) plus any time
// the task was preempted; the other figures are measured directly.
void report(const Ctx& c, const JDEC& jd, int scale, const char* sinkName) {
  const uint32_t total = millis() - c.startMs;
  const uint32_t wait = c.waitCyc / c.cycPerMs, pumped = c.pumpCyc / c.cycPerMs;
  const uint32_t sink = c.sinkCyc / c.cycPerMs, out = c.outCyc / c.cycPerMs;
  const uint32_t known = wait + pumped + sink + out;
  const char* sub = jd.ncomp == 1 ? "grey" : jd.msx == 2 ? (jd.msy == 2 ? "4:2:0" : "4:2:2") : "4:4:4";
  Serial.printf("[jpeg] %ux%u %s at 1/%d -> %dx%d, %lu bytes in %lu ms: network wait %lu, decode %lu, "
                "scale %lu, %s %lu, socket %lu\n",
                jd.width, jd.height, sub, 1 << scale, c.dstW, c.dstH, (unsigned long)c.got, (unsigned long)total,
                (unsigned long)wait, (unsigned long)(total > known ? total - known : 0), (unsigned long)out, sinkName,
                (unsigned long)sink, (unsigned long)pumped);
}

const char* describe(JRESULT r) {
  switch (r) {
    case JDR_INP: return "stream ended early";
    case JDR_MEM1: return "not enough decoder memory";
    case JDR_MEM2: return "not enough decoder buffer";
    case JDR_PAR: return "bad parameter";
    case JDR_FMT1: return "corrupt JPEG data";
    case JDR_FMT2: return "unsupported JPEG format";
    case JDR_FMT3: return "unsupported JPEG type (progressive, 12-bit or CMYK)";
    default: return "decode error";
  }
}

String hexHead(const Ctx& c) {
  char s[16] = "";
  for (uint32_t i = 0; i < c.got && i < sizeof(c.head); i++)
    snprintf(s + strlen(s), sizeof(s) - strlen(s), i ? " %02x" : "%02x", c.head[i]);
  return s;
}

// What a reply that isn't a JPEG is, from its first bytes, and what to do
// about it. An unknown start is most likely a preview file damaged on the
// server: seen with Immich 3.2 serving previews (and thumbnails) whose first
// 4 KB were random bytes while the rest was intact JPEG data. Immich makes
// them again from the originals on request.
const char* whatInstead(const Ctx& c) {
  const uint8_t* h = c.head;
  if (c.got < 4) return "too short to be a JPEG";
  if (h[0] == 0x1f && h[1] == 0x8b) return "gzip-compressed; turn off compression of images in the reverse proxy";
  if (!memcmp(h, "RIFF", 4)) return "WebP; set Immich > Administration > Settings > Image > Preview format to JPEG";
  if (h[0] == 0x89 && h[1] == 'P') return "PNG";
  if (h[0] == '<' || h[0] == '{') return "a web page or error message, not an image";
  return "damaged on the server; in Immich run Administration > Jobs > Generate Thumbnails > All";
}

// Why a decode stopped, from what the input saw. A download that was cut
// short, timed out or given up must not be blamed on the photo: the storing
// task tries those again, but skips a broken preview for the session.
Fault classify(const Ctx& c, JRESULT res, const char* stage, String& err) {
  if (c.aborted) {
    err = "aborted";
    return Fault::Aborted;
  }
  if (c.notJpeg) {
    // The rest is left unread, and the connection closed. The first bytes
    // say what it was (1f 8b: gzip, 52 49 46 46: WebP).
    err = "not a JPEG: the " + (c.len >= 0 ? String(c.len) + "-byte " : String("")) + "reply begins " + hexHead(c) +
          ", " + whatInstead(c);
    return Fault::Format;
  }
  if (c.ioError) {
    err = String(stage) + ": download stalled or cut short after " + String(c.got) + " bytes";
    return Fault::Input;
  }
  if (res == JDR_MEM1 || res == JDR_MEM2) {
    err = String(stage) + ": " + describe(res);
    return Fault::Memory;
  }
  if (res == JDR_INP || res == JDR_FMT1) {
    // Every short read sets ioError, so here the whole body arrived: the file
    // itself is cut short or damaged. Seen in the wild: Immich serving a
    // corrupt preview file as image/jpeg.
    err = String("not a valid JPEG (") + describe(res) + " after " + String(c.got) +
          " bytes) - regenerate this asset's thumbnails in Immich";
  } else {
    err = String(stage) + ": " + describe(res);
  }
  return Fault::Format;
}

// Reads the header and works out where the image lands on a scrW x scrH
// screen. Returns the tjpgd scale, or -1 with `err` and `fault` set.
int prepare(Ctx& c, JDEC& jd, int scrW, int scrH, bool fill, String& err, Fault& fault) {
  // Bodmer's tjpgd keeps jd.swap across jd_prepare(), so it must be set
  // first. Swapping in the decoder lets pushImage() send bytes untouched.
  jd = {};
  jd.swap = 1;
  JRESULT res = jd_prepare(&jd, input, gWork, sizeof(gWork), &c);
  if (res != JDR_OK) {
    fault = classify(c, res, "JPEG header", err);
    return -1;
  }

  c.scrW = scrW;
  c.scrH = scrH;
  const int w = jd.width, h = jd.height;
  const float fx = (float)c.scrW / w, fy = (float)c.scrH / h;
  const float f = fill ? max(fx, fy) : min(fx, fy);
  c.dstW = max(1L, lroundf(w * f));
  c.dstH = max(1L, lroundf(h * f));
  c.dstX = (c.scrW - c.dstW) / 2;
  c.dstY = (c.scrH - c.dstH) / 2;

  // Coarsest tjpgd scale (1/1 .. 1/8) that still has at least the target
  // resolution, so we always downsample and decode as little as possible.
  int scale = 0;
  while (scale < 3 && (w >> (scale + 1)) >= c.dstW && (h >> (scale + 1)) >= c.dstH) scale++;
  c.srcW = max(1, w >> scale);
  c.srcH = max(1, h >> scale);

  // The part of the (scaled) image that lands on screen, by the same mapping
  // output() uses. tjpgd still reads the rest of the stream, as it must, but
  // skips transforming and outputting blocks outside it: a "fill" crop cuts
  // off half of a portrait photo on a landscape screen, and some 40% of a
  // landscape one on the RJ9's portrait panel.
  const int x0 = max(0, c.dstX), x1 = min(c.scrW, c.dstX + c.dstW) - 1;
  const int y0 = max(0, c.dstY), y1 = min(c.scrH, c.dstY + c.dstH) - 1;
  jd.vis[0] = (x0 - c.dstX) * c.srcW / c.dstW;
  jd.vis[1] = (y0 - c.dstY) * c.srcH / c.dstH;
  jd.vis[2] = (x1 - c.dstX) * c.srcW / c.dstW;
  jd.vis[3] = (y1 - c.dstY) * c.srcH / c.dstH;
  return scale;
}

void resetCtx(Ctx& c, Stream& in, int len, AbortFn abort) {
  c.in = &in;
  c.len = len;
  c.remaining = len;
  c.ioError = false;
  c.notJpeg = false;
  c.got = 0;
  c.cycPerMs = getCpuFrequencyMhz() * 1000;
  c.pumpedAt = cycles();
  c.startMs = millis();
  c.waitCyc = c.pumpCyc = c.sinkCyc = c.outCyc = 0;
  c.abort = abort;
  c.aborted = false;
  c.abortPolledAt = millis() - 1000;
  c.sink = nullptr;
  c.band = nullptr;
  c.sinkFailed = false;
}

}  // namespace

bool draw(TFT_eSPI& tft, Stream& in, int len, bool fill, AbortFn abort, String& err, bool& aborted,
          bool& touched, bool toBuffer) {
  Ctx& c = gCtx;
  resetCtx(c, in, len, abort);
  c.tft = &tft;
  c.toBuffer = toBuffer && fb::active();
  aborted = false;
  touched = false;

  JDEC jd;
  Fault fault = Fault::None;
  const int scale = prepare(c, jd, tft.width(), tft.height(), fill, err, fault);
  if (scale < 0) {
    aborted = fault == Fault::Aborted;
    return false;
  }
  touched = !c.toBuffer;  // bars and blocks are drawn from here on

  {
    Timed t(c.sinkCyc);
    if (c.toBuffer) {
      fb::clear();  // letterbox bars
    } else if (c.dstX > 0 || c.dstY > 0) {
      clearBars(tft, c);
    }
  }

  const bool swap = tft.getSwapBytes();
  tft.setSwapBytes(false);
  JRESULT res = jd_decomp(&jd, output, scale);
  tft.setSwapBytes(swap);

  if (c.aborted || res != JDR_OK) {
    aborted = classify(c, res, "JPEG decode", err) == Fault::Aborted;
    return false;
  }
  report(c, jd, scale, c.toBuffer ? "buffer" : "panel");
  return true;
}

bool decode(Stream& in, int len, int scrW, int scrH, bool fill, AbortFn abort, const RowSink& sink, String& err,
            Fault& fault) {
  Ctx& c = gCtx;
  resetCtx(c, in, len, abort);
  c.tft = nullptr;
  c.toBuffer = false;
  fault = Fault::None;

  JDEC jd;
  const int scale = prepare(c, jd, scrW, scrH, fill, err, fault);
  if (scale < 0) return false;

  // Screen rows covered by one row of blocks, rounded up, plus one.
  const int mcuRows = max(1, (jd.msy * 8) >> scale);
  c.bandCap = min(scrH, ceilDiv(mcuRows * c.dstH, c.srcH) + 1);
  c.band = static_cast<uint16_t*>(malloc((size_t)c.bandCap * scrW * 2));
  if (!c.band) {
    err = "no memory for decoding (" + String(ESP.getFreeHeap()) + " bytes free)";
    fault = Fault::Memory;
    return false;
  }
  c.sink = &sink;
  c.bandRows = 0;
  c.bandY0 = 0;
  c.mcuTop = -1;
  c.nextRow = 0;

  JRESULT res = jd_decomp(&jd, output, scale);
  bool ok = res == JDR_OK && !c.aborted && !c.sinkFailed;
  bool writeFailed = c.sinkFailed;
  if (ok && !(flushBand(&c) && emitBlack(&c, scrH))) {  // last blocks, bottom bar
    ok = false;
    writeFailed = true;
  }
  free(c.band);
  c.band = nullptr;
  c.sink = nullptr;

  if (c.aborted) {
    fault = classify(c, res, "JPEG decode", err);
    return false;
  }
  if (writeFailed) {
    err = "writing to the SD card failed";
    fault = Fault::Output;
    return false;
  }
  if (res != JDR_OK) {
    fault = classify(c, res, "JPEG decode", err);
    return false;
  }
  report(c, jd, scale, "card");
  return ok;
}

}  // namespace jpeg

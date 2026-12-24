// ============================================================================
// src/core/LogRing.h — the serial log, kept where a crash does not erase it
//
// The serial line is where the firmware says what it is doing, and nobody has
// a cable on a Collector in a cupboard. Every log line goes through `Log`
// (a Print, so Log.printf / Log.println / Log.print work as Serial's do): it
// is written to Serial and into a ring in RTC memory, which GET /api/log
// serves.
//
// RTC memory is not cleared by a panic, a watchdog or a software reset, only
// by power-on, so after a crash /api/log still has the last lines written
// before it. At boot the tail of the previous boot's ring is set aside
// (LOG_RING_PREV bytes) before this boot's output overwrites it.
//
// A panic's own report goes to the UART/USB from the IDF panic handler, past
// Serial; PanicCapture.cpp copies it into the ring too (reason, address and
// register dump, LOG_RING_PANIC_MAX bytes), so after the reset /api/log shows
// it under "previous boot".
//
// What it costs depends on the chip. On the C3, RTC_NOINIT goes into the RTC
// fast memory, and those 8 KB are also a heap region: every byte of the ring
// is a byte less for malloc. The C3's ring is therefore small (about 2.3 KB);
// the full 4 KB + 2 KB ring went 6 KB into a heap that had 6-8 KB free. On the
// ESP32 and S3, RTC_NOINIT is RTC slow memory, which is not heap.
// ============================================================================
#pragma once

#include <Arduino.h>
#ifndef LOG_RING_HOST_SHIM
#  include <sdkconfig.h>
#endif

// The host tests' Arduino shim defines Log itself (a no-op sink like its
// Serial); everything below is the device's.
#ifndef LOG_RING_HOST_SHIM

#if CONFIG_IDF_TARGET_ESP32C3
// About 25 lines of this boot, and the previous boot's last ~768 B, which
// after a panic is its report: the [PANIC] line with the address, then the
// first lines of the register dump (MEPC, RA, SP...). The report is capped so
// it does not push those out.
#  ifndef LOG_RING_BYTES
#    define LOG_RING_BYTES 1536
#  endif
#  ifndef LOG_RING_PREV
#    define LOG_RING_PREV  768
#  endif
#  ifndef LOG_RING_PANIC_MAX
#    define LOG_RING_PANIC_MAX 512
#  endif
#else
#  ifndef LOG_RING_BYTES
#    define LOG_RING_BYTES 4096
#  endif
#  ifndef LOG_RING_PREV
#    define LOG_RING_PREV  2048
#  endif
#  ifndef LOG_RING_PANIC_MAX
#    define LOG_RING_PANIC_MAX 1280   // of the panic report, per boot
#  endif
#endif

class LogPrint : public Print {
public:
    size_t write(uint8_t c) override;
    size_t write(const uint8_t* buf, size_t n) override;
    using Print::write;
};

/// Serial plus the RTC ring. Use it wherever Serial.printf/println/print was.
extern LogPrint Log;

/// Call first thing in setup(), before anything logs: sets the previous
/// boot's tail aside, or clears the ring after a power-on.
void logRingBegin();

/// The previous boot's tail (what logRingBegin() set aside): its length, and
/// where it is. 0 after a power-on.
size_t logRingPrevTail(const char** out);

/// From the panic handler only (PanicCapture.cpp): appends without locking.
void logRingPanicPut(const char* p, size_t n);

/// What GET /api/log returns, fixed when the request arrives: the previous
/// boot's tail, then this boot's ring as it was at that moment, oldest first,
/// each under a heading line.
struct LogRingView {
    uint32_t liveStart;   // absolute position of this boot's oldest byte
    uint32_t liveLen;
    uint16_t prevLen;
    size_t   size;        // total bytes, headings included
};
LogRingView logRingView();

/// Copies up to `max` bytes of the view's text from `index` into `out` and
/// returns how many. Lines logged while the response is still being sent can
/// overwrite the oldest part of the ring; the response then shows that newer
/// text in its place (never more bytes than the view promised).
size_t logRingRead(const LogRingView& v, size_t index, uint8_t* out, size_t max);

#endif // LOG_RING_HOST_SHIM

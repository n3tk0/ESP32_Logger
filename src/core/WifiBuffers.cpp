// ============================================================================
// src/core/WifiBuffers.cpp — a ceiling on the WiFi driver's heap use
//
// The Arduino core starts the driver with up to 32 receive and 32 transmit
// buffers, allocated from the heap as traffic needs them, about 1.6 KB each:
// 100 KB at worst, on a chip with 60 KB free. A page load is exactly such a
// burst, and those are the moments min_free_heap went down to 1.5 KB.
//
// With fewer, a burst waits instead: a frame the driver has no buffer for is
// not acknowledged and the sender repeats it, and lwIP keeps a segment it
// could not hand over and sends it a little later. Slower for a moment, where
// running out of heap loses the reply or the export.
//
// The core offers no setting for this, so the linker wraps the call
// (-Wl,--wrap=esp_wifi_init in platformio.ini). Boards with PSRAM keep the
// core's numbers.
// ============================================================================
#include <esp_wifi.h>
#include <sdkconfig.h>

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* config);

extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) {
#ifndef BOARD_HAS_PSRAM
    if (config) {
        // The receive side must stay above the block-ack window (6): a whole
        // window can arrive at once.
        constexpr int RX_MAX = 12, TX_MAX = 16;
        wifi_init_config_t c = *config;
        if (c.dynamic_rx_buf_num > RX_MAX) c.dynamic_rx_buf_num = RX_MAX;
        if (c.dynamic_tx_buf_num > TX_MAX) c.dynamic_tx_buf_num = TX_MAX;
        return __real_esp_wifi_init(&c);
    }
#endif
    return __real_esp_wifi_init(config);
}

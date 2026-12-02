#include "ConsoleLocks.h"

#if defined(ARDUINO_ARCH_ESP32)
#include <driver/uart_vfs.h>
#include <driver/usb_serial_jtag_vfs.h>

#include "sdkconfig.h"
#endif

namespace consolelocks {

void init() {
#if defined(ARDUINO_ARCH_ESP32)
  // THE CRASH THIS EXISTS FOR, CrossNext 2.1.0 on the X4 Pro with the web
  // interface up:
  //
  //   abort() was called at PC 0x40377983 on core 0
  //   lock_init_generic <- lock_acquire_generic <- _lock_acquire_recursive
  //     <- uart_write <- esp_vfs_write <- write <- console_write
  //     <- esp_vfs_write <- __swrite <- __sflush_r <- _fflush_r <- __sfvwrite_r
  //     <- __sprint_r <- _vfprintf_r <- vprintf <- esp_log
  //     <- ESP_LOGE() in mDNS's receive()
  //
  // An ESP-IDF component wanted to log an error; that is the whole story. The
  // line -- vprintf's format argument in the stack dump, with the tag, the
  // function and the line next to it -- was mDNS's own out-of-memory report:
  //
  //   E (<ms>) mdns_networking: Cannot allocate memory (receive(176),
  //   free heap: <n> bytes)
  //
  // Its UDP receive callback had just failed to allocate an mdns_rx_packet_t --
  // that allocator takes internal RAM only, too -- and wanted to say so. A
  // static `_lock_t` starts as NULL, and the first _lock_acquire on it calls
  // ESP-IDF's lock_init_generic, which is xQueueCreateMutex() and, when that
  // returns NULL, abort(). It returned NULL: pvPortMalloc() takes internal RAM
  // only, with no PSRAM fallback the way malloc() has one, and internal RAM had
  // no block left for one recursive mutex. The lock was s_context[0].write_lock
  // -- UART0, the primary console. uart_vfs.c calls its per-UART locks "lazily
  // initialized", and they still were, this far into the session, because
  // nothing in a normal session writes through newlib: the firmware logs
  // through `Serial` (HWCDC, which bypasses newlib) and
  // CONFIG_LOG_MAXIMUM_LEVEL is 1, so only ESP_LOGE() from ESP-IDF itself ever
  // gets there. The session's first byte through newlib was also its last: an
  // out-of-memory condition that should have been a diagnostic line was a
  // reboot.
  //
  // THE FIX is to make those locks here instead, while internal memory is
  // plentiful, so that a later ESP_LOGE() only takes locks that already exist.
  // The two calls below are how: each takes its console's read and write lock
  // -- that is what creates it -- and then sets the same register-level
  // functions the console already uses at this point in setup(), where no
  // driver has been installed yet. The locks are the only change; no byte
  // goes out. (A real write would not do: USB-Serial-JTAG returns before
  // taking its lock whenever no host is connected, so a host plugged in later
  // would still find that lock unmade.) It frees no memory; whatever emptied
  // internal RAM is a separate problem. It makes the report of it survivable.
#if CONFIG_ESP_CONSOLE_UART
  uart_vfs_dev_use_nonblocking(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
  usb_serial_jtag_vfs_use_nonblocking();
#endif
#endif  // defined(ARDUINO_ARCH_ESP32)
}

}  // namespace consolelocks
